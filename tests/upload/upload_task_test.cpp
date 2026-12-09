// IUploadTaskManager 单元测试。
//
// 覆盖文档第 9 节的测试计划：
//   - 工厂配置/依赖校验；
//   - 成功上传：2 张图片、标签合并、扫描元数据回填、entity_id 回填、
//     scanned_tag_count、storage 收到的完整字节与 commit 顺序、DB 只写一次；
//   - 状态机：Created/Writing/Ready/Submitting/Succeeded，重复下标、越界、
//     空 reader、Ready 后写、重复 submit、NotReady、MissingImage；
//   - create 非法输入；
//   - 暂存失败：reader 失败、staging 写失败、finish 失败、超体积；
//   - 扫描失败：非图片、元数据失败、tagger 失败、embedder 失败；
//   - 元数据冲突与本方值保留；
//   - 存储失败：create/open_write/write/finish/commit；
//   - DB 错误映射与 image_ids 数量不符；
//   - QueueFull、关闭取消并 abort reader、完成 LRU、两个任务并发。
//
// 真实组件只用 ImageCacheStore + TempDir + make_png；tagger/embedder/DB
// 用 gmock，storage 用 FakeStorageWriterFactory。所有异步用例轮询终态，
// 不依赖固定 sleep。
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "cache/cache_object.hpp"
#include "cache/image_cache_store.hpp"
#include "common/config.hpp"
#include "common/result.hpp"
#include "db/tagimg_types.hpp"
#include "db/uploaded_artwork_writer.hpp"
#include "domain/artwork.hpp"
#include "domain/image.hpp"
#include "domain/types.hpp"
#include "io/byte_io.hpp"
#include "support/fake_storage_writer.hpp"
#include "support/memory_reader.hpp"
#include "support/mocks.hpp"
#include "support/temp_dir.hpp"
#include "support/test_image.hpp"
#include "upload/upload_task.hpp"
#include "upload/upload_task_manager.hpp"

namespace {

using ::testing::_;
using ::testing::NiceMock;
using ::testing::Return;

namespace io = tagimg::io;

using tagimg::EmbedderResult;
using tagimg::ImageCacheConfig;
using tagimg::ImageCacheStore;
using tagimg::Result;
using tagimg::SavedArtwork;
using tagimg::TaggerError;
using tagimg::TaggerResult;
using tagimg::TaggingResult;
using tagimg::TagimgRepositoryError;
using tagimg::TagScore;
using tagimg::UploadedArtworkInput;
using tagimg::domain::EntityId;
using tagimg::domain::ImageDimensions;
using tagimg::domain::LocalDateTime;
using tagimg::domain::TagRef;
using tagimg::test::FakeStorageScript;
using tagimg::test::FakeStorageWriterFactory;
using tagimg::test::MemoryReader;
using tagimg::test::MockClipEmbedder;
using tagimg::test::MockTagger;
using tagimg::test::MockUploadedArtworkWriter;
using tagimg::test::TempDir;
using tagimg::test::UploadedSavedResult;
using tagimg::upload::CreateUploadTaskResult;
using tagimg::upload::IUploadTask;
using tagimg::upload::IUploadTaskManager;
using tagimg::upload::UploadTaskCreateInput;
using tagimg::upload::UploadTaskError;
using tagimg::upload::UploadTaskErrorInfo;
using tagimg::upload::UploadTaskManagerConfig;
using tagimg::upload::UploadTaskManagerDeps;
using tagimg::upload::UploadTaskState;

constexpr std::chrono::milliseconds kWaitTimeout{2000};

constexpr std::string_view kArtworkId = "aaaaaaaa-0000-4000-8000-000000000001";
constexpr std::string_view kSavedImageIds[] = {
    "bbbbbbbb-0000-4000-8000-000000000001",
    "bbbbbbbb-0000-4000-8000-000000000002",
};
constexpr std::string_view kGeneratedEntityIds[] = {
    "00000000-0000-4000-8000-000000000001",
    "00000000-0000-4000-8000-000000000002",
};

std::string_view state_name(UploadTaskState state) {
  switch (state) {
  case UploadTaskState::Created:
    return "Created";
  case UploadTaskState::Writing:
    return "Writing";
  case UploadTaskState::Ready:
    return "Ready";
  case UploadTaskState::Submitting:
    return "Submitting";
  case UploadTaskState::Succeeded:
    return "Succeeded";
  case UploadTaskState::Failed:
    return "Failed";
  }
  return "Unknown";
}

std::string_view error_name(UploadTaskError error) {
  switch (error) {
  case UploadTaskError::InvalidArgument:
    return "InvalidArgument";
  case UploadTaskError::InvalidState:
    return "InvalidState";
  case UploadTaskError::IndexOutOfRange:
    return "IndexOutOfRange";
  case UploadTaskError::DuplicateImageIndex:
    return "DuplicateImageIndex";
  case UploadTaskError::NotReady:
    return "NotReady";
  case UploadTaskError::MissingImage:
    return "MissingImage";
  case UploadTaskError::QueueFull:
    return "QueueFull";
  case UploadTaskError::ReaderFailed:
    return "ReaderFailed";
  case UploadTaskError::StagingFailed:
    return "StagingFailed";
  case UploadTaskError::MetadataMismatch:
    return "MetadataMismatch";
  case UploadTaskError::ScanFailed:
    return "ScanFailed";
  case UploadTaskError::UploadFailed:
    return "UploadFailed";
  case UploadTaskError::StorageCleanupFailed:
    return "StorageCleanupFailed";
  case UploadTaskError::RepositoryFailed:
    return "RepositoryFailed";
  case UploadTaskError::Cancelled:
    return "Cancelled";
  case UploadTaskError::Internal:
    return "Internal";
  }
  return "Unknown";
}

std::string bytes_to_string(const std::vector<std::byte> &bytes) {
  if (bytes.empty()) {
    return {};
  }
  return std::string(reinterpret_cast<const char *>(bytes.data()),
                     bytes.size());
}

std::shared_ptr<MemoryReader> reader_for(const std::vector<std::byte> &bytes) {
  return std::make_shared<MemoryReader>(bytes_to_string(bytes));
}

std::vector<float> unit_embedding(float first = 1.0F) {
  std::vector<float> values(768, 0.0F);
  values[0] = first;
  return values;
}

TaggingResult default_tagging() {
  return TaggingResult{
      {TagScore{"sunset", 0.9F}},
      {TagScore{"girl", 0.8F}},
      {TagScore{"safe", 0.7F}},
  };
}

SavedArtwork saved_artwork(std::size_t image_count) {
  SavedArtwork saved;
  saved.artwork_id = std::string(kArtworkId);
  constexpr std::size_t available = std::size(kSavedImageIds);
  for (std::size_t i = 0; i < image_count; ++i) {
    if (i < available) {
      saved.image_ids.emplace_back(kSavedImageIds[i]);
    } else {
      saved.image_ids.push_back(
          "cccccccc-0000-4000-8000-" +
          std::string(12 - std::to_string(i).size(), '0') + std::to_string(i));
    }
  }
  return saved;
}

UploadTaskCreateInput
make_input(std::size_t image_count,
           std::optional<std::string> title = std::nullopt) {
  UploadTaskCreateInput input;
  input.artwork.title = std::move(title);
  input.image_count = image_count;
  input.images.resize(image_count);
  return input;
}

template <typename Predicate>
bool wait_until(Predicate predicate,
                std::chrono::milliseconds timeout = kWaitTimeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return predicate();
}

bool wait_for_ready(IUploadTask &task) {
  return wait_until([&task] { return task.state() == UploadTaskState::Ready; });
}

bool wait_for_terminal(IUploadTask &task) {
  return wait_until([&task] {
    const auto state = task.state();
    return state == UploadTaskState::Succeeded ||
           state == UploadTaskState::Failed;
  });
}

void supply_bytes(IUploadTask &task, std::size_t index,
                  const std::vector<std::byte> &bytes) {
  auto written = task.write_from(index, reader_for(bytes));
  if (!written) {
    ADD_FAILURE() << "write_from(" << index
                  << ") failed: " << error_name(written.error());
  }
}

void supply_text(IUploadTask &task, std::size_t index, std::string text) {
  auto written =
      task.write_from(index, std::make_shared<MemoryReader>(std::move(text)));
  if (!written) {
    ADD_FAILURE() << "write_from(" << index
                  << ") failed: " << error_name(written.error());
  }
}

void expect_task_failure(IUploadTask &task, UploadTaskError code,
                         std::optional<std::size_t> image_index) {
  if (!wait_for_terminal(task)) {
    ADD_FAILURE() << "task did not reach a terminal state, state="
                  << state_name(task.state());
    return;
  }
  EXPECT_EQ(task.state(), UploadTaskState::Failed);
  const auto info = task.error();
  if (!info) {
    ADD_FAILURE() << "failed task has no error info";
    return;
  }
  EXPECT_EQ(info->code, code) << "actual: " << error_name(info->code);
  EXPECT_EQ(info->image_index, image_index);
  EXPECT_FALSE(task.result().has_value());
}

void expect_task_failure_code(IUploadTask &task, UploadTaskError code) {
  if (!wait_for_terminal(task)) {
    ADD_FAILURE() << "task did not reach a terminal state, state="
                  << state_name(task.state());
    return;
  }
  EXPECT_EQ(task.state(), UploadTaskState::Failed);
  const auto info = task.error();
  if (!info) {
    ADD_FAILURE() << "failed task has no error info";
    return;
  }
  EXPECT_EQ(info->code, code) << "actual: " << error_name(info->code);
  EXPECT_FALSE(task.result().has_value());
}

void wait_for_success(IUploadTask &task) {
  if (!wait_for_terminal(task)) {
    ADD_FAILURE() << "task did not reach a terminal state, state="
                  << state_name(task.state());
    return;
  }
  EXPECT_EQ(task.state(), UploadTaskState::Succeeded);
  const auto info = task.error();
  if (info) {
    ADD_FAILURE() << "successful task has error: " << error_name(info->code);
  }
  EXPECT_TRUE(task.result().has_value());
}

void submit_and_wait_success(IUploadTask &task) {
  if (!wait_for_ready(task)) {
    ADD_FAILURE() << "task did not become Ready, state="
                  << state_name(task.state());
    return;
  }
  auto submitted = task.submit();
  if (!submitted) {
    ADD_FAILURE() << "submit failed: " << error_name(submitted.error());
    return;
  }
  wait_for_success(task);
}

void submit_and_expect_failure(IUploadTask &task, UploadTaskError code,
                               std::optional<std::size_t> image_index) {
  if (!wait_for_ready(task)) {
    ADD_FAILURE() << "task did not become Ready, state="
                  << state_name(task.state());
    return;
  }
  auto submitted = task.submit();
  if (!submitted) {
    ADD_FAILURE() << "submit failed: " << error_name(submitted.error());
    return;
  }
  expect_task_failure(task, code, image_index);
}

void submit_and_expect_failure_code(IUploadTask &task, UploadTaskError code) {
  if (!wait_for_ready(task)) {
    ADD_FAILURE() << "task did not become Ready, state="
                  << state_name(task.state());
    return;
  }
  auto submitted = task.submit();
  if (!submitted) {
    ADD_FAILURE() << "submit failed: " << error_name(submitted.error());
    return;
  }
  expect_task_failure_code(task, code);
}

// 可在 read() 里阻塞、并观察 abort() 的读流。
//
// hold_after_abort 为 true 时，abort() 之后仍停住直到 release()，用于
// 让 manager 的析构停在 join 阶段，从而验证关闭期间的 create() 语义。
class BlockingReader final : public io::IByteReader {
public:
  BlockingReader(std::string data, bool hold_after_abort)
      : data_(std::move(data)), hold_after_abort_(hold_after_abort) {
  }

