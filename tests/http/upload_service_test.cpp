#include "http/upload_service.hpp"

#include <atomic>
#include <memory>
#include <string>
#include <utility>

#include <drogon/HttpRequest.h>
#include <drogon/RequestStream.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

namespace tagimg {
namespace {

using upload::CreateUploadTaskResult;
using upload::IUploadTask;
using upload::IUploadTaskManager;
using upload::UploadResult;
using upload::UploadTaskCreateInput;
using upload::UploadTaskError;
using upload::UploadTaskErrorInfo;
using upload::UploadTaskKey;
using upload::UploadTaskState;

class FakeTask final : public IUploadTask {
public:
  FakeTask(UploadTaskKey key, std::size_t count)
      : key_(std::move(key)), image_count_(count) {
  }

  [[nodiscard]] UploadTaskKey key() const override {
    return key_;
  }

  [[nodiscard]] std::size_t image_count() const override {
    return image_count_;
  }

  [[nodiscard]] Result<void, UploadTaskError>
  write_from(std::size_t image_index,
             std::shared_ptr<io::IByteReader> reader) override {
    ++write_calls;
    last_index = image_index;
    last_reader = std::move(reader);
    if (write_error) {
      return Result<void, UploadTaskError>::err(*write_error);
    }
    return Result<void, UploadTaskError>::ok();
  }

  [[nodiscard]] Result<void, UploadTaskError> submit() override {
    return Result<void, UploadTaskError>::ok();
  }

  [[nodiscard]] UploadTaskState state() const override {
    return current_state;
  }

  [[nodiscard]] std::optional<UploadResult> result() const override {
    return std::nullopt;
  }

  [[nodiscard]] std::optional<UploadTaskErrorInfo> error() const override {
    return std::nullopt;
  }

  UploadTaskState current_state = UploadTaskState::Created;
  std::optional<UploadTaskError> write_error;
  std::size_t write_calls = 0;
  std::size_t last_index = 0;
  std::shared_ptr<io::IByteReader> last_reader;

private:
  UploadTaskKey key_;
  std::size_t image_count_;
};

class FakeManager final : public IUploadTaskManager {
public:
  [[nodiscard]] Result<CreateUploadTaskResult, UploadTaskError>
  create(UploadTaskCreateInput) override {
    return Result<CreateUploadTaskResult, UploadTaskError>::err(
        UploadTaskError::QueueFull);
  }

  [[nodiscard]] std::shared_ptr<IUploadTask>
  find(const UploadTaskKey &key) const override {
    if (task && task->key().value == key.value) {
      return task;
    }
    return nullptr;
  }

  std::shared_ptr<FakeTask> task;
};

class FakeStream final : public drogon::RequestStream {
public:
  void setStreamReader(drogon::RequestStreamReaderPtr reader) override {
    reader_ = std::move(reader);
  }

  void pause() override {
    ++pause_calls;
  }

  void resume() override {
    ++resume_calls;
  }

  drogon::RequestStreamReaderPtr reader_;
  std::atomic<int> pause_calls{0};
  std::atomic<int> resume_calls{0};
};

struct ResponseCapture {
  bool called = false;
  drogon::HttpResponsePtr response;
};

nlohmann::json body_json(const drogon::HttpResponsePtr &response) {
  return nlohmann::json::parse(response->body());
}

class UploadServiceTest : public ::testing::Test {
protected:
  void SetUp() override {
    manager_ = std::make_shared<FakeManager>();
    task_ = std::make_shared<FakeTask>(UploadTaskKey{"task-1"}, 2);
    manager_->task = task_;
    stream_ = std::make_shared<FakeStream>();
    service_ = std::make_shared<UploadService>(manager_, 8);
  }

  ResponseCapture put(const std::string &task_id, const std::string &index,
                      const std::string &content_length = "") {
    auto request = drogon::HttpRequest::newHttpRequest();
    if (!content_length.empty()) {
      request->addHeader("content-length", content_length);
    }
    ResponseCapture capture;
    drogon::RequestStreamPtr base_stream = stream_;
    service_->handle_put(
        request, std::move(base_stream),
        [&capture](const drogon::HttpResponsePtr &response) {
          capture.called = true;
          capture.response = response;
        },
        task_id, index);
    return capture;
  }

