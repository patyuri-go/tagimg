#include "upload/upload_task_manager.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "cache/cache_object.hpp"
#include "cache/image_cache_store.hpp"
#include "domain/image.hpp"
#include "image/image_metadata.hpp"
#include "io/byte_io.hpp"
#include "job/scan_tags.hpp"

namespace tagimg::upload {
namespace {

constexpr std::size_t kIoBufferSize = 64 * 1024;
constexpr std::size_t kProbePrefixLimit = 64 * 1024;

std::uint64_t random_u64() {
  static std::mutex mutex;
  static std::mt19937_64 engine([] {
    std::random_device device;
    std::seed_seq seed{device(), device(), device(), device()};
    return std::mt19937_64(seed);
  }());
  std::lock_guard<std::mutex> lock(mutex);
  return engine();
}

// 进程内任务 key：随机 UUID v4 文本，不持久化。
std::string make_task_key() {
  std::array<std::uint8_t, 16> bytes{};
  const std::uint64_t high = random_u64();
  const std::uint64_t low = random_u64();
  for (std::size_t i = 0; i < 8; ++i) {
    bytes[i] = static_cast<std::uint8_t>(high >> (56 - i * 8));
    bytes[i + 8] = static_cast<std::uint8_t>(low >> (56 - i * 8));
  }
  bytes[6] = static_cast<std::uint8_t>((bytes[6] & 0x0F) | 0x40);
  bytes[8] = static_cast<std::uint8_t>((bytes[8] & 0x3F) | 0x80);

  char text[37] = {};
  std::snprintf(
      text, sizeof(text),
      "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
      bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6],
      bytes[7], bytes[8], bytes[9], bytes[10], bytes[11], bytes[12], bytes[13],
      bytes[14], bytes[15]);
  return text;
}

std::optional<domain::LocalDateTime>
parse_local_datetime(const std::string &text) {
  int year = 0;
  int month = 0;
  int day = 0;
  int hour = 0;
  int minute = 0;
  int second = 0;
  if (std::sscanf(text.c_str(), "%4d-%2d-%2d %2d:%2d:%2d", &year, &month, &day,
                  &hour, &minute, &second) != 6) {
    return std::nullopt;
  }
  if (hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 ||
      second > 59) {
    return std::nullopt;
  }
  const std::chrono::year_month_day date{
      std::chrono::year{year},
      std::chrono::month{static_cast<unsigned int>(month)},
      std::chrono::day{static_cast<unsigned int>(day)}};
  if (!date.ok()) {
    return std::nullopt;
  }
  const auto point = std::chrono::sys_days{date} + std::chrono::hours{hour} +
                     std::chrono::minutes{minute} +
                     std::chrono::seconds{second};
  return domain::LocalDateTime{
      std::chrono::duration_cast<domain::LocalDateTime::duration>(
          point.time_since_epoch())};
}

domain::Timestamp now_utc() {
  return std::chrono::time_point_cast<domain::Timestamp::duration>(
      std::chrono::system_clock::now());
}

UploadTaskError map_repository_error(TagimgRepositoryError error) {
  switch (error) {
  case TagimgRepositoryError::InvalidArgument:
  case TagimgRepositoryError::DuplicateImage:
  case TagimgRepositoryError::UnknownTag:
  case TagimgRepositoryError::UnknownArtist:
  case TagimgRepositoryError::TagHierarchyMissing:
    return UploadTaskError::InvalidArgument;
  case TagimgRepositoryError::ConnectionFailed:
  case TagimgRepositoryError::QueryFailed:
    return UploadTaskError::RepositoryFailed;
  case TagimgRepositoryError::UnknownImage:
  case TagimgRepositoryError::TagNameConflict:
  case TagimgRepositoryError::TagParentNotFound:
  case TagimgRepositoryError::TagCycle:
    return UploadTaskError::RepositoryFailed;
  }
  return UploadTaskError::RepositoryFailed;
}

// 固定线程数、内部队列、可关闭的最小线程池。
class WorkPool {
public:
  using Job = std::function<void()>;

