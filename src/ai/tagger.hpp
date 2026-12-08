#pragma once

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <string>

#include <drogon/HttpClient.h>
#include <trantor/net/EventLoopThread.h>

#include "ai/tagger_interface.hpp"
#include "io/http_upload.hpp"

namespace tagimg {

// 本地 Python tagger sidecar 的客户端封装。
//
// 本对象不嵌入 Python，而是把原始图片字节 POST 到 sidecar 的
// POST /v1/tag/image，再解析返回的 JSON。
class WdTagger : public ITagger {
public:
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
  // chunked 传输；超过 kMaxAiImageBytes 直接返回 ImageTooLarge。
  [[nodiscard]] TaggerResult tag_stream(io::IByteReader &reader,
                                        std::size_t total_bytes) const override;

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
