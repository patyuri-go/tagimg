#include "drogon-patch/queued_body_reader.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace tagimg {

QueuedBodyReader::QueuedBodyReader(drogon::RequestStreamPtr stream,
                                   std::size_t max_buffered_bytes,
                                   std::size_t max_total_bytes)
    : stream_(std::move(stream)), max_buffered_bytes_(max_buffered_bytes),
      resume_threshold_(max_buffered_bytes / 2),
      max_total_bytes_(max_total_bytes) {
  if (!stream_) {
    throw std::invalid_argument("QueuedBodyReader 需要非空的 RequestStream");
  }
  if (max_buffered_bytes_ == 0) {
    throw std::invalid_argument("max_buffered_bytes 必须大于 0");
  }
}

QueuedBodyReader::~QueuedBodyReader() = default;

drogon::RequestStreamReaderPtr QueuedBodyReader::make_reader() {
  auto self = shared_from_this();
  return drogon::RequestStreamReader::newReader(
      [self](const char *data, std::size_t len) { self->on_data(data, len); },
      [self](std::exception_ptr error) { self->on_finish(std::move(error)); });
}

void QueuedBodyReader::set_finish_observer(FinishObserver observer) {
  FinishObserver immediate;
  std::exception_ptr error;
  bool exceeded = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    finish_observer_ = std::move(observer);
    if (finished_ && !observer_called_ && finish_observer_) {
      observer_called_ = true;
      immediate = finish_observer_;
      error = error_;
      exceeded = exceeded_limit_;
    }
  }
  if (immediate) {
    immediate(std::move(error), exceeded);
  }
}

Result<std::size_t, io::ByteIoError>
QueuedBodyReader::read(std::span<std::byte> buffer) {
  if (buffer.empty()) {
    return std::size_t{0};
  }

  std::unique_lock<std::mutex> lock(mutex_);
  const std::thread::id caller = std::this_thread::get_id();
  if (reader_thread_ == std::thread::id{}) {
    reader_thread_ = caller;
  } else if (reader_thread_ != caller) {
    return io::ByteIoError::InvalidArgument;
  }

  cv_.wait(lock, [this] { return aborted_ || finished_ || !chunks_.empty(); });

  if (aborted_) {
    return io::ByteIoError::Aborted;
  }
  if (chunks_.empty()) {
    if (exceeded_limit_) {
      return io::ByteIoError::TooLarge;
    }
    if (error_) {
      return take_error_locked();
    }
    return std::size_t{0};
  }

  std::size_t count = 0;
  auto *out = static_cast<char *>(static_cast<void *>(buffer.data()));
  while (count < buffer.size() && !chunks_.empty()) {
    std::string &front = chunks_.front();
    const std::size_t n = std::min(buffer.size() - count, front.size());
    std::memcpy(out + count, front.data(), n);
    if (n == front.size()) {
      chunks_.pop_front();
    } else {
      front.erase(0, n);
    }
    buffered_bytes_ -= n;
    count += n;
  }

  // 迟滞：队列降到一半才恢复，避免在阈值附近反复暂停/恢复。
  if (paused_ && buffered_bytes_ <= resume_threshold_) {
    paused_ = false;
    stream_->resume();
  }

  return count;
}

void QueuedBodyReader::abort() noexcept {
  bool was_paused = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (aborted_) {
      return;
    }
    aborted_ = true;
    was_paused = paused_;
    paused_ = false;
    chunks_.clear();
    buffered_bytes_ = 0;
    error_ = nullptr;
  }
  cv_.notify_all();
  if (was_paused) {
    // 恢复连接读取，让服务端仍能处理该连接上的后续请求；后续数据由
    // on_data() 直接丢弃，不再占用内存。
    stream_->resume();
  }
}

void QueuedBodyReader::on_data(const char *data, std::size_t len) {
  if (len == 0 || data == nullptr) {
    return;
  }

  FinishObserver observer;
  bool notify_observer = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (aborted_ || finished_) {
      return;
    }

    if (max_total_bytes_ != 0 &&
        (received_bytes_ > max_total_bytes_ ||
         len > max_total_bytes_ - received_bytes_)) {
      exceeded_limit_ = true;
      finished_ = true;
      received_bytes_ = max_total_bytes_;
      chunks_.clear();
      buffered_bytes_ = 0;
      if (!paused_) {
        paused_ = true;
        // 停止继续读取该连接；剩余请求体在响应后由框架丢弃。
        stream_->pause();
      }
      if (finish_observer_ && !observer_called_) {
        observer_called_ = true;
        observer = finish_observer_;
        notify_observer = true;
      }
    } else {
      received_bytes_ += len;
      chunks_.emplace_back(data, len);
      buffered_bytes_ += len;

      if (!paused_ && buffered_bytes_ >= max_buffered_bytes_) {
        paused_ = true;
        // 在锁内调用，保证与 read() 里的 resume() 有明确的先后顺序；
        // pause() 只停读当前连接，不会回调本对象。
        stream_->pause();
      }
    }
  }
  cv_.notify_all();
  if (notify_observer) {
    observer(nullptr, true);
  }
}

void QueuedBodyReader::on_finish(std::exception_ptr error) {
  FinishObserver observer;
  bool notify_observer = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (aborted_ || finished_) {
      return;
    }
    finished_ = true;
    error_ = error;
    if (finish_observer_ && !observer_called_) {
      observer_called_ = true;
      observer = finish_observer_;
      notify_observer = true;
    }
  }
  cv_.notify_all();
  if (notify_observer) {
    observer(std::move(error), false);
  }
}

io::ByteIoError QueuedBodyReader::take_error_locked() const {
  try {
    std::rethrow_exception(error_);
  } catch (const drogon::StreamError &e) {
    if (e.code() == drogon::StreamErrorCode::kConnectionBroken) {
      return io::ByteIoError::Disconnected;
    }
  } catch (const std::exception &) {
  } catch (...) {
  }
  return io::ByteIoError::Io;
}

} // namespace tagimg
