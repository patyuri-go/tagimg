#pragma once

#include <compare>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "common/result.hpp"
#include "domain/artwork.hpp"
#include "domain/image.hpp"
#include "domain/types.hpp"
#include "io/byte_io.hpp"

namespace tagimg::upload {

// 上传任务的进程内唯一标识。由管理器生成，调用方只应把它当作不透明值。
struct UploadTaskKey {
  std::string value;

  auto operator<=>(const UploadTaskKey &) const = default;
};

// 创建上传任务的输入。
//
// image_count 必须等于 images.size()；任务为每张图片分配固定下标
// 0 .. image_count-1，write_from() 使用该下标关联对应的元数据。
struct UploadTaskCreateInput {
  domain::NewArtwork artwork;
  std::size_t image_count;
  std::vector<domain::NewImage> images;
};

enum class UploadTaskState {
  Created,
  Writing,
  Ready,
  Submitting,
  Succeeded,
  Failed,
};

enum class UploadTaskError {
  InvalidArgument,
  InvalidState,
  IndexOutOfRange,
  DuplicateImageIndex,
  NotReady,
  MissingImage,
  QueueFull,
  ReaderFailed,
  StagingFailed,
  MetadataMismatch,
  ScanFailed,
  UploadFailed,
  StorageCleanupFailed,
  RepositoryFailed,
  Cancelled,
  Internal,
};

// 任务错误的结构化信息。message 用于携带底层细节；image_index 在错误
// 能归因到某张图片时被设置。
struct UploadTaskErrorInfo {
  UploadTaskError code;
  std::optional<std::size_t> image_index;
  std::string message;
};

struct UploadResult {
  domain::ArtworkId artwork_id;
  std::vector<domain::ImageId> image_ids;
  std::size_t scanned_tag_count;
};

// 一次上传会话。
//
// 调用方先通过 manager.create() 创建任务，然后对每张图片调用
// write_from(index, reader)。write_from() 只负责把读取/暂存工作排入
// 管理器内部线程池，立即返回；submit() 是唯一的同步检查点。
// submit() 成功返回后，任务在后台完成扫描、上传和数据库写入，
// 调用方通过 state() / result() / error() 轮询结果。
class IUploadTask {
public:
  virtual ~IUploadTask() = default;

  [[nodiscard]] virtual UploadTaskKey key() const = 0;

  [[nodiscard]] virtual std::size_t image_count() const = 0;

  // 将 image_index 对应的图片字节交给任务。reader 的所有权转交任务，
  // 调用方在调用后不得再并发使用该 reader。
  //
  // 仅允许在 Created / Writing 状态调用；每个下标只能写入一次。
  // 读取和暂存由内部线程池异步执行，本方法不等待完成。
  [[nodiscard]] virtual Result<void, UploadTaskError>
  write_from(std::size_t image_index,
             std::shared_ptr<io::IByteReader> reader) = 0;

  // 检查所有图片是否已写入且没有记录到异步错误。
  //
  // 非阻塞：未就绪返回 NotReady；有未写入的槽位返回 MissingImage；
  // 已记录的异步错误直接返回对应错误；全部就绪时把状态切到
  // Submitting，将扫描/上传/写库排入后台并立即返回成功。
  [[nodiscard]] virtual Result<void, UploadTaskError> submit() = 0;

  [[nodiscard]] virtual UploadTaskState state() const = 0;

  // 仅在 Succeeded 状态有值。
  [[nodiscard]] virtual std::optional<UploadResult> result() const = 0;

  // 仅在 Failed 状态有值。
  [[nodiscard]] virtual std::optional<UploadTaskErrorInfo> error() const = 0;
};

struct CreateUploadTaskResult {
  std::shared_ptr<IUploadTask> task;
  UploadTaskKey key;
};

// 上传任务管理器。
//
// 实现必须线程安全。create() 校验输入并创建任务；find() 通过 key
// 取回当前进程内仍然存在的任务。key 不跨进程持久化，进程重启后失效。
class IUploadTaskManager {
public:
  virtual ~IUploadTaskManager() = default;

  [[nodiscard]] virtual Result<CreateUploadTaskResult, UploadTaskError>
  create(UploadTaskCreateInput input) = 0;

  [[nodiscard]] virtual std::shared_ptr<IUploadTask>
  find(const UploadTaskKey &key) const = 0;
};

} // namespace tagimg::upload
