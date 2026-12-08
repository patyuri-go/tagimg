#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "common/result.hpp"
#include "io/byte_io.hpp"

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

// 任务层需要的打标能力。
class ITagger {
public:
  virtual ~ITagger() = default;

  ITagger(const ITagger &) = delete;
  ITagger &operator=(const ITagger &) = delete;
  ITagger(ITagger &&) = delete;
  ITagger &operator=(ITagger &&) = delete;

  [[nodiscard]] virtual TaggerResult
  tag_stream(io::IByteReader &reader, std::size_t total_bytes) const = 0;

protected:
  ITagger() = default;
};

} // namespace tagimg
