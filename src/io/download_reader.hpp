#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "common/result.hpp"
#include "io/byte_io.hpp"

namespace tagimg::io {

// 上游下载在“开始读取”之前的错误。
//
// 已经开始 read() 之后的传输错误走 ByteIoError，避免同一层出现两套
// 读错误类型。
enum class DownloadError {
  InvalidUrl,
  ConnectFailed,
  Timeout,
  HttpError,
  TransferFailed,
  TooLarge,
  ReadFailed,
};

[[nodiscard]] inline constexpr std::string_view
to_string(DownloadError error) noexcept {
  switch (error) {
  case DownloadError::InvalidUrl:
    return "InvalidUrl";
  case DownloadError::ConnectFailed:
    return "ConnectFailed";
  case DownloadError::Timeout:
    return "Timeout";
  case DownloadError::HttpError:
    return "HttpError";
  case DownloadError::TransferFailed:
    return "TransferFailed";
  case DownloadError::TooLarge:
    return "TooLarge";
  case DownloadError::ReadFailed:
    return "ReadFailed";
  }
  return "Unknown";
}

struct DownloadOptions {
  // 允许读取的最大字节数，超过后流会中断并返回 TooLarge。
  std::size_t max_bytes = 50u * 1024u * 1024u;
  std::chrono::seconds connect_timeout{10};
  // 连续多少秒收不到数据就中断传输。
  std::chrono::seconds idle_timeout{30};
};

// 上游内容读流。
//
// 除通用 IByteReader 语义外，额外暴露开始传输前才能拿到的 HTTP 信息。
// read() 返回 0 表示正常结束；错误统一用 ByteIoError。
class IDownloadReader : public IByteReader {
public:
  ~IDownloadReader() override = default;

  // 等到首批数据到达或传输结束，用于在发出响应前确认节点确实可用。
  //
  // open() 只启动后台传输，HTTP 状态码与响应头要等传输开始才知道。
  [[nodiscard]] virtual Result<void, DownloadError> wait_started() = 0;

  // 上游最终响应的 Content-Type / Content-Length；缺失时分别为空/nullopt。
  [[nodiscard]] virtual std::string content_type() const = 0;
  [[nodiscard]] virtual std::optional<std::uint64_t> content_length() const = 0;

  // 上游最终 HTTP 状态码；wait_started() 失败时也能取到。
  [[nodiscard]] virtual long http_status() const = 0;
};

// 下载器工厂。实现必须无状态，可被多线程并发调用。
class IDownloadReaderFactory {
public:
  virtual ~IDownloadReaderFactory() = default;

  IDownloadReaderFactory(const IDownloadReaderFactory &) = delete;
  IDownloadReaderFactory &operator=(const IDownloadReaderFactory &) = delete;
  IDownloadReaderFactory(IDownloadReaderFactory &&) = delete;
  IDownloadReaderFactory &operator=(IDownloadReaderFactory &&) = delete;

  [[nodiscard]] virtual Result<std::unique_ptr<IDownloadReader>, DownloadError>
  open(std::string url, DownloadOptions options = {}) const = 0;

protected:
  IDownloadReaderFactory() = default;
};

} // namespace tagimg::io