  explicit WorkPool(std::size_t thread_count) {
    workers_.reserve(thread_count);
    for (std::size_t i = 0; i < thread_count; ++i) {
      workers_.emplace_back([this] { worker_loop(); });
    }
  }

  ~WorkPool() {
    stop();
  }

  WorkPool(const WorkPool &) = delete;
  WorkPool &operator=(const WorkPool &) = delete;
  WorkPool(WorkPool &&) = delete;
  WorkPool &operator=(WorkPool &&) = delete;

  // 关闭后返回 false；关闭时排队中的作业会被丢弃。
  bool push(Job job) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_) {
        return false;
      }
      queue_.push_back(std::move(job));
    }
    condition_.notify_one();
    return true;
  }

  void stop() {
    std::deque<Job> discarded;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stopping_ = true;
      discarded.swap(queue_);
    }
    condition_.notify_all();
    for (std::thread &worker : workers_) {
      if (worker.joinable()) {
        worker.join();
      }
    }
    workers_.clear();
  }

private:
  void worker_loop() {
    while (true) {
      Job job;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        condition_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
        if (stopping_) {
          return;
        }
        job = std::move(queue_.front());
        queue_.pop_front();
      }
      job();
    }
  }

  std::mutex mutex_;
  std::condition_variable condition_;
  std::deque<Job> queue_;
  std::vector<std::thread> workers_;
  bool stopping_ = false;
};

struct ManagerShared {
  ManagerShared(UploadTaskManagerConfig config_value,
                UploadTaskManagerDeps deps_value)
      : config(std::move(config_value)), deps(std::move(deps_value)),
        receive_stream_pool(config.receive_stream_threads),
        ingest_task_pool(config.ingest_task_threads) {
  }

  UploadTaskManagerConfig config;
  UploadTaskManagerDeps deps;
  std::atomic<bool> stopping{false};
  WorkPool receive_stream_pool;
  WorkPool ingest_task_pool;
};

class UploadTaskManager;

class UploadTask final : public IUploadTask,
                         public std::enable_shared_from_this<UploadTask> {
public:
  UploadTask(UploadTaskKey key, UploadTaskCreateInput input,
             UploadTaskManager *manager, std::shared_ptr<ManagerShared> shared);

  [[nodiscard]] UploadTaskKey key() const override;
  [[nodiscard]] std::size_t image_count() const override;
  [[nodiscard]] Result<void, UploadTaskError>
  write_from(std::size_t image_index,
             std::shared_ptr<io::IByteReader> reader) override;
  [[nodiscard]] Result<void, UploadTaskError> submit() override;
  [[nodiscard]] UploadTaskState state() const override;
  [[nodiscard]] std::optional<UploadResult> result() const override;
  [[nodiscard]] std::optional<UploadTaskErrorInfo> error() const override;

  void run_staging(std::size_t image_index);
  void run_ingest();
  void cancel();

private:
  friend class UploadTaskManager;

  [[nodiscard]] bool stopping() const;
  bool fail_task(UploadTaskError code, std::optional<std::size_t> image_index,
                 std::string message);
  void succeed(UploadResult result);
  bool scan_image(std::size_t image_index);
  bool merge_metadata(std::size_t image_index, const ImageMetadata &metadata);

  UploadTaskKey key_;
  UploadTaskCreateInput input_;
  UploadTaskManager *manager_;
  std::shared_ptr<ManagerShared> shared_;

  mutable std::mutex mutex_;
  UploadTaskState state_ = UploadTaskState::Created;
  std::vector<std::shared_ptr<cache::ICacheObject>> staged_;
  std::vector<std::shared_ptr<io::IByteReader>> readers_;
  std::vector<bool> written_;
  std::vector<bool> staging_;
  std::vector<bool> staged_done_;
  std::size_t staged_count_ = 0;
  std::size_t staging_count_ = 0;
  std::size_t scanned_tag_count_ = 0;
  std::optional<UploadResult> result_;
  std::optional<UploadTaskErrorInfo> error_;
};

