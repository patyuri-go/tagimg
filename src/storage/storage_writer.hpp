#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "common/result.hpp"
#include "domain/types.hpp"
#include "io/byte_io.hpp"

namespace tagimg::storage {

// 存储写入失败的原因。底层 HTTP 状态码、后端错误码等细节由具体实现
// 记录到日志中；接口只暴露调用方需要区分的类别。
enum class StorageWriteError {
  InvalidArgument,
  ConnectFailed,
  Timeout,
  TooLarge,
  UnsupportedMedia,
  Conflict,
  Unavailable,
  ResponseInvalid,
  ReadFailed,
  Aborted,
  Internal,
};

// 存储写入配置。由上层从 JSON 解析成该强类型对象后注入工厂。
struct StorageWriterConfig {
  std::string base_url;
  std::string storage_id;
  std::uint32_t connect_timeout_seconds = 10;
  std::uint32_t total_timeout_seconds = 300;
  std::size_t max_upload_bytes = 32 * 1024 * 1024;
  std::size_t max_response_bytes = 8 * 1024 * 1024;
};

// 一次存储写入会话，对应后端的一次上传任务和一个 entity_id。
//
// open_write() 内部完成“创建上传任务”等后端细节，并返回项目通用的
// io::IByteWriter。调用方写入并 finish() 后，调用 wait() 阻塞等待
// 后端提交完成，取得最终 entity_id。
//
// 后端没有删除/回滚接口；销毁未 finish() 的流只应尽力中止本地连接，
// 不保证清理后端已创建的上传任务。
class IStorageWriter {
public:
  virtual ~IStorageWriter() = default;

  [[nodiscard]] virtual Result<std::unique_ptr<io::IByteWriter>,
                               StorageWriteError>
  open_write() = 0;

  [[nodiscard]] virtual Result<domain::EntityId, StorageWriteError> wait() = 0;
};

// 存储写入会话工厂。每次 create() 创建一个独立的单次上传会话。
class IStorageWriterFactory {
public:
  virtual ~IStorageWriterFactory() = default;

  [[nodiscard]] virtual Result<std::unique_ptr<IStorageWriter>,
                               StorageWriteError>
  create() = 0;
};

// 由上层解析 JSON 得到 StorageWriterConfig，再调用该函数创建工厂。
std::unique_ptr<IStorageWriterFactory>
make_storage_writer_factory(StorageWriterConfig config);

} // namespace tagimg::storage
