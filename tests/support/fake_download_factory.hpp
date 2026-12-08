#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "common/result.hpp"
#include "io/download_reader.hpp"
#include "memory_download_reader.hpp"

namespace tagimg::test {

// 按预设顺序返回下载读流的工厂。
//
// 每次 open() 消费队列里的一条；队列为空时返回
// DownloadError::ConnectFailed，便于发现测试少准备了脚本。
class FakeDownloadReaderFactory final : public io::IDownloadReaderFactory {
public:
  struct Script {
    std::string data;
    MemoryDownloadReader::Options options;
  };

  struct OpenedRequest {
    std::string url;
    io::DownloadOptions options;
  };

  FakeDownloadReaderFactory() = default;

  void push_data(std::string data, MemoryDownloadReader::Options options = {}) {
    std::lock_guard lock(mutex_);
    scripts_.push_back(Script{std::move(data), std::move(options)});
  }

  void push_error(io::DownloadError error) {
    std::lock_guard lock(mutex_);
    errors_.push_back(error);
  }

  [[nodiscard]] tagimg::Result<std::unique_ptr<io::IDownloadReader>,
                               io::DownloadError>
  open(std::string url, io::DownloadOptions options) const override {
    std::lock_guard lock(mutex_);
    opened_.push_back(OpenedRequest{std::move(url), options});
    if (!errors_.empty()) {
      const io::DownloadError error = errors_.front();
      errors_.erase(errors_.begin());
      return error;
    }
    if (scripts_.empty()) {
      return io::DownloadError::ConnectFailed;
    }
    Script script = std::move(scripts_.front());
    scripts_.erase(scripts_.begin());
    return std::unique_ptr<io::IDownloadReader>(
        std::make_unique<MemoryDownloadReader>(std::move(script.data),
                                               std::move(script.options)));
  }

  [[nodiscard]] std::vector<OpenedRequest> opened() const {
    std::lock_guard lock(mutex_);
    return opened_;
  }

  [[nodiscard]] std::size_t remaining() const {
    std::lock_guard lock(mutex_);
    return scripts_.size() + errors_.size();
  }

private:
  mutable std::mutex mutex_;
  mutable std::vector<Script> scripts_;
  mutable std::vector<io::DownloadError> errors_;
  mutable std::vector<OpenedRequest> opened_;
};

} // namespace tagimg::test