class UploadTaskManager final : public IUploadTaskManager {
public:
  UploadTaskManager(UploadTaskManagerConfig config, UploadTaskManagerDeps deps);
  ~UploadTaskManager() override;

  [[nodiscard]] Result<CreateUploadTaskResult, UploadTaskError>
  create(UploadTaskCreateInput input) override;
  [[nodiscard]] std::shared_ptr<IUploadTask>
  find(const UploadTaskKey &key) const override;

private:
  friend class UploadTask;

  bool
  transition_to_failed(UploadTask &task, UploadTaskError code,
                       std::optional<std::size_t> image_index,
                       std::string message,
                       std::vector<std::shared_ptr<io::IByteReader>> &readers);
  bool transition_to_succeeded(UploadTask &task, UploadResult result);
  void release_active_locked();
  void record_completion_locked(const UploadTaskKey &key);

  mutable std::mutex mutex_;
  bool stopping_ = false;
  std::shared_ptr<ManagerShared> shared_;
  std::unordered_map<std::string, std::shared_ptr<UploadTask>> tasks_;
  mutable std::list<std::string> completed_lru_;
  std::size_t active_count_ = 0;
};

UploadTask::UploadTask(UploadTaskKey key, UploadTaskCreateInput input,
                       UploadTaskManager *manager,
                       std::shared_ptr<ManagerShared> shared)
    : key_(std::move(key)), input_(std::move(input)), manager_(manager),
      shared_(std::move(shared)), staged_(input_.image_count),
      readers_(input_.image_count), written_(input_.image_count, false),
      staging_(input_.image_count, false),
      staged_done_(input_.image_count, false) {
}

UploadTaskKey UploadTask::key() const {
  return key_;
}

std::size_t UploadTask::image_count() const {
  return input_.image_count;
}

Result<void, UploadTaskError>
UploadTask::write_from(std::size_t image_index,
                       std::shared_ptr<io::IByteReader> reader) {
  std::shared_ptr<UploadTask> self;
  bool pushed = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == UploadTaskState::Failed ||
        state_ == UploadTaskState::Succeeded) {
      return UploadTaskError::InvalidState;
    }
    if (stopping()) {
      return UploadTaskError::Cancelled;
    }
    if (state_ != UploadTaskState::Created &&
        state_ != UploadTaskState::Writing) {
      return UploadTaskError::InvalidState;
    }
    if (image_index >= input_.image_count) {
      return UploadTaskError::IndexOutOfRange;
    }
    if (written_[image_index]) {
      return UploadTaskError::DuplicateImageIndex;
    }
    if (!reader) {
      return UploadTaskError::InvalidArgument;
    }

    readers_[image_index] = std::move(reader);
    written_[image_index] = true;
    staging_[image_index] = true;
    ++staging_count_;
    if (state_ == UploadTaskState::Created) {
      state_ = UploadTaskState::Writing;
    }
    self = shared_from_this();
    pushed = shared_->receive_stream_pool.push(
        [self, image_index] { self->run_staging(image_index); });
  }

  if (!pushed) {
    fail_task(UploadTaskError::Cancelled, std::nullopt,
              "upload task manager is stopping");
    return UploadTaskError::Cancelled;
  }
  return {};
}

Result<void, UploadTaskError> UploadTask::submit() {
  bool pushed = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == UploadTaskState::Failed) {
      return error_ ? error_->code : UploadTaskError::InvalidState;
    }
    if (state_ == UploadTaskState::Succeeded ||
        state_ == UploadTaskState::Submitting) {
      return UploadTaskError::InvalidState;
    }
    if (stopping()) {
      return UploadTaskError::Cancelled;
    }
    for (const bool staging : staging_) {
      if (staging) {
        return UploadTaskError::NotReady;
      }
    }
    if (staged_count_ < input_.image_count) {
      return UploadTaskError::MissingImage;
    }

    state_ = UploadTaskState::Submitting;
    std::shared_ptr<UploadTask> self = shared_from_this();
    pushed = shared_->ingest_task_pool.push([self] { self->run_ingest(); });
  }

  if (!pushed) {
    fail_task(UploadTaskError::Cancelled, std::nullopt,
              "upload task manager is stopping");
    return UploadTaskError::Cancelled;
  }
  return {};
}

