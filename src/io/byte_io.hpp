#pragma once

#include <cstddef>
#include <span>
#include <string_view>

#include "common/result.hpp"

namespace tagimg::io {

// 通用同步字节读写接口。
//
// 只描述“按顺序读/写字节”，不绑定对象、文件或网络；不提供 seek、skip、
// 总大小或元数据。允许一次少读/部分写，调用方循环到 EOF 或写完。
//
// 错误分类刻意保持很少：具体实现的上限、超时、HTTP 状态等策略不进接口，
// 由实现自行转换成这里的分量，或在实现层额外暴露。

enum class ByteIoError {
  InvalidArgument, // 参数非法，或对已结束的写流继续 write
  Io,              // 底层读写失败（磁盘错误、解析失败等）
  Disconnected,    // 对端连接已断开
  Aborted,         // 被 abort() 打断
  Closed,          // 底层资源已关闭/失效，无法继续
  TooLarge,        // 内容超过调用方设定的上限
};

[[nodiscard]] inline constexpr std::string_view
to_string(ByteIoError error) noexcept {
  switch (error) {
  case ByteIoError::InvalidArgument:
    return "InvalidArgument";
  case ByteIoError::Io:
    return "Io";
  case ByteIoError::Disconnected:
    return "Disconnected";
  case ByteIoError::Aborted:
    return "Aborted";
  case ByteIoError::Closed:
    return "Closed";
  case ByteIoError::TooLarge:
    return "TooLarge";
  }
  return "Unknown";
}

// 通用同步读流。
//
// 读取语义：返回本次实际读到的字节数；0 表示 EOF；buffer 为空返回 0。
// 允许一次少读，调用方循环读；不提供 skip/seek/总大小。
//
// 单线程顺序读；接口不承诺并发安全。abort() 之后 read() 应返回错误。
class IByteReader {
public:
  virtual ~IByteReader() = default;

  IByteReader(const IByteReader &) = delete;
  IByteReader &operator=(const IByteReader &) = delete;
  IByteReader(IByteReader &&) = delete;
  IByteReader &operator=(IByteReader &&) = delete;

  [[nodiscard]] virtual Result<std::size_t, ByteIoError>
  read(std::span<std::byte> buffer) = 0;

  // 放弃剩余数据并唤醒可能阻塞在 read() 里的线程（幂等、可从任意线程调用）。
  // 中止后 read() 应返回错误；不支持中止的实现保持默认空实现。
  virtual void abort() noexcept {
  }

protected:
  IByteReader() = default;
};

// 通用同步写流。
//
// 写入语义：返回本次实际写入的字节数；允许部分写，调用方循环写；
// buffer 为空返回 0。buffer 非空时返回 0 视为错误（没有进展），避免忙等。
//
// 写完必须调用 finish()。finish() 幂等，成功后再 write() 返回
// InvalidArgument。未 finish() 就析构表示中止，具体实现应做 best-effort
// 清理（如删除半截文件或对象）；已 finish() 的析构应保留结果。
//
// 单线程顺序写；接口不承诺并发安全。
class IByteWriter {
public:
  virtual ~IByteWriter() = default;

  IByteWriter(const IByteWriter &) = delete;
  IByteWriter &operator=(const IByteWriter &) = delete;
  IByteWriter(IByteWriter &&) = delete;
  IByteWriter &operator=(IByteWriter &&) = delete;

  [[nodiscard]] virtual Result<std::size_t, ByteIoError>
  write(std::span<const std::byte> buffer) = 0;

  // 结束写入并提交结果。可能因 flush/落盘失败而返回错误；
  // 成功后再次调用仍返回成功（幂等）。
  [[nodiscard]] virtual Result<void, ByteIoError> finish() = 0;

protected:
  IByteWriter() = default;
};

} // namespace tagimg::io
