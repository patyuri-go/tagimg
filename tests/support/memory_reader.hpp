#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <span>
#include <string>
#include <utility>

#include "common/result.hpp"
#include "io/byte_io.hpp"

namespace tagimg::test {

// 固定内容的内存读流。
//
// fail_after_bytes 为 npos 时不失败；否则读过这么多字节后返回 Io，
// 用于验证消费方的读取失败映射与半截写入回滚。
class MemoryReader final : public io::IByteReader {
public:
  static constexpr std::size_t npos = static_cast<std::size_t>(-1);

  explicit MemoryReader(std::string data, std::size_t fail_after_bytes = npos)
      : data_(std::move(data)), fail_after_bytes_(fail_after_bytes) {
  }

  [[nodiscard]] tagimg::Result<std::size_t, io::ByteIoError>
  read(std::span<std::byte> buffer) override {
    if (aborted_) {
      return io::ByteIoError::Aborted;
    }
    if (buffer.empty()) {
      return 0;
    }
    if (fail_after_bytes_ != npos && consumed_ >= fail_after_bytes_) {
      return io::ByteIoError::Io;
    }
    const std::size_t limit = fail_after_bytes_ == npos
                                  ? data_.size()
                                  : std::min(data_.size(), fail_after_bytes_);
    const std::size_t take = std::min(buffer.size(), limit - consumed_);
    std::memcpy(buffer.data(), data_.data() + consumed_, take);
    consumed_ += take;
    return take;
  }

  void abort() noexcept override {
    aborted_ = true;
  }

  [[nodiscard]] std::size_t consumed() const noexcept {
    return consumed_;
  }

private:
  std::string data_;
  std::size_t consumed_ = 0;
  std::size_t fail_after_bytes_ = npos;
  bool aborted_ = false;
};

} // namespace tagimg::test