UploadTaskState UploadTask::state() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return state_;
}

std::optional<UploadResult> UploadTask::result() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return result_;
}

std::optional<UploadTaskErrorInfo> UploadTask::error() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return error_;
}

bool UploadTask::stopping() const {
  return shared_->stopping.load(std::memory_order_acquire);
}

void UploadTask::run_staging(std::size_t image_index) {
  std::shared_ptr<io::IByteReader> reader;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == UploadTaskState::Failed ||
        state_ == UploadTaskState::Succeeded) {
      return;
    }
    if (stopping()) {
      return;
    }
    reader = readers_[image_index];
  }
  if (!reader) {
    return;
  }

  UnstoredImageCacheSpec spec;
  spec.extension = "bin";
  auto created = shared_->deps.image_cache->create_transient(spec);
  if (!created) {
    fail_task(UploadTaskError::StagingFailed, image_index,
              std::string("create transient object failed: ") +
                  std::string(cache::to_string(created.error())));
    return;
  }
  std::shared_ptr<cache::ICacheObject> staged(std::move(*created));

  auto opened = staged->open_write();
  if (!opened) {
    fail_task(UploadTaskError::StagingFailed, image_index,
              std::string("open staging write failed: ") +
                  std::string(cache::to_string(opened.error())));
    return;
  }
  std::unique_ptr<io::IByteWriter> writer = std::move(*opened);

  std::array<std::byte, kIoBufferSize> buffer{};
  std::size_t total_bytes = 0;
  while (true) {
    if (stopping()) {
      return;
    }
    auto chunk = reader->read(buffer);
    if (!chunk) {
      fail_task(UploadTaskError::ReaderFailed, image_index,
                std::string("read image stream failed: ") +
                    std::string(io::to_string(chunk.error())));
      return;
    }
    const std::size_t bytes = *chunk;
    if (bytes == 0) {
      break;
    }
    if (bytes > shared_->config.max_image_bytes - total_bytes) {
      fail_task(UploadTaskError::StagingFailed, image_index,
                "image exceeds max_image_bytes");
      return;
    }
    std::size_t offset = 0;
    while (offset < bytes) {
      auto written = writer->write(
          std::span<const std::byte>(buffer.data() + offset, bytes - offset));
      if (!written || *written == 0) {
        fail_task(UploadTaskError::StagingFailed, image_index,
                  "write staging object failed");
        return;
      }
      offset += *written;
    }
    total_bytes += bytes;
  }

  auto finished = writer->finish();
  if (!finished) {
    fail_task(UploadTaskError::StagingFailed, image_index,
              std::string("finish staging object failed: ") +
                  std::string(io::to_string(finished.error())));
    return;
  }
  writer.reset();

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == UploadTaskState::Failed ||
        state_ == UploadTaskState::Succeeded) {
      return;
    }
    if (stopping()) {
      return;
    }
    staged_[image_index] = std::move(staged);
    staged_done_[image_index] = true;
    staging_[image_index] = false;
    readers_[image_index].reset();
    if (staging_count_ > 0) {
      --staging_count_;
    }
    ++staged_count_;
    if (state_ == UploadTaskState::Writing &&
        staged_count_ == input_.image_count) {
      state_ = UploadTaskState::Ready;
    }
  }
}

