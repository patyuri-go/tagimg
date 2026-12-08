#pragma once

#include <chrono>
#include <string>

#include <drogon/HttpClient.h>
#include <trantor/net/EventLoopThread.h>

#include "ai/health_interface.hpp"

namespace tagimg {

// AI sidecar 的 /health 客户端。
//
// Python 端在 tagger 未加载时返回 503；tagger 已加载时返回 200 和
// {"loaded": true, "clip": {"loaded": <bool>}}。扫描任务要求 tagger 与
// CLIP 同时就绪，因此这里把两者都解析出来。
class AiHealthClient : public IAiHealth {
public:
  explicit AiHealthClient(
      std::string endpoint,
      std::chrono::milliseconds timeout = std::chrono::seconds(1));

  AiHealthClient(const AiHealthClient &) = delete;
  AiHealthClient &operator=(const AiHealthClient &) = delete;
  AiHealthClient(AiHealthClient &&) = delete;
  AiHealthClient &operator=(AiHealthClient &&) = delete;

  [[nodiscard]] AiHealthResult check() const override;

private:
  std::string endpoint_;
  std::chrono::milliseconds timeout_;
  trantor::EventLoopThread loop_thread_;
  drogon::HttpClientPtr client_;
};

} // namespace tagimg
