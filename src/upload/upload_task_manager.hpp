#pragma once

#include <cstddef>
#include <memory>

#include "ai/clip_embedder_interface.hpp"
#include "ai/tagger_interface.hpp"
#include "cache/image_cache_store.hpp"
#include "common/result.hpp"
#include "db/uploaded_artwork_writer.hpp"
#include "storage/storage_writer.hpp"
#include "upload/upload_task.hpp"

namespace tagimg::upload {

// 上传任务管理器的运行参数。
struct UploadTaskManagerConfig {
  // 接收流池线程数：只执行 write_from() 排入的字节落盘。
  std::size_t receive_stream_threads = 4;
  // 入库任务池线程数：只执行 submit() 后的扫描、上传与写库。
  std::size_t ingest_task_threads = 2;
  // 同时存在的活动任务上限。
  std::size_t max_active_tasks = 64;
  // 已完成任务在 find() 可见窗口内的数量上限。
  std::size_t completed_task_limit = 1024;
  // 单张图片允许写入暂存对象的最大字节数。
  std::size_t max_image_bytes = 32 * 1024 * 1024;
};

// 上传任务管理器的外部依赖。所有依赖都必须比 manager 活得久。
struct UploadTaskManagerDeps {
  std::shared_ptr<const IUploadedArtworkWriter> artwork_writer;
  std::shared_ptr<ITagger> tagger;
  std::shared_ptr<IClipEmbedder> embedder;
  std::shared_ptr<storage::IStorageWriterFactory> storage_factory;
  std::shared_ptr<ImageCacheStore> image_cache;
};

// 创建上传任务管理器。只校验配置与依赖并构造对象，不启动任何上传任务。
//
// 配置数值非法返回 InvalidArgument；任一依赖为空返回 Internal。
[[nodiscard]] Result<std::unique_ptr<IUploadTaskManager>, UploadTaskError>
make_upload_task_manager(UploadTaskManagerConfig config,
                         UploadTaskManagerDeps deps);

} // namespace tagimg::upload