bool UploadTask::scan_image(std::size_t image_index) {
  const std::shared_ptr<cache::ICacheObject> &staged = staged_[image_index];
  if (!staged) {
    fail_task(UploadTaskError::ScanFailed, image_index,
              "staged image is missing");
    return false;
  }

  // 前缀探测与元数据读取分开流：先读一小段，再从流首重新读元数据。
  std::vector<std::byte> prefix;
  prefix.reserve(kProbePrefixLimit);
  auto prefix_reader = staged->open_read();
  if (!prefix_reader) {
    fail_task(UploadTaskError::ScanFailed, image_index,
              std::string("open staged image for probe failed: ") +
                  std::string(cache::to_string(prefix_reader.error())));
    return false;
  }
  std::array<std::byte, kIoBufferSize> buffer{};
  while (prefix.size() < kProbePrefixLimit) {
    const std::size_t remaining = kProbePrefixLimit - prefix.size();
    const std::size_t request = std::min(remaining, buffer.size());
    auto chunk =
        (*prefix_reader)->read(std::span<std::byte>(buffer.data(), request));
    if (!chunk) {
      fail_task(UploadTaskError::ScanFailed, image_index,
                std::string("read image prefix failed: ") +
                    std::string(io::to_string(chunk.error())));
      return false;
    }
    if (*chunk == 0) {
      break;
    }
    prefix.insert(prefix.end(), buffer.data(), buffer.data() + *chunk);
  }
  prefix_reader->reset();

  auto supported = probe_supported_image(prefix);
  if (!supported) {
    fail_task(UploadTaskError::ScanFailed, image_index,
              "probe image format failed");
    return false;
  }
  if (!*supported) {
    fail_task(UploadTaskError::ScanFailed, image_index,
              "unsupported image format");
    return false;
  }

  auto metadata_reader = staged->open_read();
  if (!metadata_reader) {
    fail_task(UploadTaskError::ScanFailed, image_index,
              std::string("open staged image for metadata failed: ") +
                  std::string(cache::to_string(metadata_reader.error())));
    return false;
  }
  auto metadata = read_image_metadata(**metadata_reader);
  if (!metadata) {
    fail_task(UploadTaskError::ScanFailed, image_index,
              "read image metadata failed");
    return false;
  }
  metadata_reader->reset();

  const std::size_t staged_size = static_cast<std::size_t>(staged->size());

  auto tag_reader = staged->open_read();
  if (!tag_reader) {
    fail_task(UploadTaskError::ScanFailed, image_index,
              std::string("open staged image for tagging failed: ") +
                  std::string(cache::to_string(tag_reader.error())));
    return false;
  }
  auto tags = shared_->deps.tagger->tag_stream(**tag_reader, staged_size);
  if (!tags) {
    fail_task(UploadTaskError::ScanFailed, image_index,
              std::string("tag image failed: ") +
                  std::string(to_string(tags.error())));
    return false;
  }
  tag_reader->reset();

  const std::vector<ArtworkTag> scanned_tags = build_image_scanned_tags(*tags);
  domain::NewImage &image = input_.images[image_index];
  for (const ArtworkTag &tag : scanned_tags) {
    domain::TagRef reference;
    reference.name = tag.name;
    reference.category = tag.category;
    image.tags.push_back(std::move(reference));
  }
  scanned_tag_count_ += scanned_tags.size();

  auto embedding_reader = staged->open_read();
  if (!embedding_reader) {
    fail_task(UploadTaskError::ScanFailed, image_index,
              std::string("open staged image for embedding failed: ") +
                  std::string(cache::to_string(embedding_reader.error())));
    return false;
  }
  auto embedding =
      shared_->deps.embedder->embed_stream(**embedding_reader, staged_size);
  if (!embedding) {
    fail_task(UploadTaskError::ScanFailed, image_index,
              std::string("embed image failed: ") +
                  std::string(to_string(embedding.error())));
    return false;
  }
  embedding_reader->reset();
  image.embedding = std::move(embedding->values);

  return merge_metadata(image_index, *metadata);
}

