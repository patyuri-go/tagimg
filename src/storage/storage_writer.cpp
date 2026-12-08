#include "storage/storage_writer.hpp"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "common/uuid.hpp"
#include "io/http_upload.hpp"

namespace tagimg::storage {
namespace {

bool is_http_url(std::string_view url) {
  return url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0;
}

std::string trim_trailing_slash(std::string value) {
  while (!value.empty() && value.back() == '/') {
    value.pop_back();
  }
  return value;
}

std::string resolve_url(std::string_view base, std::string_view value) {
  if (is_http_url(value)) {
    return std::string(value);
  }
  if (!value.empty() && value.front() == '/') {
    return std::string(base) + std::string(value);
  }
  return std::string(base) + "/" + std::string(value);
}

StorageWriteError map_http_status(int http_status) {
  switch (http_status) {
  case 400:
  case 404:
  case 422:
    return StorageWriteError::InvalidArgument;
  case 409:
    return StorageWriteError::Conflict;
  case 413:
    return StorageWriteError::TooLarge;
  case 415:
    return StorageWriteError::UnsupportedMedia;
  case 401:
  case 403:
  case 429:
    return StorageWriteError::Unavailable;
  default:
    if (http_status >= 500 && http_status < 600) {
      return StorageWriteError::Unavailable;
    }
    return StorageWriteError::ResponseInvalid;
  }
}

StorageWriteError map_http_error(io::HttpUploadError error) {
  switch (error) {
  case io::HttpUploadError::InvalidArgument:
    return StorageWriteError::InvalidArgument;
  case io::HttpUploadError::ConnectFailed:
    return StorageWriteError::ConnectFailed;
  case io::HttpUploadError::Timeout:
    return StorageWriteError::Timeout;
  case io::HttpUploadError::HttpError:
    return StorageWriteError::ResponseInvalid;
  case io::HttpUploadError::ReadFailed:
    return StorageWriteError::ReadFailed;
  case io::HttpUploadError::ResponseFailed:
    return StorageWriteError::ResponseInvalid;
  }
  return StorageWriteError::Internal;
}

io::ByteIoError map_finish_error(StorageWriteError error) {
  switch (error) {
  case StorageWriteError::InvalidArgument:
    return io::ByteIoError::InvalidArgument;
  case StorageWriteError::ConnectFailed:
  case StorageWriteError::Unavailable:
    return io::ByteIoError::Disconnected;
  case StorageWriteError::Timeout:
  case StorageWriteError::ReadFailed:
  case StorageWriteError::Internal:
    return io::ByteIoError::Io;
  case StorageWriteError::TooLarge:
    return io::ByteIoError::TooLarge;
  case StorageWriteError::ResponseInvalid:
  case StorageWriteError::UnsupportedMedia:
  case StorageWriteError::Conflict:
    return io::ByteIoError::InvalidArgument;
  case StorageWriteError::Aborted:
    return io::ByteIoError::Aborted;
  }
  return io::ByteIoError::Io;
}

class EmptyByteReader final : public io::IByteReader {
public:
  [[nodiscard]] Result<std::size_t, io::ByteIoError>
  read(std::span<std::byte>) override {
    return 0;
  }
};

struct StreamState {
  std::mutex mutex;
  std::condition_variable cv;
  std::vector<std::byte> buffer;
  bool eof = false;
  bool aborted = false;
  bool failed = false;
  std::optional<io::ByteIoError> error;
  std::size_t max_bytes = 0;
  std::size_t bytes_written = 0;
};

class BlockingStreamReader final : public io::IByteReader {
public:
  explicit BlockingStreamReader(std::shared_ptr<StreamState> state)
      : state_(std::move(state)) {
  }

  [[nodiscard]] Result<std::size_t, io::ByteIoError>
  read(std::span<std::byte> buffer) override {
    std::unique_lock lock(state_->mutex);
    state_->cv.wait(lock, [this] {
      return state_->aborted || state_->failed || state_->eof ||
             !state_->buffer.empty();
    });
    if (state_->aborted || state_->failed) {
      return state_->error.value_or(io::ByteIoError::Aborted);
    }
    if (state_->buffer.empty()) {
      return 0;
    }
    const std::size_t count =
        std::min(buffer.size(), state_->buffer.size());
    std::memcpy(buffer.data(), state_->buffer.data(), count);
    state_->buffer.erase(state_->buffer.begin(),
                         state_->buffer.begin() +
                             static_cast<std::ptrdiff_t>(count));
    state_->cv.notify_all();
    return count;
  }

