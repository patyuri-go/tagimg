#pragma once

#include <cstddef>

namespace tagimg {

// 上传给 AI sidecar 的单张图片字节上限。
inline constexpr std::size_t kMaxAiImageBytes = 50u * 1024u * 1024u;

// Chinese-CLIP 图像/文本向量维度。
inline constexpr std::size_t kClipEmbeddingDim = 768;

// 单次文本向量化请求最多的文本条数。
inline constexpr std::size_t kClipMaxTextsPerRequest = 32;

} // namespace tagimg