bool UploadTask::merge_metadata(std::size_t image_index,
                                const ImageMetadata &metadata) {
  domain::NewImage &image = input_.images[image_index];
  // fail_task() 成功把任务置为 Failed 时返回 true；对 merge_metadata()
  // 而言冲突必须报告为失败（false），不能让调用方继续上传/写库。
  const auto mismatch = [this, image_index](std::string_view field) {
    fail_task(UploadTaskError::MetadataMismatch, image_index,
              std::string("metadata conflict: ") + std::string(field));
    return false;
  };

  // 扫描尺寸只有宽高同时存在时才视为有效值；缺一半按扫描无值处理。
  if (metadata.width && metadata.height) {
    const domain::ImageDimensions scanned{*metadata.width, *metadata.height};
    if (image.dimensions) {
      if (*image.dimensions != scanned) {
        return mismatch("dimensions");
      }
    } else {
      image.dimensions = scanned;
    }
  }

  if (metadata.frame_count) {
    if (image.frame_count) {
      if (*image.frame_count != *metadata.frame_count) {
        return mismatch("frame_count");
      }
    } else {
      image.frame_count = *metadata.frame_count;
    }
  }

  if (metadata.mime_type) {
    if (image.mime_type) {
      if (*image.mime_type != *metadata.mime_type) {
        return mismatch("mime_type");
      }
    } else {
      image.mime_type = *metadata.mime_type;
    }
  }

  if (metadata.taken_at) {
    const auto parsed = parse_local_datetime(*metadata.taken_at);
    if (parsed) {
      if (image.taken_at) {
        if (*image.taken_at != *parsed) {
          return mismatch("taken_at");
        }
      } else {
        image.taken_at = *parsed;
      }
    }
  }

  image.scan_at = now_utc();
  return true;
}

void UploadTask::run_ingest() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != UploadTaskState::Submitting) {
      return;
    }
  }
  if (stopping()) {
    fail_task(UploadTaskError::Cancelled, std::nullopt,
              "upload task manager is stopping");
    return;
  }

  // 1. 扫描全部图片。
  for (std::size_t i = 0; i < input_.image_count; ++i) {
    if (stopping()) {
      fail_task(UploadTaskError::Cancelled, std::nullopt,
                "upload task manager is stopping");
      return;
    }
    if (!scan_image(i)) {
      return;
    }
  }

  // 2. 上传全部图片（只 finish，不 commit）。
  std::vector<std::unique_ptr<storage::IStorageWriter>> writers;
  writers.reserve(input_.image_count);
  std::array<std::byte, kIoBufferSize> buffer{};
  for (std::size_t i = 0; i < input_.image_count; ++i) {
    if (stopping()) {
      fail_task(UploadTaskError::Cancelled, std::nullopt,
                "upload task manager is stopping");
      return;
    }

    auto created = shared_->deps.storage_factory->create();
    if (!created) {
      fail_task(UploadTaskError::UploadFailed, i,
                "storage writer create failed");
      return;
    }
    std::unique_ptr<storage::IStorageWriter> storage_writer =
        std::move(*created);

    auto opened = storage_writer->open_write();
    if (!opened) {
      fail_task(UploadTaskError::UploadFailed, i,
                "storage writer open_write failed");
      return;
    }
    std::unique_ptr<io::IByteWriter> writer = std::move(*opened);

    auto source = staged_[i]->open_read();
    if (!source) {
      fail_task(UploadTaskError::UploadFailed, i,
                std::string("open staged image for upload failed: ") +
                    std::string(cache::to_string(source.error())));
      return;
    }
    while (true) {
      auto chunk = (*source)->read(buffer);
      if (!chunk) {
        fail_task(UploadTaskError::UploadFailed, i,
                  std::string("read staged image failed: ") +
                      std::string(io::to_string(chunk.error())));
        return;
      }
      if (*chunk == 0) {
        break;
      }
      std::size_t offset = 0;
      while (offset < *chunk) {
        auto written = writer->write(std::span<const std::byte>(
            buffer.data() + offset, *chunk - offset));
        if (!written || *written == 0) {
          fail_task(UploadTaskError::UploadFailed, i,
                    "write storage stream failed");
          return;
        }
        offset += *written;
      }
    }
    source->reset();

    auto finished = writer->finish();
    if (!finished) {
      fail_task(UploadTaskError::UploadFailed, i,
                std::string("finish storage stream failed: ") +
                    std::string(io::to_string(finished.error())));
      return;
    }
    writer.reset();
    writers.push_back(std::move(storage_writer));
  }

  // 3. 全部上传成功后按顺序 commit 并回填 entity_id。
  for (std::size_t i = 0; i < input_.image_count; ++i) {
    if (stopping()) {
      fail_task(UploadTaskError::Cancelled, std::nullopt,
                "upload task manager is stopping");
      return;
    }
    auto entity_id = writers[i]->wait();
    if (!entity_id) {
      fail_task(UploadTaskError::UploadFailed, i, "storage commit failed");
      return;
    }
    input_.images[i].entity_id = std::move(*entity_id);
  }

  // 4. 一次性写库。
  if (stopping()) {
    fail_task(UploadTaskError::Cancelled, std::nullopt,
              "upload task manager is stopping");
    return;
  }
  UploadedArtworkInput db_input{input_.artwork, input_.images};
  auto saved = shared_->deps.artwork_writer->save_uploaded_artwork(db_input);
  if (!saved) {
    fail_task(map_repository_error(saved.error()), std::nullopt,
              "save uploaded artwork failed");
    return;
  }
  if (saved->image_ids.size() != input_.image_count) {
    fail_task(UploadTaskError::Internal, std::nullopt,
              "saved image count does not match uploaded image count");
    return;
  }

  UploadResult result;
  result.artwork_id = domain::ArtworkId{std::move(saved->artwork_id)};
  result.image_ids.reserve(saved->image_ids.size());
  for (std::string &image_id : saved->image_ids) {
    result.image_ids.push_back(domain::ImageId{std::move(image_id)});
  }
  result.scanned_tag_count = scanned_tag_count_;
  succeed(std::move(result));
}