  void abort() noexcept override {
    std::lock_guard lock(state_->mutex);
    state_->aborted = true;
    state_->cv.notify_all();
  }

private:
  std::shared_ptr<StreamState> state_;
};

class StorageWriter final : public IStorageWriter {
public:
  explicit StorageWriter(StorageWriterConfig config)
      : config_(std::move(config)),
        base_url_(trim_trailing_slash(config_.base_url)),
        state_(std::make_shared<StreamState>()) {
    options_.connect_timeout_seconds = config_.connect_timeout_seconds;
    options_.total_timeout_seconds = config_.total_timeout_seconds;
    options_.max_response_bytes = config_.max_response_bytes;
    state_->max_bytes = config_.max_upload_bytes;
  }

  ~StorageWriter() override {
    if (thread_.joinable()) {
      {
        std::lock_guard lock(state_->mutex);
        state_->aborted = true;
        state_->cv.notify_all();
      }
      thread_.join();
    }
  }

  [[nodiscard]] Result<std::unique_ptr<io::IByteWriter>, StorageWriteError>
  open_write() override {
    if (opened_) {
      return StorageWriteError::InvalidArgument;
    }
    opened_ = true;

    uploader_ = io::make_http_uploader();
    if (uploader_ == nullptr) {
      return StorageWriteError::ConnectFailed;
    }

    const std::string create_url = base_url_ + "/api/storages/" +
                                   config_.storage_id + "/uploads";
    EmptyByteReader empty_reader;
    const std::span<const std::string> no_headers;
    auto created = uploader_->request(io::HttpMethod::Post, create_url,
                                      no_headers, empty_reader, 0, options_);
    if (!created) {
      return map_http_error(created.error());
    }
    if (created->http_status < 200 || created->http_status >= 300) {
      return map_http_status(created->http_status);
    }

    std::string upload_url;
    std::string commit_url;
    std::size_t response_max_upload = 0;
    try {
      const nlohmann::json root =
          nlohmann::json::parse(created->body.begin(), created->body.end());
      if (!root.is_object()) {
        return StorageWriteError::ResponseInvalid;
      }
      upload_url = root.at("upload_url").get<std::string>();
      commit_url = root.at("commit_url").get<std::string>();
      response_max_upload = root.at("max_upload_bytes").get<std::size_t>();
    } catch (const nlohmann::json::exception &) {
      return StorageWriteError::ResponseInvalid;
    }
    if (upload_url.empty() || commit_url.empty() ||
        response_max_upload == 0) {
      return StorageWriteError::ResponseInvalid;
    }

    upload_url_ = resolve_url(base_url_, upload_url);
    commit_url_ = resolve_url(base_url_, commit_url);
    const std::size_t max_bytes =
        std::min(config_.max_upload_bytes, response_max_upload);
    if (max_bytes == 0) {
      return StorageWriteError::ResponseInvalid;
    }
    state_->max_bytes = max_bytes;

    try {
      thread_ = std::thread([this] { put(); });
    } catch (const std::system_error &) {
      return StorageWriteError::Internal;
    }

    std::unique_ptr<io::IByteWriter> writer =
        std::make_unique<UploadByteWriter>(*this);
    return writer;
  }

  [[nodiscard]] Result<domain::EntityId, StorageWriteError> wait() override {
    std::unique_lock lock(mutex_);
    if (!finished_) {
      return StorageWriteError::Aborted;
    }
    if (wait_result_.has_value()) {
      return *wait_result_;
    }
    if (finish_result_.has_value() && !*finish_result_) {
      return StorageWriteError::Aborted;
    }
    lock.unlock();

    Result<domain::EntityId, StorageWriteError> result =
        StorageWriteError::Internal;
    EmptyByteReader empty_reader;
    const std::span<const std::string> no_headers;
    auto committed = uploader_->request(io::HttpMethod::Post, commit_url_,
                                        no_headers, empty_reader, 0, options_);
    if (!committed) {
      result = map_http_error(committed.error());
    } else if (committed->http_status < 200 ||
               committed->http_status >= 300) {
      result = map_http_status(committed->http_status);
    } else {
      try {
        const nlohmann::json root =
            nlohmann::json::parse(committed->body.begin(),
                                  committed->body.end());
        if (!root.is_object()) {
          result = StorageWriteError::ResponseInvalid;
        } else {
          const std::string entity_id =
              root.at("entity_id").get<std::string>();
          if (entity_id.empty()) {
            result = StorageWriteError::ResponseInvalid;
          } else {
            result = domain::EntityId{entity_id};
          }
        }
      } catch (const nlohmann::json::exception &) {
        result = StorageWriteError::ResponseInvalid;
      }
    }

    lock.lock();
    wait_result_ = result;
    return *wait_result_;
  }

private:
  class UploadByteWriter final : public io::IByteWriter {
  public:
    explicit UploadByteWriter(StorageWriter &owner) : owner_(owner) {
    }

    [[nodiscard]] Result<std::size_t, io::ByteIoError>
    write(std::span<const std::byte> buffer) override {
      return owner_.write(buffer);
    }

    [[nodiscard]] Result<void, io::ByteIoError> finish() override {
      return owner_.finish();
    }

