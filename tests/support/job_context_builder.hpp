#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <utility>

#include "cache/image_cache_store.hpp"
#include "job/job_services.hpp"
#include "job/job_types.hpp"

namespace tagimg::test {

// 持有 JobServices 并从它解出 JobContext。
//
// JobContext 里全是 reference_wrapper，Services 必须先声明，且 builder
// 本身不能移动，否则引用会悬空。
class JobContextBuilder {
public:
  JobContextBuilder(StorageConfig storage, JobServices services,
                    ImageProcessingConfig processing = {})
      : services_(std::move(services)),
        context_{std::move(storage),
                 std::cref(*services_.image_lookup),
                 std::cref(*services_.artwork_writer),
                 std::cref(*services_.artwork_reader),
                 std::cref(*services_.artwork_rescan),
                 std::cref(*services_.tagger),
                 std::cref(*services_.embedder),
                 std::cref(*services_.ai_health),
                 std::cref(*services_.downloader),
                 services_.image_cache,
                 processing} {
  }

  JobContextBuilder(const JobContextBuilder &) = delete;
  JobContextBuilder &operator=(const JobContextBuilder &) = delete;

  [[nodiscard]] JobContext &context() {
    return context_;
  }

  [[nodiscard]] JobServices &services() {
    return services_;
  }

private:
  JobServices services_;
  JobContext context_;
};

// 打开一个启用状态的缓存库；目录由调用方提供（通常来自 TempDir）。
[[nodiscard]] inline std::shared_ptr<ImageCacheStore>
make_cache_store(const std::filesystem::path &directory,
                 std::uint64_t max_bytes = 64u * 1024u * 1024u) {
  ImageCacheConfig config;
  config.enabled = true;
  config.directory = directory;
  config.max_bytes = max_bytes;
  config.reconcile_on_open = true;
  auto opened = ImageCacheStore::open(config, directory);
  if (!opened) {
    return {};
  }
  return std::make_shared<ImageCacheStore>(std::move(*opened));
}

} // namespace tagimg::test