  [[nodiscard]] Result<std::size_t, io::ByteIoError>
  read(std::span<std::byte> buffer) override {
    {
      std::unique_lock<std::mutex> lock(mutex_);
      started_ = true;
      condition_.notify_all();
      condition_.wait(lock, [this] { return released_ || aborted_; });
      if (aborted_) {
        if (hold_after_abort_) {
          condition_.wait(lock, [this] { return released_; });
        }
        return io::ByteIoError::Aborted;
      }
    }
    if (buffer.empty()) {
      return 0;
    }
    const std::size_t remaining = data_.size() - offset_;
    const std::size_t take = std::min(buffer.size(), remaining);
    if (take == 0) {
      return 0;
    }
    std::memcpy(buffer.data(), data_.data() + offset_, take);
    offset_ += take;
    return take;
  }

  void abort() noexcept override {
    std::lock_guard<std::mutex> lock(mutex_);
    aborted_ = true;
    condition_.notify_all();
  }

  void release() {
    std::lock_guard<std::mutex> lock(mutex_);
    released_ = true;
    condition_.notify_all();
  }

  [[nodiscard]] bool wait_until_started() {
    std::unique_lock<std::mutex> lock(mutex_);
    return condition_.wait_for(lock, kWaitTimeout,
                               [this] { return started_ || aborted_; });
  }

  [[nodiscard]] bool wait_until_aborted() {
    std::unique_lock<std::mutex> lock(mutex_);
    return condition_.wait_for(lock, kWaitTimeout, [this] { return aborted_; });
  }

  [[nodiscard]] bool aborted() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return aborted_;
  }

private:
  mutable std::mutex mutex_;
  std::condition_variable condition_;
  std::string data_;
  std::size_t offset_ = 0;
  bool started_ = false;
  bool released_ = false;
  bool aborted_ = false;
  bool hold_after_abort_ = false;
};

class Gate {
public:
  void wait() {
    std::unique_lock<std::mutex> lock(mutex_);
    condition_.wait(lock, [this] { return released_; });
  }

  void release() {
    std::lock_guard<std::mutex> lock(mutex_);
    released_ = true;
    condition_.notify_all();
  }

private:
  std::mutex mutex_;
  std::condition_variable condition_;
  bool released_ = false;
};

