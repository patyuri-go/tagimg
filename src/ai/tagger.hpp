#pragma once

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <drogon/HttpClient.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <trantor/net/EventLoopThread.h>

#include "common/result.hpp"
#include "io/byte_io.hpp"
#include "io/http_upload.hpp"

namespace tagimg {

enum class TaggerError {
  SidecarUnavailable,
  Timeout,
  InvalidImage,
  ImageTooLarge,
  HttpError,
  InvalidResponse,
  FileReadError,
};

[[nodiscard]] std::string_view to_string(TaggerError error) noexcept;

struct TagScore {
  std::string name;
  float score;
};

struct TaggingResult {
  std::vector<TagScore> general;
  std::vector<TagScore> character;
  std::vector<TagScore> rating;
};

using TaggerResult = Result<TaggingResult, TaggerError>;

// 本地 Python tagger sidecar 的客户端封装。
//
// 本对象不嵌入 Python，而是把原始图片字节 POST 到 sidecar 的
// POST /v1/tag/image，再解析返回的 JSON。
class WdTagger {
public:
  static constexpr std::size_t kMaxImageBytes = 50 * 1024 * 1024;

  explicit WdTagger(
      std::string endpoint, float threshold,
      std::chrono::milliseconds timeout = std::chrono::seconds(30));

  WdTagger(const WdTagger &) = delete;
  WdTagger &operator=(const WdTagger &) = delete;
  WdTagger(WdTagger &&) = delete;
  WdTagger &operator=(WdTagger &&) = delete;

  [[nodiscard]] TaggerResult tag_file(const std::filesystem::path &path) const;

  [[nodiscard]] TaggerResult tag_bytes(std::span<const std::byte> bytes) const;

  // 直接从字节流上传，不把整图读进内存。total_bytes 为 0 时改用
  // chunked 传输；超过 kMaxImageBytes 直接返回 ImageTooLarge。
  [[nodiscard]] TaggerResult tag_stream(io::IByteReader &reader,
                                        std::size_t total_bytes) const;

  // 供测试注入假上传器；传空指针恢复默认的 libcurl 实现。
  void set_uploader(std::unique_ptr<io::IHttpUploader> uploader);

private:
  bool ensure_uploader() const;

private:
  std::string endpoint_;
  // wd14 general / character 共用的置信度阈值，随每次打标请求发送。
  float threshold_;
  std::chrono::milliseconds timeout_;
  trantor::EventLoopThread loop_thread_;
  drogon::HttpClientPtr client_;
  // 流式上传用；首次使用时创建，之后复用。
  mutable std::unique_ptr<io::IHttpUploader> uploader_;
  mutable std::mutex uploader_mutex_;
};

} // namespace tagimg
