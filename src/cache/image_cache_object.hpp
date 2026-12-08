#pragma once

#include <filesystem>
#include <memory>
#include <optional>

#include "cache/cache_object.hpp"

namespace tagimg {
class ImageCacheStore;
}

namespace tagimg::cache_detail {
struct ObjectImpl;
} // namespace tagimg::cache_detail

namespace tagimg::cache {

// 图片缓存对象的库内实现。外部只通过 ICacheObject 使用它，
// 由 ImageCacheStore 的 find()/create() 构造。
class StoredImageCacheObject final : public ICacheObject,
                                     public ILocalFileObject {
public:
  ~StoredImageCacheObject() override;

  [[nodiscard]] Result<std::unique_ptr<io::IByteReader>, CacheError>
  open_read() override;

  [[nodiscard]] Result<std::unique_ptr<io::IByteWriter>, CacheError>
  open_write() override;

  [[nodiscard]] Result<CacheCommit, CacheError> commit() override;

  [[nodiscard]] Result<void, CacheError>
  set_metadata(CacheMetadata metadata) override;

  [[nodiscard]] Result<CacheMetadata, CacheError> metadata() const override;

  [[nodiscard]] std::uint64_t size() const noexcept override;

  [[nodiscard]] Result<void, CacheError> remove() override;

  [[nodiscard]] std::optional<std::filesystem::path>
  local_path() const override;

private:
  friend class tagimg::ImageCacheStore;

  explicit StoredImageCacheObject(
      std::shared_ptr<cache_detail::ObjectImpl> impl);

  std::shared_ptr<cache_detail::ObjectImpl> impl_;
};

} // namespace tagimg::cache