class UploadTaskManager : public ::testing::Test {
protected:
  void SetUp() override {
    png_a_ = tagimg::test::make_png(8, 8);
    png_b_ = tagimg::test::make_png(4, 6);
    ASSERT_FALSE(png_a_.empty());
    ASSERT_FALSE(png_b_.empty());

    tagger_ = std::make_shared<NiceMock<MockTagger>>();
    embedder_ = std::make_shared<NiceMock<MockClipEmbedder>>();
    artwork_writer_ = std::make_shared<NiceMock<MockUploadedArtworkWriter>>();
    storage_ = std::make_shared<FakeStorageWriterFactory>();

    ImageCacheConfig cache_config;
    cache_config.enabled = true;
    cache_config.directory = temp_.path();
    cache_config.max_bytes = 64u * 1024u * 1024u;
    cache_config.reconcile_on_open = true;
    auto opened = ImageCacheStore::open(cache_config, temp_.path());
    ASSERT_TRUE(opened) << tagimg::cache::to_string(opened.error());
    cache_ = std::make_shared<ImageCacheStore>(std::move(*opened));

    ON_CALL(*tagger_, tag_stream(_, _))
        .WillByDefault(Return(TaggerResult::ok(default_tagging())));
    ON_CALL(*embedder_, embed_stream(_, _))
        .WillByDefault(
            Return(EmbedderResult::ok(tagimg::Embedding{unit_embedding()})));
    ON_CALL(*artwork_writer_, save_uploaded_artwork(_))
        .WillByDefault([](const UploadedArtworkInput &input) {
          return UploadedSavedResult::ok(saved_artwork(input.images.size()));
        });

    deps_.artwork_writer = artwork_writer_;
    deps_.tagger = tagger_;
    deps_.embedder = embedder_;
    deps_.storage_factory = storage_;
    deps_.image_cache = cache_;
  }

  std::unique_ptr<IUploadTaskManager>
  make_manager(UploadTaskManagerConfig config = {}) {
    auto made = tagimg::upload::make_upload_task_manager(config, deps_);
    if (!made) {
      ADD_FAILURE() << "make_upload_task_manager failed: "
                    << error_name(made.error());
      return nullptr;
    }
    return std::move(*made);
  }

  std::shared_ptr<IUploadTask>
  create_task(IUploadTaskManager &manager, std::size_t image_count,
              std::optional<std::string> title = std::nullopt) {
    auto created = manager.create(make_input(image_count, std::move(title)));
    if (!created) {
      ADD_FAILURE() << "create failed: " << error_name(created.error());
      return nullptr;
    }
    return created->task;
  }

  void expect_no_db_call() {
    EXPECT_CALL(*artwork_writer_, save_uploaded_artwork(_)).Times(0);
  }

  // 把缓存 tmp 目录换成不可写目录（/proc）；FileWriter 的写/finish
  // 会失败，用于覆盖 staging 的 write/finish 失败映射。
  void point_staging_tmp_to_unwritable_directory() {
    std::error_code error;
    std::filesystem::remove_all(temp_.path() / "tmp", error);
    ASSERT_FALSE(error) << error.message();
    std::filesystem::create_symlink("/proc", temp_.path() / "tmp", error);
    ASSERT_FALSE(error) << error.message();
  }

  std::string png_a_text() const {
    return bytes_to_string(png_a_);
  }

  std::string png_b_text() const {
    return bytes_to_string(png_b_);
  }

  TempDir temp_{"upload"};
  std::vector<std::byte> png_a_;
  std::vector<std::byte> png_b_;
  std::shared_ptr<NiceMock<MockTagger>> tagger_;
  std::shared_ptr<NiceMock<MockClipEmbedder>> embedder_;
  std::shared_ptr<NiceMock<MockUploadedArtworkWriter>> artwork_writer_;
  std::shared_ptr<FakeStorageWriterFactory> storage_;
  std::shared_ptr<ImageCacheStore> cache_;
  UploadTaskManagerDeps deps_;
};

TEST_F(UploadTaskManager, FactoryRejectsInvalidConfig) {
  const auto check = [this](UploadTaskManagerConfig config) {
    auto made = tagimg::upload::make_upload_task_manager(config, deps_);
    ASSERT_FALSE(made);
    EXPECT_EQ(made.error(), UploadTaskError::InvalidArgument);
  };

  {
    SCOPED_TRACE("receive_stream_threads");
    auto config = UploadTaskManagerConfig{};
    config.receive_stream_threads = 0;
    check(config);
  }
  {
    SCOPED_TRACE("ingest_task_threads");
    auto config = UploadTaskManagerConfig{};
    config.ingest_task_threads = 0;
    check(config);
  }
  {
    SCOPED_TRACE("max_active_tasks");
    auto config = UploadTaskManagerConfig{};
    config.max_active_tasks = 0;
    check(config);
  }
  {
    SCOPED_TRACE("completed_task_limit");
    auto config = UploadTaskManagerConfig{};
    config.completed_task_limit = 0;
    check(config);
  }
  {
    SCOPED_TRACE("max_image_bytes");
    auto config = UploadTaskManagerConfig{};
    config.max_image_bytes = 0;
    check(config);
  }
}

TEST_F(UploadTaskManager, FactoryRejectsNullDependencies) {
  const auto check = [](UploadTaskManagerDeps deps) {
    auto made = tagimg::upload::make_upload_task_manager(
        UploadTaskManagerConfig{}, deps);
    ASSERT_FALSE(made);
    EXPECT_EQ(made.error(), UploadTaskError::Internal);
  };

  {
    SCOPED_TRACE("artwork_writer");
    auto deps = deps_;
    deps.artwork_writer.reset();
    check(deps);
  }
  {
    SCOPED_TRACE("tagger");
    auto deps = deps_;
    deps.tagger.reset();
    check(deps);
  }
  {
    SCOPED_TRACE("embedder");
    auto deps = deps_;
    deps.embedder.reset();
    check(deps);
  }
  {
    SCOPED_TRACE("storage_factory");
    auto deps = deps_;
    deps.storage_factory.reset();
    check(deps);
  }
  {
    SCOPED_TRACE("image_cache");
    auto deps = deps_;
    deps.image_cache.reset();
    check(deps);
  }
}