  private:
    StorageWriter &owner_;
  };

  void put() {
    auto reader = std::make_shared<BlockingStreamReader>(state_);
    const std::array<std::string, 1> headers = {
        "Content-Type: application/octet-stream"};
    auto uploaded = uploader_->request(io::HttpMethod::Put, upload_url_,
                                       headers, *reader, 0, options_);
    std::lock_guard lock(state_->mutex);
    // 本地写流可能已经记录了 TooLarge/Aborted 等错误；保留第一个错误，
    // 不要让 PUT 线程用后续的读失败覆盖它。
    if (!state_->failed && !state_->aborted) {
      if (!uploaded) {
        state_->failed = true;
        state_->error = map_finish_error(map_http_error(uploaded.error()));
      } else if (uploaded->http_status < 200 ||
                 uploaded->http_status >= 300) {
        state_->failed = true;
        state_->error =
            map_finish_error(map_http_status(uploaded->http_status));
      }
    }
    state_->cv.notify_all();
  }

  [[nodiscard]] Result<std::size_t, io::ByteIoError>
  write(std::span<const std::byte> buffer) {
    std::unique_lock lock(state_->mutex);
    if (state_->aborted || state_->failed) {
      return state_->error.value_or(io::ByteIoError::Aborted);
    }
    if (state_->eof) {
      return io::ByteIoError::InvalidArgument;
    }
    if (buffer.empty()) {
      return 0;
    }
    if (state_->bytes_written + buffer.size() > state_->max_bytes) {
      state_->failed = true;
      state_->aborted = true;
      state_->error = io::ByteIoError::TooLarge;
      state_->cv.notify_all();
      return io::ByteIoError::TooLarge;
    }
    state_->buffer.insert(state_->buffer.end(), buffer.begin(), buffer.end());
    state_->bytes_written += buffer.size();
    state_->cv.notify_all();

    constexpr std::size_t kBufferCap = 1024 * 1024;
    state_->cv.wait(lock, [this] {
      return state_->aborted || state_->failed || state_->eof ||
             state_->buffer.size() <= kBufferCap;
    });
    if (state_->aborted || state_->failed) {
      return state_->error.value_or(io::ByteIoError::Aborted);
    }
    if (state_->eof) {
      return io::ByteIoError::InvalidArgument;
    }
    return buffer.size();
  }

  [[nodiscard]] Result<void, io::ByteIoError> finish() {
    std::unique_lock lock(mutex_);
    if (finished_) {
      if (finish_result_.has_value()) {
        return *finish_result_;
      }
      return io::ByteIoError::Io;
    }
    finished_ = true;
    {
      std::lock_guard state_lock(state_->mutex);
      state_->eof = true;
      state_->cv.notify_all();
    }
    lock.unlock();
    if (thread_.joinable()) {
      thread_.join();
    }
    lock.lock();

    std::lock_guard state_lock(state_->mutex);
    if (state_->failed || state_->aborted) {
      finish_result_ = state_->error.value_or(io::ByteIoError::Aborted);
    } else {
      finish_result_ = Result<void, io::ByteIoError>::ok();
    }
    return *finish_result_;
  }

  StorageWriterConfig config_;
  std::string base_url_;
  io::HttpUploadOptions options_;
  std::shared_ptr<StreamState> state_;
  std::unique_ptr<io::IHttpUploader> uploader_;
  std::string upload_url_;
  std::string commit_url_;
  std::thread thread_;
  std::mutex mutex_;
  bool opened_ = false;
  bool finished_ = false;
  std::optional<Result<void, io::ByteIoError>> finish_result_;
  std::optional<Result<domain::EntityId, StorageWriteError>> wait_result_;
};

class StorageWriterFactory final : public IStorageWriterFactory {
public:
  explicit StorageWriterFactory(StorageWriterConfig config)
      : config_(std::move(config)), valid_(is_valid(config_)) {
  }

  [[nodiscard]] Result<std::unique_ptr<IStorageWriter>, StorageWriteError>
  create() override {
    if (!valid_) {
      return StorageWriteError::InvalidArgument;
    }
    return std::unique_ptr<IStorageWriter>(
        std::make_unique<StorageWriter>(config_));
  }

private:
  static bool is_valid(const StorageWriterConfig &config) {
    return is_http_url(config.base_url) && !config.storage_id.empty() &&
           is_uuid(config.storage_id) && config.connect_timeout_seconds > 0 &&
           config.total_timeout_seconds > 0 && config.max_upload_bytes > 0 &&
           config.max_response_bytes > 0;
  }

  StorageWriterConfig config_;
  bool valid_;
};

} // namespace

std::unique_ptr<IStorageWriterFactory>
make_storage_writer_factory(StorageWriterConfig config) {
  return std::make_unique<StorageWriterFactory>(std::move(config));
}

} // namespace tagimg::storage