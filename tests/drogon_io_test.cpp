// QueuedBodyReader 测试：不需要真实网络，也不需要 Drogon 服务。
//
// 用一个假的 RequestStream 记录 pause()/resume() 调用，手动驱动
// onStreamData/onStreamFinish，验证「推改拉」适配器的核心语义：
//   1. 顺序读、少读、跨块拼接；
//   2. 队列达到上限暂停连接，降到一半恢复（迟滞）；
//   3. 正常结束返回 0（EOF），abort() 后返回 Aborted；
//   4. 连接断开映射 Disconnected，其他回调异常映射 Io；
//   5. 空 buffer 返回 0；切换消费者线程返回 InvalidArgument。
#include <atomic>
#include <cstddef>
#include <exception>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <drogon/RequestStream.h>
#include <gtest/gtest.h>

#include "drogon-patch/queued_body_reader.hpp"

namespace {

using tagimg::QueuedBodyReader;
using tagimg::io::ByteIoError;

// 只记录暂停/恢复次数，丢弃 reader 之外的框架行为。
class FakeStream final : public drogon::RequestStream {
public:
  void setStreamReader(drogon::RequestStreamReaderPtr /*reader*/) override {
  }

  void pause() override {
    ++pause_calls;
  }

  void resume() override {
    ++resume_calls;
  }

  std::atomic<int> pause_calls{0};
  std::atomic<int> resume_calls{0};
};

// 成功时返回读到的字符串；失败时返回空串并把错误码写入 out_error。
std::string read_string(QueuedBodyReader &reader, std::size_t len,
                        ByteIoError *out_error = nullptr) {
  std::vector<std::byte> buffer(len);
  const auto result =
      reader.read(std::span<std::byte>(buffer.data(), buffer.size()));
  if (result.has_error()) {
    if (out_error != nullptr) {
      *out_error = result.error();
    }
    return {};
  }
  return std::string(reinterpret_cast<const char *>(buffer.data()),
                     result.value());
}

} // namespace

// 1. 顺序读 + 少读 + 跨块拼接。
TEST(QueuedBodyReader, ReadsSequentialChunks) {
  auto stream = std::make_shared<FakeStream>();
  auto body = std::make_shared<QueuedBodyReader>(stream, 64);
  body->on_data("hello", 5);
  body->on_data(" world", 6);
  EXPECT_EQ(read_string(*body, 4), "hell") << "跨块首读";
  EXPECT_EQ(read_string(*body, 4), "o wo") << "继续读同一块";
  EXPECT_EQ(read_string(*body, 4), "rld") << "读到最后一块";
}

// 正常结束：读到 EOF 返回 0，不触发暂停；空 buffer 也返回 0。
TEST(QueuedBodyReader, EndOfStreamReturnsZero) {
  auto stream = std::make_shared<FakeStream>();
  auto body = std::make_shared<QueuedBodyReader>(stream, 64);
  body->on_data("hello", 5);
  ASSERT_EQ(read_string(*body, 5), "hello");
  body->on_finish(nullptr);

  std::vector<std::byte> tail(4);
  const auto eof = body->read(std::span<std::byte>(tail.data(), tail.size()));
  EXPECT_TRUE(eof.has_value() && eof.value() == 0) << "EOF 返回 0";
  EXPECT_EQ(stream->pause_calls.load(), 0) << "EOF 不触发暂停";

  const auto empty = body->read(std::span<std::byte>{});
  EXPECT_TRUE(empty.has_value() && empty.value() == 0)
      << "读完空 buffer 返回 0";
}

// 2. 背压：队列达到上限暂停连接。
TEST(QueuedBodyReader, PausesWhenBufferFull) {
  auto stream = std::make_shared<FakeStream>();
  auto body = std::make_shared<QueuedBodyReader>(stream, 8);
  body->on_data("abcdefgh", 8);
  EXPECT_EQ(stream->pause_calls.load(), 1) << "达到上限暂停一次";
  body->on_data("ij", 2);
  EXPECT_EQ(stream->pause_calls.load(), 1) << "未消费时不重复暂停";
}

// 2. 背压：消费到一半才恢复，恢复后继续读。
TEST(QueuedBodyReader, ResumesAtHalfThreshold) {
  auto stream = std::make_shared<FakeStream>();
  auto body = std::make_shared<QueuedBodyReader>(stream, 8);
  body->on_data("abcdefgh", 8);
  body->on_data("ij", 2);

  EXPECT_EQ(read_string(*body, 3), "abc") << "消费到一半仍不恢复";
  EXPECT_EQ(stream->resume_calls.load(), 0) << "消费到一半仍不恢复";
  EXPECT_EQ(read_string(*body, 3), "def") << "降到一半恢复";
  EXPECT_EQ(stream->resume_calls.load(), 1) << "降到一半恢复";
  EXPECT_EQ(read_string(*body, 4), "ghij") << "恢复后继续读";
}

// 3. abort() 唤醒并返回 Aborted；暂停中被中止会恢复连接，后续数据丢弃。
TEST(QueuedBodyReader, AbortWakesReaderAndDropsData) {
  auto stream = std::make_shared<FakeStream>();
  auto body = std::make_shared<QueuedBodyReader>(stream, 4);
  body->on_data("abcd", 4);
  EXPECT_EQ(stream->pause_calls.load(), 1) << "abort 前已暂停";
  body->abort();
  EXPECT_EQ(stream->resume_calls.load(), 1) << "abort 后被暂停则恢复";

  ByteIoError error = ByteIoError::Io;
  read_string(*body, 4, &error);
  EXPECT_EQ(error, ByteIoError::Aborted) << "abort 后 read 返回 Aborted";

  body->on_data("ef", 2);
  body->on_finish(nullptr);
  error = ByteIoError::Io;
  read_string(*body, 4, &error);
  EXPECT_EQ(error, ByteIoError::Aborted) << "abort 后继续丢弃数据";
}