TEST_F(UploadTaskManager, UploadsTwoImagesAndWritesDatabaseOnce) {
  std::mutex capture_mutex;
  std::optional<UploadedArtworkInput> captured;
  std::atomic<std::size_t> db_calls{0};
  EXPECT_CALL(*artwork_writer_, save_uploaded_artwork(_))
      .Times(1)
      .WillOnce([&](const UploadedArtworkInput &input) {
        std::lock_guard<std::mutex> lock(capture_mutex);
        captured = input;
        db_calls.fetch_add(1);
        return UploadedSavedResult::ok(saved_artwork(input.images.size()));
      });

  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);

  auto input = make_input(2);
  input.images[0].tags.push_back(TagRef{std::nullopt, "sunset", "general"});
  // 流式 read_image_metadata 不保证给出 mime_type；显式预填以验证调用方值保留。
  input.images[0].mime_type = "image/png";
  auto created = manager->create(std::move(input));
  ASSERT_TRUE(created);
  const auto task = created->task;
  ASSERT_NE(task, nullptr);
  EXPECT_EQ(task->state(), UploadTaskState::Created);
  EXPECT_EQ(task->image_count(), 2U);
  EXPECT_EQ(task->key(), created->key);
  EXPECT_TRUE(manager->find(created->key) == task);

  supply_bytes(*task, 0, png_a_);
  supply_bytes(*task, 1, png_b_);
  submit_and_wait_success(*task);

  ASSERT_EQ(task->state(), UploadTaskState::Succeeded);
  EXPECT_FALSE(task->error().has_value());
  const auto result = task->result();
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->artwork_id.value, std::string(kArtworkId));
  ASSERT_EQ(result->image_ids.size(), 2U);
  EXPECT_EQ(result->image_ids[0].value, std::string(kSavedImageIds[0]));
  EXPECT_EQ(result->image_ids[1].value, std::string(kSavedImageIds[1]));
  EXPECT_EQ(result->scanned_tag_count, 6U);

  std::optional<UploadedArtworkInput> captured_copy;
  {
    std::lock_guard<std::mutex> lock(capture_mutex);
    captured_copy = captured;
  }
  ASSERT_TRUE(captured_copy.has_value());
  const auto &db_input = *captured_copy;
  EXPECT_FALSE(db_input.artwork.title.has_value());
  ASSERT_EQ(db_input.images.size(), 2U);

  ASSERT_TRUE(db_input.images[0].entity_id.has_value());
  ASSERT_TRUE(db_input.images[1].entity_id.has_value());
  EXPECT_EQ(db_input.images[0].entity_id->value,
            std::string(kGeneratedEntityIds[0]));
  EXPECT_EQ(db_input.images[1].entity_id->value,
            std::string(kGeneratedEntityIds[1]));

  ASSERT_TRUE(db_input.images[0].scan_at.has_value());
  ASSERT_TRUE(db_input.images[1].scan_at.has_value());
  ASSERT_TRUE(db_input.images[0].dimensions.has_value());
  EXPECT_EQ(db_input.images[0].dimensions->width, 8);
  EXPECT_EQ(db_input.images[0].dimensions->height, 8);
  ASSERT_TRUE(db_input.images[1].dimensions.has_value());
  EXPECT_EQ(db_input.images[1].dimensions->width, 4);
  EXPECT_EQ(db_input.images[1].dimensions->height, 6);
  ASSERT_TRUE(db_input.images[0].frame_count.has_value());
  EXPECT_EQ(*db_input.images[0].frame_count, 1);
  ASSERT_TRUE(db_input.images[0].mime_type.has_value());
  EXPECT_EQ(*db_input.images[0].mime_type, "image/png");
  ASSERT_TRUE(db_input.images[0].embedding.has_value());
  ASSERT_EQ(db_input.images[0].embedding->size(), 768U);
  EXPECT_FLOAT_EQ((*db_input.images[0].embedding)[0], 1.0F);

  // 调用方标签保留在首位；AI 标签按 (category, name) 顺序追加。
  ASSERT_EQ(db_input.images[0].tags.size(), 4U);
  EXPECT_FALSE(db_input.images[0].tags[0].id.has_value());
  EXPECT_EQ(db_input.images[0].tags[0].name, "sunset");
  EXPECT_EQ(db_input.images[0].tags[0].category, "general");
  EXPECT_EQ(db_input.images[0].tags[1].name, "girl");
  EXPECT_EQ(db_input.images[0].tags[1].category, "character");
  EXPECT_EQ(db_input.images[0].tags[2].name, "sunset");
  EXPECT_EQ(db_input.images[0].tags[2].category, "general");
  EXPECT_EQ(db_input.images[0].tags[3].name, "safe");
  EXPECT_EQ(db_input.images[0].tags[3].category, "rating");
  ASSERT_EQ(db_input.images[1].tags.size(), 3U);
  EXPECT_EQ(db_input.images[1].tags[0].name, "girl");
  EXPECT_EQ(db_input.images[1].tags[1].name, "sunset");
  EXPECT_EQ(db_input.images[1].tags[2].name, "safe");

  const auto uploads = storage_->uploads();
  ASSERT_EQ(uploads.size(), 2U);
  EXPECT_EQ(uploads[0].data, png_a_text());
  EXPECT_EQ(uploads[1].data, png_b_text());
  EXPECT_TRUE(uploads[0].finished);
  EXPECT_TRUE(uploads[1].finished);
  EXPECT_TRUE(uploads[0].committed);
  EXPECT_TRUE(uploads[1].committed);
  ASSERT_TRUE(uploads[0].entity_id.has_value());
  ASSERT_TRUE(uploads[1].entity_id.has_value());
  EXPECT_EQ(uploads[0].entity_id->value, std::string(kGeneratedEntityIds[0]));
  EXPECT_EQ(uploads[1].entity_id->value, std::string(kGeneratedEntityIds[1]));

  const auto commit_order = storage_->commit_order();
  ASSERT_EQ(commit_order.size(), 2U);
  EXPECT_EQ(commit_order[0].value, std::string(kGeneratedEntityIds[0]));
  EXPECT_EQ(commit_order[1].value, std::string(kGeneratedEntityIds[1]));
  EXPECT_EQ(storage_->create_calls(), 2U);
  EXPECT_EQ(storage_->wait_calls(), 2U);
  EXPECT_EQ(db_calls.load(), 1U);
}

TEST_F(UploadTaskManager, StateMachineLifecycle) {
  Gate gate;
  EXPECT_CALL(*tagger_, tag_stream(_, _))
      .WillOnce([&gate](io::IByteReader &, std::size_t) {
        gate.wait();
        return TaggerResult::ok(default_tagging());
      });

  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);
  const auto task = create_task(*manager, 1);
  ASSERT_NE(task, nullptr);
  EXPECT_EQ(task->state(), UploadTaskState::Created);

  supply_bytes(*task, 0, png_a_);
  EXPECT_EQ(task->state(), UploadTaskState::Writing);
  ASSERT_TRUE(wait_for_ready(*task));
  EXPECT_EQ(task->state(), UploadTaskState::Ready);

  auto late_write = task->write_from(0, reader_for(png_a_));
  ASSERT_FALSE(late_write);
  EXPECT_EQ(late_write.error(), UploadTaskError::InvalidState);

  auto submitted = task->submit();
  const bool reached_submitting =
      submitted && wait_until([&task] {
        return task->state() == UploadTaskState::Submitting;
      });

  // tagger 仍被 gate 阻塞，状态必须停在 Submitting。
  auto rewrite = task->write_from(0, reader_for(png_a_));
  auto resubmit = task->submit();
  gate.release();

  ASSERT_TRUE(submitted);
  EXPECT_TRUE(reached_submitting);
  ASSERT_FALSE(rewrite);
  EXPECT_EQ(rewrite.error(), UploadTaskError::InvalidState);
  ASSERT_FALSE(resubmit);
  EXPECT_EQ(resubmit.error(), UploadTaskError::InvalidState);

  wait_for_success(*task);
  ASSERT_EQ(task->state(), UploadTaskState::Succeeded);

  auto after_success_submit = task->submit();
  ASSERT_FALSE(after_success_submit);
  EXPECT_EQ(after_success_submit.error(), UploadTaskError::InvalidState);
  auto after_success_write = task->write_from(0, reader_for(png_a_));
  ASSERT_FALSE(after_success_write);
  EXPECT_EQ(after_success_write.error(), UploadTaskError::InvalidState);
}