bool UploadTask::fail_task(UploadTaskError code,
                           std::optional<std::size_t> image_index,
                           std::string message) {
  std::vector<std::shared_ptr<io::IByteReader>> readers;
  if (!manager_->transition_to_failed(*this, code, image_index,
                                      std::move(message), readers)) {
    return false;
  }
  for (const std::shared_ptr<io::IByteReader> &reader : readers) {
    if (reader) {
      reader->abort();
    }
  }
  return true;
}

void UploadTask::succeed(UploadResult result) {
  manager_->transition_to_succeeded(*this, std::move(result));
}

void UploadTask::cancel() {
  fail_task(UploadTaskError::Cancelled, std::nullopt,
            "upload task manager is stopping");
}

UploadTaskManager::UploadTaskManager(UploadTaskManagerConfig config,
                                     UploadTaskManagerDeps deps)
    : shared_(
          std::make_shared<ManagerShared>(std::move(config), std::move(deps))) {
}

UploadTaskManager::~UploadTaskManager() {
  std::vector<std::shared_ptr<UploadTask>> pending;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
    shared_->stopping.store(true, std::memory_order_release);
    for (const auto &entry : tasks_) {
      const std::shared_ptr<UploadTask> &task = entry.second;
      const UploadTaskState state = task->state();
      if (state != UploadTaskState::Succeeded &&
          state != UploadTaskState::Failed) {
        pending.push_back(task);
      }
    }
  }

  for (const std::shared_ptr<UploadTask> &task : pending) {
    task->cancel();
  }

  shared_->receive_stream_pool.stop();
  shared_->ingest_task_pool.stop();
}

Result<CreateUploadTaskResult, UploadTaskError>
UploadTaskManager::create(UploadTaskCreateInput input) {
  if (input.images.empty()) {
    return UploadTaskError::InvalidArgument;
  }
  if (input.image_count != input.images.size()) {
    return UploadTaskError::InvalidArgument;
  }
  for (const domain::NewImage &image : input.images) {
    if (image.entity_id) {
      return UploadTaskError::InvalidArgument;
    }
  }

  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_) {
    return UploadTaskError::Cancelled;
  }
  if (active_count_ >= shared_->config.max_active_tasks) {
    return UploadTaskError::QueueFull;
  }

  std::string key_value = make_task_key();
  while (tasks_.find(key_value) != tasks_.end()) {
    key_value = make_task_key();
  }
  UploadTaskKey key{key_value};
  auto task =
      std::make_shared<UploadTask>(key, std::move(input), this, shared_);
  tasks_.emplace(key_value, task);
  ++active_count_;

  CreateUploadTaskResult result;
  result.task = task;
  result.key = std::move(key);
  return result;
}

