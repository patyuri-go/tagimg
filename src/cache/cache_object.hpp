#pragma once

#include <memory>
#include <string_view>

#include "common/result.hpp"
#include "io/byte_io.hpp"

namespace tagimg::cache {

// 通用缓存对象接口。
//
// 一个 ICacheObject 代表「已经按 key 定位好的、不透明的一块字节」。
// 按 key 查找对象不在这一层：由具体实现提供入口（例如图片缓存由
// ImageCacheStore 返回该对象），这里只描述拿到对象之后能做什么。
//
// 读写一律借用 io::IByteReader / io::IByteWriter：
//   - 读：open_read() 拿到读流，循环 read() 到 EOF（0 字节）。
//   - 写：open_write() 拿到写流，循环 write() 后调用 finish() 提交。
//   - 提交就是 io::IByteWriter::finish()，没有额外的 commit 方法。
//
// 可见性契约：写流 finish() 成功之前，内容对新的 open_read() 不可见；
// finish() 成功后立即可见。finish() 失败、或未 finish() 就析构写流，
// 视为放弃本次写入，不会留下半成品。
//
// 并发契约：同一对象上允许多个读流并存；也允许写流与读流并存，
// 在途读流继续读旧内容，新 open_read() 在提交前仍看到旧内容；
// 允许多个写流并存，后 finish() 者胜，先提交的内容被覆盖，两者都成功。
// 不保证读写互斥，调用方不要依赖「有写流时读流会阻塞」。
//
// 错误分层：对象层失败用 CacheError；读流/写流内部的失败仍用
// io::ByteIoError，由实现负责映射（如底层设备错误 → Io）。

enum class CacheError {
  // 参数非法（例如 key 为空或格式不被实现接受）。
  InvalidArgument,
  // 对象存在，但还没有任何已提交内容。
  NotFound,
  // 底层存储失败（磁盘错误、权限不足、索引损坏等）。
  Io,
  // 操作被中止（例如上层取消、服务关闭）。
  Aborted,
  // 对象已被 remove()，或底层资源已关闭/失效。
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

// 缓存对象句柄。只允许通过实现类创建（protected 构造）。
//
// 生命周期：句柄本身不持有内容，只表示「这个 key 对应的对象槽位」。
// 句柄在 remove() 之后失效：后续 open_read() / open_write() / remove()
// 都返回 Closed，想继续使用必须回到上层重新按 key 定位对象。
class ICacheObject {
public:
  virtual ~ICacheObject() = default;

  ICacheObject(const ICacheObject &) = delete;
  ICacheObject &operator=(const ICacheObject &) = delete;
  ICacheObject(ICacheObject &&) = delete;
  ICacheObject &operator=(ICacheObject &&) = delete;

  // 打开一个新的读流，调用方独占其所有权。
  //
  // 对象从未提交过内容时返回 NotFound（而不是给一个立即 EOF 的空流），
  // 以便调用方区分「没有缓存」和「缓存了 0 字节」。
  [[nodiscard]] virtual Result<std::unique_ptr<io::IByteReader>, CacheError>
  open_read() = 0;

  // 打开一个新的写流，调用方独占其所有权。
  //
  // 写入在 finish() 前对读方不可见；旧内容在 finish() 成功后才被替换。
  // 对象已被 remove() 时返回 Closed。
  [[nodiscard]] virtual Result<std::unique_ptr<io::IByteWriter>, CacheError>
  open_write() = 0;

  // 删除对象内容并让当前句柄失效。幂等：对象本来就没有内容也算成功。
  //
  // 删除后在途读流的 read() 返回 io::ByteIoError::Closed；
  // 在途写流的 write() / finish() 返回 Closed，且不会让对象复活。
  [[nodiscard]] virtual Result<void, CacheError> remove() = 0;

protected:
  ICacheObject() = default;
};

} // namespace tagimg::cache