TEST_F(UploadTaskManager, WriteFromRejectsInvalidIndexesAndReaders) {
  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);
  const auto task = create_task(*manager, 2);
  ASSERT_NE(task, nullptr);

  auto out_of_range = task->write_from(2, reader_for(png_a_));
  ASSERT_FALSE(out_of_range);
  EXPECT_EQ(out_of_range.error(), UploadTaskError::IndexOutOfRange);

  auto null_reader = task->write_from(0, nullptr);
  ASSERT_FALSE(null_reader);
  EXPECT_EQ(null_reader.error(), UploadTaskError::InvalidArgument);

  supply_bytes(*task, 0, png_a_);
  EXPECT_EQ(task->state(), UploadTaskState::Writing);

  auto duplicate = task->write_from(0, reader_for(png_a_));
  ASSERT_FALSE(duplicate);
  EXPECT_EQ(duplicate.error(), UploadTaskError::DuplicateImageIndex);

  auto null_second = task->write_from(1, nullptr);
  ASSERT_FALSE(null_second);
  EXPECT_EQ(null_second.error(), UploadTaskError::InvalidArgument);

  supply_bytes(*task, 1, png_b_);
  submit_and_wait_success(*task);
}

TEST_F(UploadTaskManager, SubmitReportsNotReadyWhileStaging) {
  auto blocking = std::make_shared<BlockingReader>(png_b_text(), false);
  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);
  const auto task = create_task(*manager, 2);
  ASSERT_NE(task, nullptr);

  supply_bytes(*task, 0, png_a_);
  auto written = task->write_from(1, blocking);
  ASSERT_TRUE(written);
  ASSERT_TRUE(blocking->wait_until_started());

  auto submitted = task->submit();
  ASSERT_FALSE(submitted);
  EXPECT_EQ(submitted.error(), UploadTaskError::NotReady);
  EXPECT_EQ(task->state(), UploadTaskState::Writing);

  blocking->release();
  submit_and_wait_success(*task);
}

TEST_F(UploadTaskManager, SubmitReportsMissingImage) {
  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);
  const auto task = create_task(*manager, 2);
  ASSERT_NE(task, nullptr);

  supply_bytes(*task, 0, png_a_);

  bool missing_seen = false;
  bool submit_succeeded = false;
  UploadTaskError last_error = UploadTaskError::InvalidState;
  const bool settled = wait_until([&] {
    auto submitted = task->submit();
    if (submitted) {
      submit_succeeded = true;
      return true;
    }
    last_error = submitted.error();
    if (last_error == UploadTaskError::MissingImage) {
      missing_seen = true;
      return true;
    }
    return false;
  });
  ASSERT_TRUE(settled) << "last error: " << error_name(last_error);
  EXPECT_TRUE(missing_seen);
  EXPECT_FALSE(submit_succeeded);
  EXPECT_EQ(task->state(), UploadTaskState::Writing);
  EXPECT_FALSE(task->result().has_value());

  supply_bytes(*task, 1, png_b_);
  submit_and_wait_success(*task);
}

TEST_F(UploadTaskManager, CreateRejectsInvalidInputs) {
  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);

  auto empty = manager->create(make_input(0));
  ASSERT_FALSE(empty);
  EXPECT_EQ(empty.error(), UploadTaskError::InvalidArgument);

  auto mismatched = make_input(2);
  mismatched.images.resize(1);
  auto mismatch = manager->create(std::move(mismatched));
  ASSERT_FALSE(mismatch);
  EXPECT_EQ(mismatch.error(), UploadTaskError::InvalidArgument);

  auto prefilled = make_input(1);
  prefilled.images[0].entity_id = EntityId{std::string(kGeneratedEntityIds[0])};
  auto entity_id = manager->create(std::move(prefilled));
  ASSERT_FALSE(entity_id);
  EXPECT_EQ(entity_id.error(), UploadTaskError::InvalidArgument);
}

TEST_F(UploadTaskManager, StagingReaderFailureMapsToReaderFailed) {
  expect_no_db_call();
  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);
  const auto task = create_task(*manager, 1);
  ASSERT_NE(task, nullptr);

  auto reader = std::make_shared<MemoryReader>(png_a_text(), 0);
  auto written = task->write_from(0, reader);
  ASSERT_TRUE(written);

  expect_task_failure(*task, UploadTaskError::ReaderFailed, 0U);
  EXPECT_TRUE(storage_->uploads().empty());
  EXPECT_TRUE(storage_->commit_order().empty());
}

TEST_F(UploadTaskManager, StagingCreateFailureMapsToStagingFailed) {
  expect_no_db_call();
  std::error_code error;
  std::filesystem::remove_all(temp_.path() / "tmp", error);
  ASSERT_FALSE(error) << error.message();
  {
    std::ofstream blocker(temp_.path() / "tmp");
    ASSERT_TRUE(blocker.good());
  }

  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);
  const auto task = create_task(*manager, 1);
  ASSERT_NE(task, nullptr);

  supply_bytes(*task, 0, png_a_);
  expect_task_failure(*task, UploadTaskError::StagingFailed, 0U);
  EXPECT_TRUE(storage_->uploads().empty());
}

TEST_F(UploadTaskManager, StagingWriteFailureMapsToStagingFailed) {
  expect_no_db_call();
  point_staging_tmp_to_unwritable_directory();
  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);
  const auto task = create_task(*manager, 1);
  ASSERT_NE(task, nullptr);

  supply_bytes(*task, 0, png_a_);
  expect_task_failure(*task, UploadTaskError::StagingFailed, 0U);
}

TEST_F(UploadTaskManager, StagingFinishFailureMapsToStagingFailed) {
  expect_no_db_call();
  point_staging_tmp_to_unwritable_directory();
  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);
  const auto task = create_task(*manager, 1);
  ASSERT_NE(task, nullptr);

  // 空内容不会进入 write()，错误只能在 finish() 创建空文件时出现。
  supply_text(*task, 0, "");
  expect_task_failure(*task, UploadTaskError::StagingFailed, 0U);
}

TEST_F(UploadTaskManager, StagingRejectsImageOverByteLimit) {
  expect_no_db_call();
  UploadTaskManagerConfig config;
  config.max_image_bytes = 32;
  auto manager = make_manager(config);
  ASSERT_NE(manager, nullptr);
  const auto task = create_task(*manager, 1);
  ASSERT_NE(task, nullptr);

  supply_bytes(*task, 0, png_a_);
  expect_task_failure(*task, UploadTaskError::StagingFailed, 0U);
}

