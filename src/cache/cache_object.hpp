#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "common/result.hpp"
#include "io/byte_io.hpp"

namespace tagimg::cache {

// 缓存对象层的错误。
//
// 对象已经按 key 定位好，因此这里没有「key 不存在」以外的查找错误；
// 底层数据库、文件系统、配额等仓库级失败一律归入 Io，由调用方日志前缀
// 区分阶段。
enum class CacheError {
  // 参数非法，或对状态不符的对象调用了该操作。
  InvalidArgument,
  // 对象尚未有可读内容。
  NotFound,
  // 仓库层失败：数据库、文件系统、配额等。
  Io,
  // 操作被取消。
  Aborted,
  // 对象已失效（被删除、句柄已关闭、写入被放弃等）。
  Closed,
};

[[nodiscard]] inline constexpr std::string_view
to_string(CacheError error) noexcept {
  switch (error) {
  case CacheError::InvalidArgument:
    return "InvalidArgument";
  case CacheError::NotFound:
    return "NotFound";
  case CacheError::Io:
    return "Io";
  case CacheError::Aborted:
    return "Aborted";
  case CacheError::Closed:
    return "Closed";
  }
  return "Unknown";
}

// 提交结果。SkippedOverLimit 表示内容超出配额、没有入库。
enum class CacheCommit {
  Committed,
  SkippedOverLimit,
};

// 缓存对象携带的元数据。写入发生在 commit() 之前，随对象一起入库。
struct CacheMetadata {
  // 内容的 MIME 类型；为空时由实现按扩展名推断。
  std::string content_type;
};

// 一个按 key 定位好的不透明字节对象。
//
// 读取：open_read() 得到流，循环 read() 直到返回 0。
// 写入：open_write() 得到流，循环 write()，再 finish() 表示字节写完；
//       最后 commit() 结束写入并稳定内容，是否入库由实现决定。
//
// 可见性以 commit() 为界：
// - finish() 之后本句柄可以 open_read() 读到自己刚写入的内容，
//   但 find() 还查不到；
// - commit() 返回 Committed 后 find() 才能看到；
// - commit() 返回 SkippedOverLimit 时暂存内容被丢弃，之后读写都是 Closed。
//
// remove() 之后对象立即失效：在途读流 read() 返回
// io::ByteIoError::Closed，在途写流 write()/finish() 也返回 Closed，
// 且不会让对象复活。remove() 是幂等的。
//
// 允许多个读流并存。同一对象同时最多一个写流；finish() 之后对象转只读。
// 对象层错误用 CacheError，流层错误用 io::ByteIoError。
class ICacheObject {
public:
  virtual ~ICacheObject() = default;

  ICacheObject(const ICacheObject &) = delete;
  ICacheObject &operator=(const ICacheObject &) = delete;
  ICacheObject(ICacheObject &&) = delete;
  ICacheObject &operator=(ICacheObject &&) = delete;

  // 打开读流。还没有可读内容时返回 NotFound。
  [[nodiscard]] virtual Result<std::unique_ptr<io::IByteReader>, CacheError>
  open_read() = 0;

  // 打开写流。只读对象、已 finish 的对象、已有写流在写时返回
  // InvalidArgument；对象已失效返回 Closed。
  [[nodiscard]] virtual Result<std::unique_ptr<io::IByteWriter>, CacheError>
  open_write() = 0;

  // 结束写入并稳定内容；是否真正入库由实现决定。未 finish 时返回
  // InvalidArgument，已提交时幂等返回 Committed。
  [[nodiscard]] virtual Result<CacheCommit, CacheError> commit() = 0;

  // 写入元数据；commit() 之后返回 InvalidArgument。
  [[nodiscard]] virtual Result<void, CacheError>
  set_metadata(CacheMetadata metadata) = 0;

  // 读取元数据。
  [[nodiscard]] virtual Result<CacheMetadata, CacheError> metadata() const = 0;

  // 当前内容字节数；没有内容时为 0。
  [[nodiscard]] virtual std::uint64_t size() const noexcept = 0;

  // 删除对象及其内容。幂等；删除后所有读写流与句柄都失效。
  [[nodiscard]] virtual Result<void, CacheError> remove() = 0;

protected:
  ICacheObject() = default;
};

// 有本地文件能力的缓存对象。
//
// 只作为不得不用本地路径时的兜底；能用流的地方都应走 ICacheObject。
// 返回的路径只在对象存活期间有效：stored 对象 commit() 时的 rename 会让
// 此前取得的路径失效。
class ILocalFileObject {
public:
  virtual ~ILocalFileObject() = default;

  ILocalFileObject(const ILocalFileObject &) = delete;
  ILocalFileObject &operator=(const ILocalFileObject &) = delete;
  ILocalFileObject(ILocalFileObject &&) = delete;
  ILocalFileObject &operator=(ILocalFileObject &&) = delete;

  // 内容完整（已 finish 或已 commit）且对象未失效时返回路径；
  // remove()、关闭或尚未 finish 时返回 nullopt。
  [[nodiscard]] virtual std::optional<std::filesystem::path>
  local_path() const = 0;

protected:
  ILocalFileObject() = default;
};

} // namespace tagimg::cache