// 4. 连接断开映射 Disconnected。
TEST(QueuedBodyReader, MapsConnectionBrokenToDisconnected) {
  auto stream = std::make_shared<FakeStream>();
  auto body = std::make_shared<QueuedBodyReader>(stream, 64);
  body->on_finish(std::make_exception_ptr(drogon::StreamError(
      drogon::StreamErrorCode::kConnectionBroken, "peer closed")));
  ByteIoError error = ByteIoError::Io;
  read_string(*body, 4, &error);
  EXPECT_EQ(error, ByteIoError::Disconnected) << "连接断开映射 Disconnected";
}

// 4. 其他回调异常映射 Io。
TEST(QueuedBodyReader, MapsOtherErrorsToIo) {
  auto stream = std::make_shared<FakeStream>();
  auto body = std::make_shared<QueuedBodyReader>(stream, 64);
  body->on_finish(std::make_exception_ptr(std::runtime_error("decode failed")));
  ByteIoError error = ByteIoError::Disconnected;
  read_string(*body, 4, &error);
  EXPECT_EQ(error, ByteIoError::Io) << "普通异常映射 Io";
}

// 5. 空 buffer 返回 0。
TEST(QueuedBodyReader, EmptyBufferReturnsZero) {
  auto stream = std::make_shared<FakeStream>();
  auto body = std::make_shared<QueuedBodyReader>(stream, 64);
  const auto empty = body->read(std::span<std::byte>{});
  ASSERT_TRUE(empty.has_value());
  EXPECT_EQ(empty.value(), 0u) << "空 buffer 返回 0";
}

// 5. 首次读取绑定线程；切换消费者线程返回 InvalidArgument。
TEST(QueuedBodyReader, RejectsCrossThreadReads) {
  auto stream = std::make_shared<FakeStream>();
  auto body = std::make_shared<QueuedBodyReader>(stream, 64);
  body->on_data("xyz", 3);
  EXPECT_EQ(read_string(*body, 1), "x") << "首次读取绑定线程";

  ByteIoError cross_thread_error = ByteIoError::Io;
  std::thread worker([&] { read_string(*body, 2, &cross_thread_error); });
  worker.join();
  EXPECT_EQ(cross_thread_error, ByteIoError::InvalidArgument)
      << "切换消费者线程返回 InvalidArgument";
  body->on_finish(nullptr);
}

// 6. to_string 覆盖新增错误值。
TEST(QueuedBodyReader, ToStringNamesDisconnected) {
  EXPECT_EQ(std::string(tagimg::io::to_string(ByteIoError::Disconnected)),
            "Disconnected")
      << "Disconnected 名称";
}

// 7. 总大小超限：停止入队、暂停连接，read() 返回 TooLarge。
TEST(QueuedBodyReader, RejectsBodyOverTotalLimit) {
  auto stream = std::make_shared<FakeStream>();
  auto body = std::make_shared<QueuedBodyReader>(stream, 64, 5);
  body->on_data("abc", 3);
  EXPECT_EQ(read_string(*body, 3), "abc");

  body->on_data("def", 3);
  EXPECT_EQ(stream->pause_calls.load(), 1) << "超限时暂停连接";

  ByteIoError error = ByteIoError::Io;
  const auto text = read_string(*body, 4, &error);
  EXPECT_TRUE(text.empty());
  EXPECT_EQ(error, ByteIoError::TooLarge) << "超限后 read 返回 TooLarge";
}

// 8. finish 观察者：正常结束回调一次，参数无错误且未超限。
TEST(QueuedBodyReader, FinishObserverReportsNormalEnd) {
  auto stream = std::make_shared<FakeStream>();
  auto body = std::make_shared<QueuedBodyReader>(stream, 64);
  int calls = 0;
  bool saw_error = true;
  bool saw_exceeded = true;
  body->set_finish_observer([&](std::exception_ptr error, bool exceeded) {
    ++calls;
    saw_error = static_cast<bool>(error);
    saw_exceeded = exceeded;
  });
  body->on_finish(nullptr);
  body->on_finish(nullptr);
  EXPECT_EQ(calls, 1) << "结束只回调一次";
  EXPECT_FALSE(saw_error);
  EXPECT_FALSE(saw_exceeded);
}

// 9. finish 观察者：超限时立即回调，标记 exceeded_limit。
TEST(QueuedBodyReader, FinishObserverReportsExceededLimit) {
  auto stream = std::make_shared<FakeStream>();
  auto body = std::make_shared<QueuedBodyReader>(stream, 64, 4);
  int calls = 0;
  bool saw_exceeded = false;
  body->set_finish_observer([&](std::exception_ptr error, bool exceeded) {
    ++calls;
    EXPECT_FALSE(error);
    saw_exceeded = exceeded;
  });
  body->on_data("abcde", 5);
  body->on_finish(nullptr);
  EXPECT_EQ(calls, 1);
  EXPECT_TRUE(saw_exceeded);
}

// 10. finish 观察者：结束后再设置也能收到一次回调。
TEST(QueuedBodyReader, FinishObserverSetAfterEndFiresImmediately) {
  auto stream = std::make_shared<FakeStream>();
  auto body = std::make_shared<QueuedBodyReader>(stream, 64);
  body->on_finish(std::make_exception_ptr(std::runtime_error("boom")));
  int calls = 0;
  bool saw_error = false;
  body->set_finish_observer([&](std::exception_ptr error, bool exceeded) {
    ++calls;
    saw_error = static_cast<bool>(error);
    EXPECT_FALSE(exceeded);
  });
  EXPECT_EQ(calls, 1);
  EXPECT_TRUE(saw_error);
}