TEST_F(UploadTaskManager, ScanRejectsNonImage) {
  expect_no_db_call();
  EXPECT_CALL(*tagger_, tag_stream(_, _)).Times(0);
  EXPECT_CALL(*embedder_, embed_stream(_, _)).Times(0);

  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);
  const auto task = create_task(*manager, 1);
  ASSERT_NE(task, nullptr);

  supply_text(*task, 0, "this is not an image");
  submit_and_expect_failure(*task, UploadTaskError::ScanFailed, 0U);
  EXPECT_TRUE(storage_->uploads().empty());
}

TEST_F(UploadTaskManager, ScanFailsWhenMetadataUnreadable) {
  expect_no_db_call();
  EXPECT_CALL(*tagger_, tag_stream(_, _)).Times(0);
  EXPECT_CALL(*embedder_, embed_stream(_, _)).Times(0);

  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);
  const auto task = create_task(*manager, 1);
  ASSERT_NE(task, nullptr);

  // 只保留 PNG 签名：前缀探测能认出格式，真正读取头信息时失败。
  ASSERT_GE(png_a_.size(), 8U);
  std::vector<std::byte> signature(png_a_.begin(), png_a_.begin() + 8);
  supply_bytes(*task, 0, signature);
  submit_and_expect_failure(*task, UploadTaskError::ScanFailed, 0U);
  EXPECT_TRUE(storage_->uploads().empty());
}

TEST_F(UploadTaskManager, ScanFailsWhenTaggerFails) {
  expect_no_db_call();
  EXPECT_CALL(*tagger_, tag_stream(_, _))
      .WillOnce(Return(TaggerResult::err(TaggerError::Timeout)));
  EXPECT_CALL(*embedder_, embed_stream(_, _)).Times(0);

  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);
  const auto task = create_task(*manager, 1);
  ASSERT_NE(task, nullptr);

  supply_bytes(*task, 0, png_a_);
  submit_and_expect_failure(*task, UploadTaskError::ScanFailed, 0U);
  EXPECT_TRUE(storage_->uploads().empty());
}

TEST_F(UploadTaskManager, ScanFailsWhenEmbedderFails) {
  expect_no_db_call();
  EXPECT_CALL(*embedder_, embed_stream(_, _))
      .WillOnce(Return(EmbedderResult::err(tagimg::EmbedderError::Timeout)));

  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);
  const auto task = create_task(*manager, 1);
  ASSERT_NE(task, nullptr);

  supply_bytes(*task, 0, png_a_);
  submit_and_expect_failure(*task, UploadTaskError::ScanFailed, 0U);
  EXPECT_TRUE(storage_->uploads().empty());
}

TEST_F(UploadTaskManager, MetadataConflictMapsToMetadataMismatch) {
  expect_no_db_call();
  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);

  auto input = make_input(1);
  input.images[0].dimensions = ImageDimensions{1, 1};
  auto created = manager->create(std::move(input));
  ASSERT_TRUE(created);

  supply_bytes(*created->task, 0, png_a_);
  submit_and_expect_failure(*created->task, UploadTaskError::MetadataMismatch,
                            0U);
  EXPECT_TRUE(storage_->uploads().empty());
}

TEST_F(UploadTaskManager, PreservesCallerMetadataWhenScanValueMissing) {
  std::mutex capture_mutex;
  std::optional<UploadedArtworkInput> captured;
  EXPECT_CALL(*artwork_writer_, save_uploaded_artwork(_))
      .Times(1)
      .WillOnce([&](const UploadedArtworkInput &input) {
        std::lock_guard<std::mutex> lock(capture_mutex);
        captured = input;
        return UploadedSavedResult::ok(saved_artwork(input.images.size()));
      });

  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);
  auto input = make_input(1, "caller title");
  input.images[0].mime_type = "image/png";
  input.images[0].taken_at = LocalDateTime{std::chrono::seconds{1700000000}};
  auto created = manager->create(std::move(input));
  ASSERT_TRUE(created);

  supply_bytes(*created->task, 0, png_a_);
  submit_and_wait_success(*created->task);

  std::optional<UploadedArtworkInput> captured_copy;
  {
    std::lock_guard<std::mutex> lock(capture_mutex);
    captured_copy = captured;
  }
  ASSERT_TRUE(captured_copy.has_value());
  const auto &db_input = *captured_copy;
  ASSERT_TRUE(db_input.artwork.title.has_value());
  EXPECT_EQ(*db_input.artwork.title, "caller title");
  ASSERT_EQ(db_input.images.size(), 1U);
  ASSERT_TRUE(db_input.images[0].taken_at.has_value());
  EXPECT_EQ(db_input.images[0].taken_at->time_since_epoch(),
            std::chrono::seconds{1700000000});
  // 扫描有值的字段仍然回填。
  ASSERT_TRUE(db_input.images[0].dimensions.has_value());
  EXPECT_EQ(db_input.images[0].dimensions->width, 8);
  EXPECT_EQ(db_input.images[0].dimensions->height, 8);
  ASSERT_TRUE(db_input.images[0].mime_type.has_value());
  EXPECT_EQ(*db_input.images[0].mime_type, "image/png");
}

TEST_F(UploadTaskManager, StorageCreateFailureMapsToUploadFailed) {
  FakeStorageScript script;
  script.fail_create = true;
  storage_->set_script(script);
  expect_no_db_call();

  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);
  const auto task = create_task(*manager, 1);
  ASSERT_NE(task, nullptr);

  supply_bytes(*task, 0, png_a_);
  submit_and_expect_failure(*task, UploadTaskError::UploadFailed, 0U);
  EXPECT_TRUE(storage_->uploads().empty());
  EXPECT_TRUE(storage_->commit_order().empty());
  EXPECT_EQ(storage_->create_calls(), 1U);
}

TEST_F(UploadTaskManager, StorageOpenWriteFailureMapsToUploadFailed) {
  FakeStorageScript script;
  script.fail_open_write = true;
  storage_->set_script(script);
  expect_no_db_call();

  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);
  const auto task = create_task(*manager, 1);
  ASSERT_NE(task, nullptr);

  supply_bytes(*task, 0, png_a_);
  submit_and_expect_failure(*task, UploadTaskError::UploadFailed, 0U);

  const auto uploads = storage_->uploads();
  ASSERT_EQ(uploads.size(), 1U);
  EXPECT_FALSE(uploads[0].opened);
  EXPECT_FALSE(uploads[0].finished);
  EXPECT_FALSE(uploads[0].committed);
  EXPECT_TRUE(uploads[0].data.empty());
  EXPECT_TRUE(storage_->commit_order().empty());
}

TEST_F(UploadTaskManager, StorageWriteFailureMapsToUploadFailed) {
  FakeStorageScript script;
  script.fail_write = tagimg::io::ByteIoError::Io;
  storage_->set_script(script);
  expect_no_db_call();

  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);
  const auto task = create_task(*manager, 1);
  ASSERT_NE(task, nullptr);

  supply_bytes(*task, 0, png_a_);
  submit_and_expect_failure(*task, UploadTaskError::UploadFailed, 0U);

  const auto uploads = storage_->uploads();
  ASSERT_EQ(uploads.size(), 1U);
  EXPECT_TRUE(uploads[0].opened);
  EXPECT_FALSE(uploads[0].finished);
  EXPECT_FALSE(uploads[0].committed);
  EXPECT_TRUE(storage_->commit_order().empty());
}