std::shared_ptr<IUploadTask>
UploadTaskManager::find(const UploadTaskKey &key) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = tasks_.find(key.value);
  if (it == tasks_.end()) {
    return nullptr;
  }
  const UploadTaskState state = it->second->state();
  if (state == UploadTaskState::Succeeded || state == UploadTaskState::Failed) {
    completed_lru_.remove(key.value);
    completed_lru_.push_back(key.value);
  }
  return it->second;
}

bool UploadTaskManager::transition_to_failed(
    UploadTask &task, UploadTaskError code,
    std::optional<std::size_t> image_index, std::string message,
    std::vector<std::shared_ptr<io::IByteReader>> &readers) {
  std::lock_guard<std::mutex> manager_lock(mutex_);
  {
    std::lock_guard<std::mutex> task_lock(task.mutex_);
    if (task.state_ == UploadTaskState::Succeeded ||
        task.state_ == UploadTaskState::Failed) {
      return false;
    }
    if (shared_->stopping.load(std::memory_order_acquire)) {
      code = UploadTaskError::Cancelled;
      image_index.reset();
      message = "upload task manager is stopping";
    }
    task.state_ = UploadTaskState::Failed;
    task.result_.reset();
    task.error_ = UploadTaskErrorInfo{code, image_index, std::move(message)};
    readers = task.readers_;
  }
  release_active_locked();
  record_completion_locked(task.key_);
  return true;
}

bool UploadTaskManager::transition_to_succeeded(UploadTask &task,
                                                UploadResult result) {
  std::lock_guard<std::mutex> manager_lock(mutex_);
  bool succeeded = false;
  {
    std::lock_guard<std::mutex> task_lock(task.mutex_);
    if (task.state_ == UploadTaskState::Succeeded ||
        task.state_ == UploadTaskState::Failed) {
      return false;
    }
    if (shared_->stopping.load(std::memory_order_acquire)) {
      task.state_ = UploadTaskState::Failed;
      task.result_.reset();
      task.error_ =
          UploadTaskErrorInfo{UploadTaskError::Cancelled, std::nullopt,
                              "upload task manager is stopping"};
    } else {
      task.state_ = UploadTaskState::Succeeded;
      task.result_ = std::move(result);
      task.error_.reset();
      succeeded = true;
    }
  }
  release_active_locked();
  record_completion_locked(task.key_);
  return succeeded;
}

void UploadTaskManager::release_active_locked() {
  if (active_count_ > 0) {
    --active_count_;
  }
}

void UploadTaskManager::record_completion_locked(const UploadTaskKey &key) {
  completed_lru_.remove(key.value);
  completed_lru_.push_back(key.value);
  while (completed_lru_.size() > shared_->config.completed_task_limit) {
    const std::string oldest = std::move(completed_lru_.front());
    completed_lru_.pop_front();
    const auto it = tasks_.find(oldest);
    if (it == tasks_.end()) {
      continue;
    }
    const UploadTaskState state = it->second->state();
    if (state == UploadTaskState::Succeeded ||
        state == UploadTaskState::Failed) {
      tasks_.erase(it);
    }
  }
}

} // namespace

Result<std::unique_ptr<IUploadTaskManager>, UploadTaskError>
make_upload_task_manager(UploadTaskManagerConfig config,
                         UploadTaskManagerDeps deps) {
  if (config.receive_stream_threads == 0 || config.ingest_task_threads == 0 ||
      config.max_active_tasks == 0 || config.completed_task_limit == 0 ||
      config.max_image_bytes == 0) {
    return UploadTaskError::InvalidArgument;
  }
  if (!deps.artwork_writer || !deps.tagger || !deps.embedder ||
      !deps.storage_factory || !deps.image_cache) {
    return UploadTaskError::Internal;
  }
  return std::unique_ptr<IUploadTaskManager>(
      std::make_unique<UploadTaskManager>(std::move(config), std::move(deps)));
}

} // namespace tagimg::upload
