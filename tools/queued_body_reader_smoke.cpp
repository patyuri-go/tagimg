// QueuedBodyReader 冒烟测试：不需要真实网络，也不需要 Drogon 服务。
//
// 用一个假的 RequestStream 记录 pause()/resume() 调用，手动驱动
// onStreamData/onStreamFinish，验证「推改拉」适配器的核心语义：
//   1. 顺序读、少读、跨块拼接；
//   2. 队列达到上限暂停连接，降到一半恢复（迟滞）；
//   3. 正常结束返回 0（EOF），abort() 后返回 Aborted；
//   4. 连接断开映射 Disconnected，其他回调异常映射 Io；
//   5. 空 buffer 返回 0；切换消费者线程返回 InvalidArgument。
#include <atomic>
#include <cstring>
#include <exception>
#include <iostream>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <drogon/RequestStream.h>

#include "drogon-patch/queued_body_reader.hpp"

namespace {

using tagimg::QueuedBodyReader;
using tagimg::io::ByteIoError;

struct Checks {
  int passed = 0;
  int failed = 0;

  void check(const std::string &name, bool ok) {
    if (ok) {
      ++passed;
    } else {
      ++failed;
      std::cerr << "FAIL " << name << '\n';
    }
  }
};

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

int main() {
  Checks checks;

  // 1. 顺序读 + 少读 + 跨块拼接。
  {
    auto stream = std::make_shared<FakeStream>();
    auto body = std::make_shared<QueuedBodyReader>(stream, 64);
    body->on_data("hello", 5);
    body->on_data(" world", 6);
    checks.check("跨块首读", read_string(*body, 4) == "hell");
    checks.check("继续读同一块", read_string(*body, 4) == "o wo");
    checks.check("读到最后一块", read_string(*body, 4) == "rld");
    body->on_finish(nullptr);
    std::vector<std::byte> tail(4);
    const auto eof = body->read(std::span<std::byte>(tail.data(), 4));
    checks.check("EOF 返回 0", eof.has_value() && eof.value() == 0);
    checks.check("EOF 不触发暂停", stream->pause_calls == 0);
  }

  // 2. 背压：队列达到上限暂停，降到一半以下恢复。
  {
    auto stream = std::make_shared<FakeStream>();
    auto body = std::make_shared<QueuedBodyReader>(stream, 8);
    body->on_data("abcdefgh", 8);
    checks.check("达到上限暂停一次", stream->pause_calls == 1);
    body->on_data("ij", 2);
    checks.check("未消费时不重复暂停", stream->pause_calls == 1);
    checks.check("消费到一半仍不恢复",
                 read_string(*body, 3) == "abc" && stream->resume_calls == 0);
    checks.check("降到一半恢复",
                 read_string(*body, 3) == "def" && stream->resume_calls == 1);
    checks.check("恢复后继续读", read_string(*body, 4) == "ghij");
    body->on_finish(nullptr);
    const auto tail = body->read(std::span<std::byte>{});
    checks.check("读完空 buffer 返回 0", tail.has_value() && tail.value() == 0);
  }

  // 3. abort() 唤醒并返回 Aborted；暂停中被中止会恢复连接。
  {
    auto stream = std::make_shared<FakeStream>();
    auto body = std::make_shared<QueuedBodyReader>(stream, 4);
    body->on_data("abcd", 4);
    checks.check("abort 前已暂停", stream->pause_calls == 1);
    body->abort();
    checks.check("abort 后被暂停则恢复", stream->resume_calls == 1);
    ByteIoError error = ByteIoError::Io;
    read_string(*body, 4, &error);
    checks.check("abort 后 read 返回 Aborted", error == ByteIoError::Aborted);
    body->on_data("ef", 2);
    body->on_finish(nullptr);
    error = ByteIoError::Io;
    read_string(*body, 4, &error);
    checks.check("abort 后继续丢弃数据", error == ByteIoError::Aborted);
  }

  // 4. 连接断开与其它异常的错误映射。
  {
    auto stream = std::make_shared<FakeStream>();
    auto body = std::make_shared<QueuedBodyReader>(stream, 64);
    body->on_finish(std::make_exception_ptr(drogon::StreamError(
        drogon::StreamErrorCode::kConnectionBroken, "peer closed")));
    ByteIoError error = ByteIoError::Io;
    read_string(*body, 4, &error);
    checks.check("连接断开映射 Disconnected",
                 error == ByteIoError::Disconnected);

    auto other_stream = std::make_shared<FakeStream>();
    auto other = std::make_shared<QueuedBodyReader>(other_stream, 64);
    other->on_finish(
        std::make_exception_ptr(std::runtime_error("decode failed")));
    error = ByteIoError::Disconnected;
    read_string(*other, 4, &error);
    checks.check("普通异常映射 Io", error == ByteIoError::Io);
  }

  // 5. 空 buffer 与跨线程读取。
  {
    auto stream = std::make_shared<FakeStream>();
    auto body = std::make_shared<QueuedBodyReader>(stream, 64);
    checks.check("空 buffer 返回 0",
                 body->read(std::span<std::byte>{}).value() == 0);
    body->on_data("xyz", 3);
    checks.check("首次读取绑定线程", read_string(*body, 1) == "x");
    bool cross_thread_ok = false;
    std::thread worker([&] {
      ByteIoError error = ByteIoError::Io;
      read_string(*body, 2, &error);
      cross_thread_ok = error == ByteIoError::InvalidArgument;
    });
    worker.join();
    checks.check("切换消费者线程返回 InvalidArgument", cross_thread_ok);
    body->on_finish(nullptr);
  }

  // 6. to_string 覆盖新增错误值。
  {
    checks.check("Disconnected 名称",
                 tagimg::io::to_string(ByteIoError::Disconnected) ==
                     "Disconnected");
  }

  std::cout << "passed " << checks.passed << ", failed " << checks.failed
            << '\n';
  return checks.failed == 0 ? 0 : 1;
}