TEST_F(UploadTaskManager, StorageFinishFailureMapsToUploadFailed) {
  FakeStorageScript script;
  script.fail_finish = tagimg::io::ByteIoError::Io;
  storage_->set_script(script);
  expect_no_db_call();

  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);
  const auto task = create_task(*manager, 1);
  ASSERT_NE(task, nullptr);

  supply_bytes(*task, 0, png_a_);
  submit_and_expect_failure(*task, UploadTaskError::UploadFailed, 0U);

  const auto uploads = storage_->uploads();
  ASSERT_EQ(uploads.size(), 1U);
  EXPECT_TRUE(uploads[0].opened);
  EXPECT_EQ(uploads[0].data, png_a_text());
  EXPECT_FALSE(uploads[0].finished);
  EXPECT_FALSE(uploads[0].committed);
  EXPECT_TRUE(storage_->commit_order().empty());
}

TEST_F(UploadTaskManager, StorageCommitFailureStopsLaterCommits) {
  FakeStorageScript script;
  script.fail_wait_index = 1;
  storage_->set_script(script);
  expect_no_db_call();

  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);
  const auto task = create_task(*manager, 2);
  ASSERT_NE(task, nullptr);

  supply_bytes(*task, 0, png_a_);
  supply_bytes(*task, 1, png_b_);
  submit_and_expect_failure(*task, UploadTaskError::UploadFailed, 1U);

  const auto uploads = storage_->uploads();
  ASSERT_EQ(uploads.size(), 2U);
  EXPECT_TRUE(uploads[0].finished);
  EXPECT_TRUE(uploads[1].finished);
  EXPECT_TRUE(uploads[0].committed);
  EXPECT_FALSE(uploads[1].committed);

  const auto commit_order = storage_->commit_order();
  ASSERT_EQ(commit_order.size(), 1U);
  EXPECT_EQ(commit_order[0].value, std::string(kGeneratedEntityIds[0]));
  EXPECT_EQ(storage_->wait_calls(), 2U);
}

TEST_F(UploadTaskManager, DatabaseInvalidArgumentErrorsMapToInvalidArgument) {
  const std::array<TagimgRepositoryError, 4> errors = {
      TagimgRepositoryError::UnknownTag,
      TagimgRepositoryError::DuplicateImage,
      TagimgRepositoryError::UnknownArtist,
      TagimgRepositoryError::TagHierarchyMissing,
  };
  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);

  for (const auto repo_error : errors) {
    SCOPED_TRACE(tagimg::to_string(repo_error));
    EXPECT_CALL(*artwork_writer_, save_uploaded_artwork(_))
        .WillOnce(Return(UploadedSavedResult::err(repo_error)));

    const auto task = create_task(*manager, 1);
    ASSERT_NE(task, nullptr);
    supply_bytes(*task, 0, png_a_);
    submit_and_expect_failure_code(*task, UploadTaskError::InvalidArgument);
  }
}

TEST_F(UploadTaskManager, DatabaseRepositoryErrorsMapToRepositoryFailed) {
  const std::array<TagimgRepositoryError, 2> errors = {
      TagimgRepositoryError::ConnectionFailed,
      TagimgRepositoryError::QueryFailed,
  };
  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);

  for (const auto repo_error : errors) {
    SCOPED_TRACE(tagimg::to_string(repo_error));
    EXPECT_CALL(*artwork_writer_, save_uploaded_artwork(_))
        .WillOnce(Return(UploadedSavedResult::err(repo_error)));

    const auto task = create_task(*manager, 1);
    ASSERT_NE(task, nullptr);
    supply_bytes(*task, 0, png_a_);
    submit_and_expect_failure_code(*task, UploadTaskError::RepositoryFailed);
  }
}

TEST_F(UploadTaskManager, DatabaseImageIdCountMismatchMapsToInternal) {
  SavedArtwork saved;
  saved.artwork_id = std::string(kArtworkId);
  saved.image_ids = {std::string(kSavedImageIds[0]),
                     std::string(kSavedImageIds[1])};
  EXPECT_CALL(*artwork_writer_, save_uploaded_artwork(_))
      .WillOnce(Return(UploadedSavedResult::ok(std::move(saved))));

  auto manager = make_manager();
  ASSERT_NE(manager, nullptr);
  const auto task = create_task(*manager, 1);
  ASSERT_NE(task, nullptr);

  supply_bytes(*task, 0, png_a_);
  submit_and_expect_failure_code(*task, UploadTaskError::Internal);
  // DB 之前的上传与 commit 已经发生；失败的是结果数量校验。
  EXPECT_EQ(storage_->commit_order().size(), 1U);
}

TEST_F(UploadTaskManager, QueueFullUntilActiveTaskCompletes) {
  UploadTaskManagerConfig config;
  config.max_active_tasks = 1;
  auto manager = make_manager(config);
  ASSERT_NE(manager, nullptr);

  const auto first = create_task(*manager, 1);
  ASSERT_NE(first, nullptr);

  auto rejected = manager->create(make_input(1));
  ASSERT_FALSE(rejected);
  EXPECT_EQ(rejected.error(), UploadTaskError::QueueFull);

  supply_bytes(*first, 0, png_a_);
  submit_and_wait_success(*first);

  // active 名额在任务完成后释放，可能与状态切换有一毫秒级的时间差。
  std::optional<CreateUploadTaskResult> second;
  std::optional<UploadTaskError> last_error;
  const bool created = wait_until([&] {
    auto made = manager->create(make_input(1));
    if (made) {
      second.emplace(std::move(*made));
      return true;
    }
    last_error = made.error();
    return false;
  });
  ASSERT_TRUE(created) << "last error: "
                       << (last_error ? error_name(*last_error) : "none");
  EXPECT_NE(second->task, nullptr);
}

TEST_F(UploadTaskManager, ShutdownCancelsTaskAbortsReaderAndRejectsCreate) {
  UploadTaskManagerConfig config;
  config.receive_stream_threads = 1;
  config.ingest_task_threads = 1;
  auto manager = make_manager(config);
  ASSERT_NE(manager, nullptr);
  expect_no_db_call();

  auto reader = std::make_shared<BlockingReader>(png_a_text(), true);
  const auto task = create_task(*manager, 1);
  ASSERT_NE(task, nullptr);

  auto written = task->write_from(0, reader);
  ASSERT_TRUE(written);
  ASSERT_TRUE(reader->wait_until_started());

  IUploadTaskManager *raw_manager = manager.get();
  std::thread destroyer([&manager] { manager.reset(); });

  // reader 的 abort() 证明关闭已进入取消阶段；它随后继续阻塞在 read()，
  // 让析构停在 join，从而可以安全地观察关闭期间的 create()。
  const bool observed_abort = reader->wait_until_aborted();
  bool rejected_as_cancelled = false;
  if (observed_abort) {
    auto create_during_shutdown = raw_manager->create(make_input(1));
    rejected_as_cancelled =
        !create_during_shutdown &&
        create_during_shutdown.error() == UploadTaskError::Cancelled;
  }

  reader->release();
  destroyer.join();

  ASSERT_TRUE(observed_abort);
  EXPECT_TRUE(rejected_as_cancelled);
  EXPECT_EQ(manager, nullptr);
  EXPECT_TRUE(reader->aborted());
  EXPECT_EQ(task->state(), UploadTaskState::Failed);
  const auto info = task->error();
  ASSERT_TRUE(info.has_value());
  EXPECT_EQ(info->code, UploadTaskError::Cancelled);
  EXPECT_FALSE(task->result().has_value());
}

