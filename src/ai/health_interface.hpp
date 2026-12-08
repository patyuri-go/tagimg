#pragma once

#include <string_view>

#include "common/result.hpp"

namespace tagimg {

enum class AiHealthError {
  // 连不上、超时，或服务返回非 2xx（例如 tagger 未加载时的 503）。
  Unavailable,
  Timeout,
  // 200 但响应体不是预期的 /health JSON。
  InvalidResponse,
};

[[nodiscard]] std::string_view to_string(AiHealthError error) noexcept;

// /health 暴露的模型状态。
struct AiHealthStatus {
  bool tagger_loaded = false;
  bool clip_loaded = false;

  [[nodiscard]] bool ready() const noexcept {
    return tagger_loaded && clip_loaded;
  }
};

using AiHealthResult = Result<AiHealthStatus, AiHealthError>;

// job 只依赖健康检查这一项能力。
class IAiHealth {
public:
  virtual ~IAiHealth() = default;

  IAiHealth(const IAiHealth &) = delete;
  IAiHealth &operator=(const IAiHealth &) = delete;
  IAiHealth(IAiHealth &&) = delete;
  IAiHealth &operator=(IAiHealth &&) = delete;

  [[nodiscard]] virtual AiHealthResult check() const = 0;

protected:
  IAiHealth() = default;
};

} // namespace tagimg
