#pragma once

#include <filesystem>
#include <memory>
#include <optional>

#include "cache/cache_object.hpp"
#include "cache/image_cache_key.hpp"
#include "common/config.hpp"
#include "common/result.hpp"

namespace tagimg {

// 图片缓存仓库：管理索引库、缓存目录、引用计数与淘汰。
class ImageCacheStore {
public:
  // base_dir 用于解析相对的 config.directory；正常由 load_config
  // 解析成绝对路径。
  static Result<ImageCacheStore, cache::CacheError>
  open(const ImageCacheConfig &config, const std::filesystem::path &base_dir);

  ~ImageCacheStore();

  ImageCacheStore(const ImageCacheStore &) = delete;
  ImageCacheStore &operator=(const ImageCacheStore &) = delete;
  ImageCacheStore(ImageCacheStore &&other) noexcept;
  ImageCacheStore &operator=(ImageCacheStore &&other) noexcept;

  [[nodiscard]] bool enabled() const noexcept;

  // 未命中返回空指针；命中时已经刷新 last_hit 并持有读引用。
  [[nodiscard]] Result<std::unique_ptr<cache::ICacheObject>, cache::CacheError>
  find(const ImageCacheKey &key);

  // 总是返回可写对象（缓存禁用时返回 Closed）；commit() 时才决定是否
  // 真正入库。
  [[nodiscard]] Result<std::unique_ptr<cache::ICacheObject>, cache::CacheError>
  create(const ImageCacheKey &key);

  // 创建一个未入库对象：不要求 enabled，不碰 SQLite；文件留在 tmp 目录，
  // commit() 只固化内容，最后一个引用释放时删除。
  [[nodiscard]] Result<std::unique_ptr<cache::ICacheObject>, cache::CacheError>
  create_transient(const UnstoredImageCacheSpec &spec);

private:
  struct Impl;
  explicit ImageCacheStore(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;
};

} // namespace tagimg
