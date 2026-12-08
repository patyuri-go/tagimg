#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "common/result.hpp"
#include "io/byte_io.hpp"

namespace tagimg {

enum class EmbedderError {
  SidecarUnavailable,
  Timeout,
  InvalidImage,
  ImageTooLarge,
  InvalidText,
  HttpError,
  InvalidResponse,
  FileReadError,
  DimensionMismatch,
};

[[nodiscard]] std::string_view to_string(EmbedderError error) noexcept;

// 768 维、已 L2 归一化的向量；点积即余弦相似度。
struct Embedding {
  std::vector<float> values;
};

using EmbedderResult = Result<Embedding, EmbedderError>;
using TextEmbedderResult = Result<std::vector<Embedding>, EmbedderError>;

// 任务层需要的图像向量化能力。
class IClipEmbedder {
public:
  virtual ~IClipEmbedder() = default;

  IClipEmbedder(const IClipEmbedder &) = delete;
  IClipEmbedder &operator=(const IClipEmbedder &) = delete;
  IClipEmbedder(IClipEmbedder &&) = delete;
  IClipEmbedder &operator=(IClipEmbedder &&) = delete;

  [[nodiscard]] virtual EmbedderResult
  embed_stream(io::IByteReader &reader, std::size_t total_bytes) const = 0;

protected:
  IClipEmbedder() = default;
};

} // namespace tagimg
