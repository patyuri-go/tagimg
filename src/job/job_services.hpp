#pragma once

#include <functional>
#include <memory>

#include "ai/clip_embedder_interface.hpp"
#include "ai/health_interface.hpp"
#include "ai/tagger_interface.hpp"
#include "common/storage.hpp"
#include "db/tagimg_repository_interface.hpp"
#include "image/image_processor.hpp"
#include "io/download_reader.hpp"

namespace tagimg {

class ImageCacheStore;

// job 用到的外部依赖集合，由 ServiceRuntime 持有并保活。
//
// 字段可以为多态实现；构造 JobContext 时从中解出引用。
struct JobServices {
  std::shared_ptr<const IImageLookup> image_lookup;
  std::shared_ptr<const IArtworkWriter> artwork_writer;
  std::shared_ptr<const IArtworkReader> artwork_reader;
  std::shared_ptr<const IArtworkRescanSession> artwork_rescan;
  std::shared_ptr<ITagger> tagger;
  std::shared_ptr<IClipEmbedder> embedder;
  std::shared_ptr<const IAiHealth> ai_health;
  std::shared_ptr<const io::IDownloadReaderFactory> downloader;
  std::shared_ptr<ImageCacheStore> image_cache;
};

// job 用到的外部依赖，由 worker 持有并注入。
//
// 所有引用对象都必须比 worker 活得久。
struct JobContext {
  StorageConfig storage;
  std::reference_wrapper<const IImageLookup> image_lookup;
  std::reference_wrapper<const IArtworkWriter> artwork_writer;
  std::reference_wrapper<const IArtworkReader> artwork_reader;
  std::reference_wrapper<const IArtworkRescanSession> artwork_rescan;
  std::reference_wrapper<const ITagger> tagger;
  std::reference_wrapper<const IClipEmbedder> embedder;
  std::reference_wrapper<const IAiHealth> ai_health;
  std::reference_wrapper<const io::IDownloadReaderFactory> downloader;
  // 必须非空；缓存禁用时传 enabled=false 的 store。
  std::shared_ptr<ImageCacheStore> image_cache;
  // 重扫后按当前配置构造变体 key，用于清理旧变体。
  ImageProcessingConfig image_processing;
};

} // namespace tagimg
