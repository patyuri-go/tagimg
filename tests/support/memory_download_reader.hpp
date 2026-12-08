#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <utility>

#include "common/result.hpp"
#include "io/download_reader.hpp"

namespace tagimg::test {

// 脚本化的下载读流。
//
// 与真实实现保持同一套错误分界：open/wait_started 阶段的失败用
// DownloadError，已经进入 read() 之后的失败用 ByteIoError。
class MemoryDownloadReader final : public io::IDownloadReader {
public:
  static constexpr std::size_t npos = static_cast<std::size_t>(-1);

  struct Options {
    long status = 200;
    std::string content_type = "image/png";
    std::optional<std::uint64_t> content_length;
    // wait_started() 的失败结果；有值时 read() 不应被调用。
    std::optional<io::DownloadError> wait_error;
    // 读这么多字节后返回 Io；npos 表示不失败。
    std::size_t fail_after_bytes = npos;
    // 读这么多字节后返回 Disconnected。
    std::size_t disconnect_after_bytes = npos;
    // read() 是否始终返回 TooLarge。
    bool too_large = false;
    // 是否在第一次 read() 前就视为已中止。
    bool abort_before_read = false;
  };

  MemoryDownloadReader(std::string data, Options options)
      : data_(std::move(data)), options_(std::move(options)) {
    aborted_ = options_.abort_before_read;
  }

  [[nodiscard]] tagimg::Result<std::size_t, io::ByteIoError>
  read(std::span<std::byte> buffer) override {
    if (options_.too_large) {
      return io::ByteIoError::TooLarge;
    }
    if (buffer.empty()) {
      return 0;
    }
    if (aborted_) {
      return io::ByteIoError::Aborted;
    }
    if (options_.disconnect_after_bytes != npos &&
        consumed_ > options_.disconnect_after_bytes) {
      return io::ByteIoError::Disconnected;
    }
    if (options_.fail_after_bytes != npos &&
        consumed_ >= options_.fail_after_bytes) {
      return io::ByteIoError::Io;
    }
    const std::size_t take = std::min(buffer.size(), data_.size() - consumed_);
    std::memcpy(buffer.data(), data_.data() + consumed_, take);
    consumed_ += take;
    return take;
  }

  void abort() noexcept override {
    aborted_ = true;
  }

  [[nodiscard]] tagimg::Result<void, io::DownloadError>
  wait_started() override {
    if (options_.wait_error) {
      return *options_.wait_error;
    }
    return tagimg::Result<void, io::DownloadError>::ok();
  }

  [[nodiscard]] std::string content_type() const override {
    return options_.content_type;
  }

  [[nodiscard]] std::optional<std::uint64_t> content_length() const override {
    return options_.content_length;
  }

  [[nodiscard]] long http_status() const override {
    return options_.status;
  }

  [[nodiscard]] std::size_t consumed() const noexcept {
    return consumed_;
  }

  [[nodiscard]] bool aborted() const noexcept {
    return aborted_;
  }

private:
  std::string data_;
  Options options_;
  std::size_t consumed_ = 0;
  bool aborted_ = false;
};

} // namespace tagimg::test