  std::shared_ptr<FakeManager> manager_;
  std::shared_ptr<FakeTask> task_;
  std::shared_ptr<FakeStream> stream_;
  std::shared_ptr<UploadService> service_;
};

TEST_F(UploadServiceTest, RejectsMalformedIndex) {
  auto capture = put("task-1", "not-a-number");
  ASSERT_TRUE(capture.called);
  EXPECT_EQ(capture.response->statusCode(), drogon::k400BadRequest);
  EXPECT_EQ(body_json(capture.response)["error"]["code"], "INVALID_ARGUMENT");
}

TEST_F(UploadServiceTest, ReturnsTaskNotFound) {
  auto capture = put("missing", "0");
  ASSERT_TRUE(capture.called);
  EXPECT_EQ(capture.response->statusCode(), drogon::k404NotFound);
  EXPECT_EQ(body_json(capture.response)["error"]["code"], "TASK_NOT_FOUND");
}

TEST_F(UploadServiceTest, RejectsTaskThatNoLongerAcceptsWrites) {
  task_->current_state = UploadTaskState::Ready;
  auto capture = put("task-1", "0");
  ASSERT_TRUE(capture.called);
  EXPECT_EQ(capture.response->statusCode(), drogon::k409Conflict);
  EXPECT_EQ(body_json(capture.response)["error"]["code"], "INVALID_STATE");
}

TEST_F(UploadServiceTest, RejectsIndexOutOfRange) {
  auto capture = put("task-1", "2");
  ASSERT_TRUE(capture.called);
  EXPECT_EQ(capture.response->statusCode(), drogon::k400BadRequest);
  EXPECT_EQ(body_json(capture.response)["error"]["code"], "INDEX_OUT_OF_RANGE");
}

TEST_F(UploadServiceTest, RejectsDeclaredContentLengthOverLimit) {
  auto capture = put("task-1", "0", "9");
  ASSERT_TRUE(capture.called);
  EXPECT_EQ(capture.response->statusCode(), drogon::k413RequestEntityTooLarge);
  EXPECT_EQ(body_json(capture.response)["error"]["code"], "IMAGE_TOO_LARGE");
  EXPECT_EQ(task_->write_calls, 0u);
  EXPECT_EQ(stream_->reader_, nullptr);
}

TEST_F(UploadServiceTest, MapsImmediateWriteFailure) {
  task_->write_error = UploadTaskError::DuplicateImageIndex;
  auto capture = put("task-1", "0");
  ASSERT_TRUE(capture.called);
  EXPECT_EQ(capture.response->statusCode(), drogon::k409Conflict);
  EXPECT_EQ(body_json(capture.response)["error"]["code"],
            "DUPLICATE_IMAGE_INDEX");
  EXPECT_EQ(stream_->reader_, nullptr);
}

TEST_F(UploadServiceTest, Returns202AfterStreamFinishes) {
  auto capture = put("task-1", "1");
  EXPECT_FALSE(capture.called);
  EXPECT_EQ(task_->write_calls, 1u);
  EXPECT_EQ(task_->last_index, 1u);
  ASSERT_NE(stream_->reader_, nullptr);

  stream_->reader_->onStreamData("abc", 3);
  stream_->reader_->onStreamFinish(nullptr);

  ASSERT_TRUE(capture.called);
  EXPECT_EQ(capture.response->statusCode(), drogon::k202Accepted);
}

TEST_F(UploadServiceTest, Returns413WhenStreamExceedsLimit) {
  auto capture = put("task-1", "0");
  ASSERT_NE(stream_->reader_, nullptr);

  stream_->reader_->onStreamData("123456789", 9);

  ASSERT_TRUE(capture.called);
  EXPECT_EQ(capture.response->statusCode(), drogon::k413RequestEntityTooLarge);
  EXPECT_EQ(body_json(capture.response)["error"]["code"], "IMAGE_TOO_LARGE");
  EXPECT_EQ(stream_->pause_calls.load(), 1);
}

TEST_F(UploadServiceTest, MapsStreamConnectionBrokenTo499) {
  auto capture = put("task-1", "0");
  ASSERT_NE(stream_->reader_, nullptr);

  stream_->reader_->onStreamFinish(std::make_exception_ptr(
      drogon::StreamError(drogon::StreamErrorCode::kConnectionBroken,
                          "peer closed")));

  ASSERT_TRUE(capture.called);
  EXPECT_EQ(static_cast<int>(capture.response->statusCode()), 499);
  EXPECT_EQ(body_json(capture.response)["error"]["code"], "READER_FAILED");
}

} // namespace
} // namespace tagimg