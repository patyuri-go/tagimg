#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include <drogon/RequestStream.h>

#include "io/byte_io.hpp"

namespace tagimg {

// 把 Drogon 的流式请求体转换成拉取语义：onStreamData 只负责入队，
// 消费者用 read() 阻塞取数据。队列达到上限时暂停该连接的读取，
// 降到一半时恢复（迟滞，避免反复暂停/恢复）。
//
// 线程约束：
// - on_data/on_finish 由 Drogon IO 线程调用；
// - read() 允许阻塞，但必须由同一个消费者线程调用，且不能是 Drogon IO 线程。
class QueuedBodyReader final
    : public io::IByteReader,
      public std::enable_shared_from_this<QueuedBodyReader> {
public:
  static constexpr std::size_t kDefaultMaxBufferedBytes = 256 * 1024;

  // finish 观察者：请求体正常结束或超限时回调一次。
  // 参数分别是流错误（无错误为空）和是否因为超过 max_total_bytes 而结束。
  using FinishObserver =
      std::function<void(std::exception_ptr error, bool exceeded_limit)>;

  explicit QueuedBodyReader(
      drogon::RequestStreamPtr stream,
      std::size_t max_buffered_bytes = kDefaultMaxBufferedBytes,
      std::size_t max_total_bytes = 0);
  ~QueuedBodyReader() override;

  QueuedBodyReader(const QueuedBodyReader &) = delete;
  QueuedBodyReader &operator=(const QueuedBodyReader &) = delete;

  // handler 里用法：stream->setStreamReader(reader->make_reader());
  drogon::RequestStreamReaderPtr make_reader();

  // 设置结束观察者。应优先在开始接收数据前设置；如果流已经结束，
  // 会立即回调一次。
  void set_finish_observer(FinishObserver observer);

  [[nodiscard]] Result<std::size_t, io::ByteIoError>
  read(std::span<std::byte> buffer) override;

  // 取消读取：丢弃已入队数据，后续 read() 返回 Aborted。
  // 可从任意线程调用；若连接仍处于暂停状态会恢复读取，避免连接卡死。
  void abort() noexcept override;

  // 以下两个方法供 make_reader() 创建的回调使用，不应由业务代码直接调用。
  void on_data(const char *data, std::size_t len);
  void on_finish(std::exception_ptr error);

private:
  [[nodiscard]] io::ByteIoError take_error_locked() const;

  drogon::RequestStreamPtr stream_;
  const std::size_t max_buffered_bytes_;
  const std::size_t resume_threshold_;
  const std::size_t max_total_bytes_;

  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::string> chunks_;
  std::size_t buffered_bytes_{0};
  std::size_t received_bytes_{0};
  bool paused_{false};
  bool finished_{false};
  bool aborted_{false};
  bool exceeded_limit_{false};
  bool observer_called_{false};
  std::exception_ptr error_;
  FinishObserver finish_observer_;
  std::thread::id reader_thread_;
};

} // namespace tagimg