TEST_F(UploadTaskManager, CompletedTaskLimitEvictsOldestTask) {
  UploadTaskManagerConfig config;
  config.completed_task_limit = 1;
  // 单个入库线程保证第一个任务的完成通知（含 LRU 插入）先于第二个
  // 任务执行，避免依赖调度顺序。
  config.ingest_task_threads = 1;
  EXPECT_CALL(*artwork_writer_, save_uploaded_artwork(_))
      .Times(2)
      .WillRepeatedly([](const UploadedArtworkInput &input) {
        return UploadedSavedResult::ok(saved_artwork(input.images.size()));
      });

  auto manager = make_manager(config);
  ASSERT_NE(manager, nullptr);

  auto first_input = make_input(1, "first");
  auto first_created = manager->create(std::move(first_input));
  ASSERT_TRUE(first_created);
  supply_bytes(*first_created->task, 0, png_a_);
  submit_and_wait_success(*first_created->task);
  EXPECT_TRUE(manager->find(first_created->key) != nullptr);

  auto second_input = make_input(1, "second");
  auto second_created = manager->create(std::move(second_input));
  ASSERT_TRUE(second_created);
  supply_bytes(*second_created->task, 0, png_b_);
  submit_and_wait_success(*second_created->task);

  EXPECT_TRUE(manager->find(first_created->key) == nullptr);
  EXPECT_TRUE(manager->find(second_created->key) != nullptr);
  EXPECT_EQ(first_created->task->state(), UploadTaskState::Succeeded);
  EXPECT_EQ(second_created->task->state(), UploadTaskState::Succeeded);
}

TEST_F(UploadTaskManager, ConcurrentTasksCompleteWithoutCrossingData) {
  UploadTaskManagerConfig config;
  config.ingest_task_threads = 2;

  std::mutex capture_mutex;
  std::vector<UploadedArtworkInput> calls;
  EXPECT_CALL(*artwork_writer_, save_uploaded_artwork(_))
      .Times(2)
      .WillRepeatedly([&](const UploadedArtworkInput &input) {
        std::lock_guard<std::mutex> lock(capture_mutex);
        calls.push_back(input);
        return UploadedSavedResult::ok(saved_artwork(input.images.size()));
      });

  auto manager = make_manager(config);
  ASSERT_NE(manager, nullptr);

  auto first_input = make_input(2, "first");
  for (auto &image : first_input.images) {
    image.tags.push_back(TagRef{std::nullopt, "first-tag", "custom"});
  }
  auto second_input = make_input(2, "second");
  for (auto &image : second_input.images) {
    image.tags.push_back(TagRef{std::nullopt, "second-tag", "custom"});
  }

  auto first_created = manager->create(std::move(first_input));
  ASSERT_TRUE(first_created);
  auto second_created = manager->create(std::move(second_input));
  ASSERT_TRUE(second_created);

  supply_bytes(*first_created->task, 0, png_a_);
  supply_bytes(*first_created->task, 1, png_b_);
  supply_bytes(*second_created->task, 0, png_b_);
  supply_bytes(*second_created->task, 1, png_a_);

  ASSERT_TRUE(wait_for_ready(*first_created->task));
  ASSERT_TRUE(wait_for_ready(*second_created->task));
  ASSERT_TRUE(first_created->task->submit());
  ASSERT_TRUE(second_created->task->submit());
  wait_for_success(*first_created->task);
  wait_for_success(*second_created->task);

  const auto first_result = first_created->task->result();
  const auto second_result = second_created->task->result();
  ASSERT_TRUE(first_result.has_value());
  ASSERT_TRUE(second_result.has_value());
  EXPECT_EQ(first_result->scanned_tag_count, 6U);
  EXPECT_EQ(second_result->scanned_tag_count, 6U);

  std::vector<UploadedArtworkInput> calls_copy;
  {
    std::lock_guard<std::mutex> lock(capture_mutex);
    calls_copy = calls;
  }
  ASSERT_EQ(calls_copy.size(), 2U);

  const UploadedArtworkInput *first_db = nullptr;
  const UploadedArtworkInput *second_db = nullptr;
  for (const auto &call : calls_copy) {
    if (call.artwork.title && *call.artwork.title == "first") {
      first_db = &call;
    } else if (call.artwork.title && *call.artwork.title == "second") {
      second_db = &call;
    }
  }
  ASSERT_NE(first_db, nullptr);
  ASSERT_NE(second_db, nullptr);

  ASSERT_EQ(first_db->images.size(), 2U);
  EXPECT_EQ(first_db->images[0].tags[0].name, "first-tag");
  EXPECT_EQ(first_db->images[1].tags[0].name, "first-tag");
  ASSERT_TRUE(first_db->images[0].dimensions.has_value());
  EXPECT_EQ(first_db->images[0].dimensions->width, 8);
  EXPECT_EQ(first_db->images[0].dimensions->height, 8);
  ASSERT_TRUE(first_db->images[1].dimensions.has_value());
  EXPECT_EQ(first_db->images[1].dimensions->width, 4);
  EXPECT_EQ(first_db->images[1].dimensions->height, 6);

  ASSERT_EQ(second_db->images.size(), 2U);
  EXPECT_EQ(second_db->images[0].tags[0].name, "second-tag");
  EXPECT_EQ(second_db->images[1].tags[0].name, "second-tag");
  ASSERT_TRUE(second_db->images[0].dimensions.has_value());
  EXPECT_EQ(second_db->images[0].dimensions->width, 4);
  EXPECT_EQ(second_db->images[0].dimensions->height, 6);
  ASSERT_TRUE(second_db->images[1].dimensions.has_value());
  EXPECT_EQ(second_db->images[1].dimensions->width, 8);
  EXPECT_EQ(second_db->images[1].dimensions->height, 8);

  const auto uploads = storage_->uploads();
  ASSERT_EQ(uploads.size(), 4U);
  const std::string png_a = png_a_text();
  const std::string png_b = png_b_text();
  EXPECT_EQ(
      std::count_if(uploads.begin(), uploads.end(),
                    [&](const auto &record) { return record.data == png_a; }),
      2);
  EXPECT_EQ(
      std::count_if(uploads.begin(), uploads.end(),
                    [&](const auto &record) { return record.data == png_b; }),
      2);
  EXPECT_EQ(storage_->commit_order().size(), 4U);
  std::set<std::string> entity_ids;
  for (const auto &record : uploads) {
    ASSERT_TRUE(record.entity_id.has_value());
    entity_ids.insert(record.entity_id->value);
  }
  EXPECT_EQ(entity_ids.size(), 4U);
}

} // namespace
