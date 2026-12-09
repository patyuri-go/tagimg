#include "http/upload_service.hpp"

#include <atomic>
#include <charconv>
#include <exception>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

#include "drogon-patch/queued_body_reader.hpp"
#include "http/json_helpers.hpp"

namespace tagimg {
namespace {

constexpr std::size_t kDefaultBufferedBytes =
    QueuedBodyReader::kDefaultMaxBufferedBytes;

struct UploadHttpError {
  drogon::HttpStatusCode status;
  const char *code;
  std::string message;
};

[[nodiscard]] std::string_view
upload_error_code(upload::UploadTaskError error) {
  using upload::UploadTaskError;
  switch (error) {
  case UploadTaskError::InvalidArgument:
    return "INVALID_ARGUMENT";
  case UploadTaskError::InvalidState:
    return "INVALID_STATE";
  case UploadTaskError::IndexOutOfRange:
    return "INDEX_OUT_OF_RANGE";
  case UploadTaskError::DuplicateImageIndex:
    return "DUPLICATE_IMAGE_INDEX";
  case UploadTaskError::NotReady:
    return "NOT_READY";
  case UploadTaskError::MissingImage:
    return "MISSING_IMAGE";
  case UploadTaskError::QueueFull:
    return "QUEUE_FULL";
  case UploadTaskError::ReaderFailed:
    return "READER_FAILED";
  case UploadTaskError::StagingFailed:
    return "STAGING_FAILED";
  case UploadTaskError::MetadataMismatch:
    return "METADATA_MISMATCH";
  case UploadTaskError::ScanFailed:
    return "SCAN_FAILED";
  case UploadTaskError::UploadFailed:
    return "UPLOAD_FAILED";
  case UploadTaskError::StorageCleanupFailed:
    return "STORAGE_CLEANUP_FAILED";
  case UploadTaskError::RepositoryFailed:
    return "REPOSITORY_FAILED";
  case UploadTaskError::Cancelled:
    return "CANCELLED";
  case UploadTaskError::Internal:
    return "INTERNAL_ERROR";
  }
  return "INTERNAL_ERROR";
}

[[nodiscard]] UploadHttpError
map_write_error(upload::UploadTaskError error) {
  using upload::UploadTaskError;
  switch (error) {
  case UploadTaskError::InvalidArgument:
    return {drogon::k400BadRequest, "INVALID_ARGUMENT",
            "invalid upload request"};
  case UploadTaskError::IndexOutOfRange:
    return {drogon::k400BadRequest, "INDEX_OUT_OF_RANGE",
            "image index is out of range"};
  case UploadTaskError::InvalidState:
    return {drogon::k409Conflict, "INVALID_STATE",
            "upload task no longer accepts image data"};
  case UploadTaskError::DuplicateImageIndex:
    return {drogon::k409Conflict, "DUPLICATE_IMAGE_INDEX",
            "image index has already been uploaded"};
  case UploadTaskError::QueueFull:
    return {drogon::k503ServiceUnavailable, "QUEUE_FULL",
            "upload queue is full"};
  case UploadTaskError::Cancelled:
    return {drogon::k503ServiceUnavailable, "CANCELLED",
            "upload task was cancelled"};
  default:
    return {drogon::k500InternalServerError, "INTERNAL_ERROR",
            std::string("write_from failed: ") +
                std::string(upload_error_code(error))};
  }
}

[[nodiscard]] Json error_body(const char *code, const std::string &message) {
  return Json{{"error", {{"code", code}, {"message", message}}}};
}

void respond_json(
    const std::function<void(const drogon::HttpResponsePtr &)> &callback,
    drogon::HttpStatusCode status, const char *code,
    const std::string &message) {
  callback(json_response(error_body(code, message), status));
}

void respond_accepted(
    const std::function<void(const drogon::HttpResponsePtr &)> &callback) {
  auto response = drogon::HttpResponse::newHttpResponse();
  response->setStatusCode(drogon::k202Accepted);
  response->setContentTypeString("text/plain");
  callback(response);
}

[[nodiscard]] bool is_connection_broken(const std::exception_ptr &error) {
  if (!error) {
    return false;
  }
  try {
    std::rethrow_exception(error);
  } catch (const drogon::StreamError &stream_error) {
    return stream_error.code() == drogon::StreamErrorCode::kConnectionBroken;
  } catch (...) {
  }
  return false;
}

[[nodiscard]] bool parse_size(std::string_view text, std::size_t &out) {
  if (text.empty()) {
    return false;
  }
  std::size_t value = 0;
  const auto *begin = text.data();
  const auto *end = begin + text.size();
  const auto result = std::from_chars(begin, end, value);
  if (result.ec != std::errc{} || result.ptr != end) {
    return false;
  }
  out = value;
  return true;
}

} // namespace

UploadService::UploadService(
    std::shared_ptr<upload::IUploadTaskManager> manager,
    std::size_t max_image_bytes)
    : manager_(std::move(manager)), max_image_bytes_(max_image_bytes) {
}

void UploadService::handle_put(
    const drogon::HttpRequestPtr &request, drogon::RequestStreamPtr &&stream,
    std::function<void(const drogon::HttpResponsePtr &)> &&callback,
    std::string task_id, std::string index_text) const {
  auto responded = std::make_shared<std::atomic<bool>>(false);
  const auto respond_once = [responded, callback](
                                drogon::HttpStatusCode status, const char *code,
                                const std::string &message) {
    if (responded->exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    respond_json(callback, status, code, message);
  };
  const auto accept_once = [responded, callback]() {
    if (responded->exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    respond_accepted(callback);
  };

  if (!manager_) {
    respond_once(drogon::k503ServiceUnavailable, "SERVICE_UNAVAILABLE",
                 "upload manager is not configured");
    return;
  }

  std::size_t index = 0;
  if (!parse_size(index_text, index)) {
    respond_once(drogon::k400BadRequest, "INVALID_ARGUMENT",
                 "image index must be a non-negative integer");
    return;
  }

  if (max_image_bytes_ != 0) {
    const std::string content_length = request->getHeader("content-length");
    if (!content_length.empty()) {
      std::size_t declared = 0;
      if (!parse_size(content_length, declared)) {
        respond_once(drogon::k400BadRequest, "INVALID_ARGUMENT",
                     "Content-Length is not a valid integer");
        return;
      }
      if (declared > max_image_bytes_) {
        respond_once(drogon::k413RequestEntityTooLarge, "IMAGE_TOO_LARGE",
                     "image exceeds the configured upload limit");
        return;
      }
    }
  }

  auto task = manager_->find(upload::UploadTaskKey{std::move(task_id)});
  if (!task) {
    respond_once(drogon::k404NotFound, "TASK_NOT_FOUND",
                 "upload task does not exist");
    return;
  }

  const auto state = task->state();
  if (state != upload::UploadTaskState::Created &&
      state != upload::UploadTaskState::Writing) {
    respond_once(drogon::k409Conflict, "INVALID_STATE",
                 "upload task no longer accepts image data");
    return;
  }

  if (index >= task->image_count()) {
    respond_once(drogon::k400BadRequest, "INDEX_OUT_OF_RANGE",
                 "image index is out of range");
    return;
  }

  if (!stream) {
    respond_once(drogon::k500InternalServerError, "INTERNAL_ERROR",
                 "request stream is unavailable");
    return;
  }

  auto stream_for_reader = stream;
  auto body = std::make_shared<QueuedBodyReader>(
      std::move(stream), kDefaultBufferedBytes, max_image_bytes_);
  body->set_finish_observer(
      [respond_once, accept_once](std::exception_ptr error,
                                  bool exceeded_limit) {
        if (exceeded_limit) {
          respond_once(drogon::k413RequestEntityTooLarge, "IMAGE_TOO_LARGE",
                       "image exceeds the configured upload limit");
          return;
        }
        if (is_connection_broken(error)) {
          respond_once(static_cast<drogon::HttpStatusCode>(499),
                       "READER_FAILED", "client disconnected during upload");
          return;
        }
        if (error) {
          respond_once(drogon::k400BadRequest, "READER_FAILED",
                       "failed to read the request body");
          return;
        }
        accept_once();
      });

  const auto written = task->write_from(index, body);
  if (!written) {
    const auto mapped = map_write_error(written.error());
    body->abort();
    respond_once(mapped.status, mapped.code, mapped.message);
    return;
  }

  // write_from 成功后 reader 所有权已转给任务；这里只注册 Drogon 的
  // 流回调。请求体到达时会由 QueuedBodyReader 入队，任务线程消费。
  try {
    stream_for_reader->setStreamReader(body->make_reader());
  } catch (...) {
    body->abort();
    respond_once(drogon::k500InternalServerError, "INTERNAL_ERROR",
                 "failed to start request stream");
  }
}

} // namespace tagimg