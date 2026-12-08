// 图片缓存层测试：不依赖数据库、sidecar 或网络。
//
// 覆盖：未命中、写入/提交/读取、双轨可见性、未提交清理、写流状态机、
// 优先级淘汰、LRU 刷新、占用中跳过、超上限放弃、自愈、启动对账、
// 并发写同一 key、禁用仓库、remove 失效语义、源/变体 key 构造。
//
// 每个用例由 fixture 提供独立的临时目录与已打开的 ImageCacheStore；
// 用例内可按需更换配额，或关闭后在同一目录重新打开以验证启动对账。
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "cache/cache_object.hpp"
#include "cache/image_cache_keys.hpp"
#include "cache/image_cache_store.hpp"
#include "common/image_size.hpp"
#include "io/byte_io.hpp"
#include "support/temp_dir.hpp"

namespace {

using tagimg::ImageCacheConfig;
using tagimg::ImageCacheKey;
using tagimg::ImageCacheStore;
using tagimg::ImageSizePreset;
using tagimg::UnstoredImageCacheSpec;
using tagimg::cache::CacheCommit;
using tagimg::cache::CacheError;
using tagimg::cache::ICacheObject;

ImageCacheConfig make_config(const std::filesystem::path &root,
                             std::uint64_t max_bytes) {
  ImageCacheConfig config;
  config.enabled = true;
  config.directory = root;
  config.max_bytes = max_bytes;
  config.reconcile_on_open = true;
  return config;
}

ImageCacheKey make_key(std::string image_id, ImageSizePreset preset,
                       std::string extension = "bin",
                       std::string content_type = "") {
  ImageCacheKey key;
  key.image_id = std::move(image_id);
  key.params.preset = preset;
  key.params.quality = 65;
  key.params.speed = 6;
  key.params.animated_quality = 20;
  key.params.animated_speed = 9;
  key.params.animated_max_frames = 300;
  key.params.animated_max_total_pixels = 300000000;
  key.params.max_output_bytes = 52428800;
  key.params.extension = std::move(extension);
  key.params.content_type = std::move(content_type);
  return key;
}

// 写入并提交一条完整内容；失败时把阶段错误打到 stderr，返回 false。
//
// 不在这里用 GTest 断言：并发用例会从多个工作线程调用它，而 GTest 的
// 失败记录不是线程安全的。调用方用 ASSERT_TRUE 收口。
bool write_payload(ImageCacheStore &store, const ImageCacheKey &key,
                   const std::string &payload, CacheCommit *outcome) {
  auto created = store.create(key);
  if (!created) {
    std::cerr << "create failed: " << tagimg::cache::to_string(created.error())
              << '\n';
    return false;
  }
  auto object = std::move(*created);
  auto writer = object->open_write();
  if (!writer) {
    std::cerr << "open_write failed: "
              << tagimg::cache::to_string(writer.error()) << '\n';
    return false;
  }
  if (!payload.empty()) {
    auto written = (*writer)->write(std::span<const std::byte>(
        reinterpret_cast<const std::byte *>(payload.data()), payload.size()));
    if (!written) {
      std::cerr << "write failed: " << tagimg::io::to_string(written.error())
                << '\n';
      return false;
    }
  }
  auto finished = (*writer)->finish();
  if (!finished) {
    std::cerr << "finish failed: " << tagimg::io::to_string(finished.error())
              << '\n';
    return false;
  }
  auto committed = object->commit();
  if (!committed) {
    std::cerr << "commit failed: "
              << tagimg::cache::to_string(committed.error()) << '\n';
    return false;
  }
  if (outcome != nullptr) {
    *outcome = *committed;
  }
  return true;
}

bool exists(ImageCacheStore &store, const ImageCacheKey &key) {
  auto found = store.find(key);
  return found && *found != nullptr;
}

bool read_all(ICacheObject &object, std::string &output) {
  auto opened = object.open_read();
  if (!opened) {
    return false;
  }
  output.clear();
  std::vector<std::byte> buffer(4096);
  for (;;) {
    auto read = (*opened)->read(buffer);
    if (!read) {
      return false;
    }
    if (*read == 0) {
      return true;
    }
    output.append(reinterpret_cast<const char *>(buffer.data()), *read);
  }
}

std::size_t count_files(const std::filesystem::path &root,
                        std::string_view extension) {
  std::size_t count = 0;
  std::error_code error;
  for (auto it = std::filesystem::recursive_directory_iterator(root, error);
       !error && it != std::filesystem::recursive_directory_iterator();
       it.increment(error)) {
    if (it->is_regular_file() && it->path().extension() == extension) {
      ++count;
    }
  }
  return count;
}

// 缓存目录里的正式内容文件（排除索引库与 .part 暂存）。
std::vector<std::filesystem::path>
cached_files(const std::filesystem::path &root) {
  std::vector<std::filesystem::path> files;
  std::error_code error;
  for (auto it = std::filesystem::recursive_directory_iterator(root, error);
       !error && it != std::filesystem::recursive_directory_iterator();
       it.increment(error)) {
    if (!it->is_regular_file()) {
      continue;
    }
    const auto name = it->path().filename().string();
    if (it->path().extension() == ".part" ||
        name.rfind("index.sqlite3", 0) == 0) {
      continue;
    }
    files.push_back(it->path());
  }
  return files;
}

// 共享环境：独立临时目录 + 已打开的仓库。
//
// SetUp 默认打开一个不限制容量的启用仓库；需要特定配额的用例调用
// open_store() 重新打开，禁用仓库的用例使用独立子目录。
class CacheStoreTest : public ::testing::Test {
protected:
  void SetUp() override {
    root = temp_dir.path();
    ASSERT_TRUE(open_store());
  }

  void TearDown() override {
    close_store();
  }

  // 在当前 root 上（重新）打开仓库；max_bytes 为 0 表示不限制容量。
  bool open_store(std::uint64_t max_bytes = 0, bool enabled = true) {
    return open_store_at(root, max_bytes, enabled);
  }

  // 在指定目录打开仓库；会先关闭旧仓库，避免两个实例同时操作同一目录。
  bool open_store_at(const std::filesystem::path &directory,
                     std::uint64_t max_bytes, bool enabled) {
    close_store();
    auto config = make_config(directory, max_bytes);
    config.enabled = enabled;
    auto opened = ImageCacheStore::open(config, directory.parent_path());
    if (!opened) {
      ADD_FAILURE() << "open failed: "
                    << std::string(tagimg::cache::to_string(opened.error()));
      return false;
    }
    root = directory;
    store.emplace(std::move(*opened));
    return true;
  }

  void close_store() {
    store.reset();
  }

  // 先声明临时目录，再声明 root/store：成员按声明逆序析构，保证仓库
  // 先于目录销毁，目录删除时不会碰到仍打开的文件。
  tagimg::test::TempDir temp_dir{"cache"};
  std::filesystem::path root;
  std::optional<ImageCacheStore> store;
};

} // namespace

TEST_F(CacheStoreTest, Miss) {
  auto found = store->find(make_key("img-miss", ImageSizePreset::Thumb));
  ASSERT_TRUE(found.has_value());
  EXPECT_TRUE(*found == nullptr);
}

TEST_F(CacheStoreTest, WriteCommitRead) {
  const std::string payload = "hello cache";
  const auto key =
      make_key("img-write", ImageSizePreset::Small, "avif", "image/avif");
  auto created = store->create(key);
  ASSERT_TRUE(created.has_value());
  auto object = std::move(*created);

  auto writer = object->open_write();
  ASSERT_TRUE(writer.has_value());
  auto written = (*writer)->write(std::span<const std::byte>(
      reinterpret_cast<const std::byte *>(payload.data()), payload.size()));
  ASSERT_TRUE(written.has_value());
  EXPECT_EQ(*written, payload.size());
  ASSERT_TRUE((*writer)->finish().has_value());

  // finish 之后、commit 之前：本句柄可读，find 还看不到。
  EXPECT_EQ(object->size(), payload.size());
  std::string pending;
  ASSERT_TRUE(read_all(*object, pending));
  EXPECT_EQ(pending, payload);
  auto early = store->find(key);
  ASSERT_TRUE(early.has_value());
  EXPECT_TRUE(*early == nullptr);

  // finish 后对象转只读。
  EXPECT_EQ(object->open_write().error(), CacheError::InvalidArgument);
  ASSERT_TRUE(object->set_metadata(tagimg::cache::CacheMetadata{"image/avif"})
                  .has_value());

  auto committed = object->commit();
  ASSERT_TRUE(committed.has_value());
  EXPECT_EQ(*committed, CacheCommit::Committed);
  // commit 幂等。
  ASSERT_TRUE(object->commit().has_value());
  EXPECT_EQ(*object->commit(), CacheCommit::Committed);

  auto found = store->find(key);
  ASSERT_TRUE(found.has_value());
  ASSERT_TRUE(*found != nullptr);
  auto &hittable = **found;
  EXPECT_EQ(hittable.size(), payload.size());
  auto metadata = hittable.metadata();
  ASSERT_TRUE(metadata.has_value());
  EXPECT_EQ(metadata->content_type, "image/avif");
  std::string read_back;
  ASSERT_TRUE(read_all(hittable, read_back));
  EXPECT_EQ(read_back, payload);
}

TEST_F(CacheStoreTest, WriteStateMachine) {
  const auto key = make_key("img-state", ImageSizePreset::Thumb);

  auto created = store->create(key);
  ASSERT_TRUE(created.has_value());
  auto object = std::move(*created);

  // 未 finish 就 commit 非法，且不破坏现场。
  EXPECT_EQ(object->commit().error(), CacheError::InvalidArgument);
  EXPECT_EQ(object->open_read().error(), CacheError::NotFound);

  auto writer = object->open_write();
  ASSERT_TRUE(writer.has_value());
  // 同一对象只允许一个写流。
  EXPECT_EQ(object->open_write().error(), CacheError::InvalidArgument);

  ASSERT_TRUE((*writer)->write(std::span<const std::byte>()).has_value());
  ASSERT_TRUE((*writer)->finish().has_value());
  // finish 幂等。
  EXPECT_TRUE((*writer)->finish().has_value());
  // finish 之后再写非法。
  const std::byte one{1};
  EXPECT_EQ((*writer)->write(std::span<const std::byte>(&one, 1)).error(),
            tagimg::io::ByteIoError::InvalidArgument);
  *writer = nullptr;

  // 提交空内容也可以；size 为 0。
  EXPECT_EQ(object->size(), 0u);
  ASSERT_TRUE(object->commit().has_value());
}

TEST_F(CacheStoreTest, AbortCleanup) {
  const auto key = make_key("img-abort", ImageSizePreset::Thumb);
  {
    auto created = store->create(key);
    ASSERT_TRUE(created.has_value());
    auto object = std::move(*created);
    auto writer = object->open_write();
    ASSERT_TRUE(writer.has_value());
    const std::string partial = "partial";
    ASSERT_TRUE((*writer)
                    ->write(std::span<const std::byte>(
                        reinterpret_cast<const std::byte *>(partial.data()),
                        partial.size()))
                    .has_value());
    // 未 finish 直接析构 => 中止。
  }
  EXPECT_FALSE(exists(*store, key));
  EXPECT_EQ(count_files(root, ".part"), 0u);
}

TEST_F(CacheStoreTest, OversizeSkip) {
  ASSERT_TRUE(open_store(64));
  const auto key = make_key("img-big", ImageSizePreset::Regular);
  CacheCommit outcome = CacheCommit::Committed;
  ASSERT_TRUE(write_payload(*store, key, std::string(65, 'x'), &outcome));
  EXPECT_EQ(outcome, CacheCommit::SkippedOverLimit);
  EXPECT_FALSE(exists(*store, key));
  EXPECT_EQ(count_files(root, ".part"), 0u);
  EXPECT_TRUE(cached_files(root).empty());
}

// SkippedOverLimit 之后该句柄读写都应该是 Closed。
TEST_F(CacheStoreTest, SkipClosesHandle) {
  ASSERT_TRUE(open_store(8));
  const auto key = make_key("img-skip", ImageSizePreset::Regular);

  auto created = store->create(key);
  ASSERT_TRUE(created.has_value());
  auto object = std::move(*created);
  auto writer = object->open_write();
  ASSERT_TRUE(writer.has_value());
  const std::string payload(9, 'x');
  ASSERT_TRUE((*writer)
                  ->write(std::span<const std::byte>(
                      reinterpret_cast<const std::byte *>(payload.data()),
                      payload.size()))
                  .has_value());
  ASSERT_TRUE((*writer)->finish().has_value());
  auto committed = object->commit();
  ASSERT_TRUE(committed.has_value());
  EXPECT_EQ(*committed, CacheCommit::SkippedOverLimit);

  EXPECT_EQ(object->open_read().error(), CacheError::Closed);
  EXPECT_EQ(object->open_write().error(), CacheError::Closed);
  EXPECT_EQ(object->metadata().error(), CacheError::Closed);
  EXPECT_EQ(count_files(root, ".part"), 0u);
}

TEST_F(CacheStoreTest, EvictionPriority) {
  ASSERT_TRUE(open_store(30));

  const auto mini = make_key("img-mini", ImageSizePreset::Mini);
  const auto thumb = make_key("img-thumb", ImageSizePreset::Thumb);
  const auto regular = make_key("img-regular", ImageSizePreset::Regular);
  const auto original = make_key("img-original", ImageSizePreset::Original);
  ASSERT_TRUE(write_payload(*store, mini, "0123456789", nullptr));
  ASSERT_TRUE(write_payload(*store, thumb, "0123456789", nullptr));
  ASSERT_TRUE(write_payload(*store, regular, "0123456789", nullptr));
  EXPECT_TRUE(exists(*store, mini));
  EXPECT_TRUE(exists(*store, thumb));
  EXPECT_TRUE(exists(*store, regular));

  ASSERT_TRUE(write_payload(*store, original, "0123456789", nullptr));
  EXPECT_TRUE(exists(*store, mini));
  EXPECT_TRUE(exists(*store, thumb));
  EXPECT_FALSE(exists(*store, regular));
  EXPECT_TRUE(exists(*store, original));

  const auto small = make_key("img-small", ImageSizePreset::Small);
  ASSERT_TRUE(write_payload(*store, small, "0123456789", nullptr));
  EXPECT_FALSE(exists(*store, original));
  EXPECT_TRUE(exists(*store, small));
  EXPECT_TRUE(exists(*store, thumb));
  EXPECT_TRUE(exists(*store, mini));

  const auto regular2 = make_key("img-regular-2", ImageSizePreset::Regular);
  ASSERT_TRUE(write_payload(*store, regular2, "0123456789", nullptr));
  EXPECT_FALSE(exists(*store, small));
  EXPECT_TRUE(exists(*store, regular2));
  EXPECT_TRUE(exists(*store, thumb));
  EXPECT_TRUE(exists(*store, mini));
}

TEST_F(CacheStoreTest, LastHitLru) {
  ASSERT_TRUE(open_store(20));

  const auto a = make_key("img-a", ImageSizePreset::Thumb);
  const auto b = make_key("img-b", ImageSizePreset::Thumb);
  const auto c = make_key("img-c", ImageSizePreset::Thumb);
  ASSERT_TRUE(write_payload(*store, a, "AAAAAAAAAA", nullptr));
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  ASSERT_TRUE(write_payload(*store, b, "BBBBBBBBBB", nullptr));
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  EXPECT_TRUE(exists(*store, a));

  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  ASSERT_TRUE(write_payload(*store, c, "CCCCCCCCCC", nullptr));
  EXPECT_TRUE(exists(*store, a));
  EXPECT_FALSE(exists(*store, b));
  EXPECT_TRUE(exists(*store, c));
}

TEST_F(CacheStoreTest, SkipInUse) {
  ASSERT_TRUE(open_store(20));

  const auto held = make_key("img-held", ImageSizePreset::Original);
  const auto other = make_key("img-other", ImageSizePreset::Thumb);
  const auto fresh = make_key("img-fresh", ImageSizePreset::Small);
  ASSERT_TRUE(write_payload(*store, held, "0123456789", nullptr));
  ASSERT_TRUE(write_payload(*store, other, "0123456789", nullptr));

  // find 持有读引用，淘汰时必须跳过它。
  auto held_object = store->find(held);
  ASSERT_TRUE(held_object.has_value());
  ASSERT_TRUE(*held_object != nullptr);

  ASSERT_TRUE(write_payload(*store, fresh, "0123456789", nullptr));
  EXPECT_TRUE(exists(*store, held));
  EXPECT_FALSE(exists(*store, other));
  EXPECT_TRUE(exists(*store, fresh));
}

TEST_F(CacheStoreTest, SelfHeal) {
  const auto key = make_key("img-heal", ImageSizePreset::Thumb);
  ASSERT_TRUE(write_payload(*store, key, "0123456789", nullptr));

  auto files = cached_files(root);
  ASSERT_EQ(files.size(), 1u);
  const auto path = files.front();
  EXPECT_TRUE(std::filesystem::exists(path));

  // 文件被外部删除：find 应视为未命中。
  std::filesystem::remove(path);
  EXPECT_FALSE(exists(*store, key));

  ASSERT_TRUE(write_payload(*store, key, "0123456789", nullptr));
  files = cached_files(root);
  ASSERT_EQ(files.size(), 1u);
  EXPECT_TRUE(std::filesystem::exists(files.front()));

  // 文件内容被截断：大小不符，同样视为未命中并自愈。
  {
    std::ofstream truncate(files.front(), std::ios::binary | std::ios::trunc);
    truncate.write("abc", 3);
  }
  EXPECT_FALSE(exists(*store, key));
  ASSERT_TRUE(write_payload(*store, key, "0123456789", nullptr));
  EXPECT_TRUE(exists(*store, key));
}

TEST_F(CacheStoreTest, Reconcile) {
  const auto key = make_key("img-reconcile", ImageSizePreset::Small);
  ASSERT_TRUE(write_payload(*store, key, "0123456789", nullptr));
  auto files = cached_files(root);
  ASSERT_EQ(files.size(), 1u);
  const auto cached_path = files.front();

  // 关闭仓库后模拟外部改动：删除正式文件，再放一个孤儿文件。
  close_store();
  EXPECT_TRUE(std::filesystem::exists(cached_path));
  std::filesystem::remove(cached_path);
  const auto orphan_dir = root / "zz";
  std::filesystem::create_directories(orphan_dir);
  const auto orphan = orphan_dir / "orphan.bin";
  {
    std::ofstream out(orphan, std::ios::binary);
    out << "orphan";
  }

  // 重新打开触发启动对账：孤儿被清理，已删文件视为未命中。
  ASSERT_TRUE(open_store());
  EXPECT_FALSE(exists(*store, key));
  EXPECT_FALSE(std::filesystem::exists(orphan));
  ASSERT_TRUE(write_payload(*store, key, "rebuilt", nullptr));
  EXPECT_TRUE(exists(*store, key));
}

TEST_F(CacheStoreTest, ConcurrentSameKey) {
  const auto key = make_key("img-concurrent", ImageSizePreset::Regular);

  constexpr int kThreads = 8;
  constexpr int kIterations = 5;
  auto &cache = *store;
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int thread = 0; thread < kThreads; ++thread) {
    threads.emplace_back([&cache, key, thread]() {
      const std::string payload =
          "thread-" + std::to_string(thread) + std::string(256, 'x');
      for (int i = 0; i < kIterations; ++i) {
        auto found = cache.find(key);
        if (found && *found != nullptr) {
          std::string content;
          read_all(**found, content);
          continue;
        }
        write_payload(cache, key, payload, nullptr);
      }
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }

  auto found = store->find(key);
  ASSERT_TRUE(found.has_value());
  ASSERT_TRUE(*found != nullptr);
  std::string content;
  ASSERT_TRUE(read_all(**found, content));
  EXPECT_EQ(content.rfind("thread-", 0), 0u);
  EXPECT_GE(content.size(), 7u + 1u + 256u);
}

TEST_F(CacheStoreTest, DisabledStore) {
  ASSERT_TRUE(open_store_at(temp_dir / "disabled", 0, false));
  EXPECT_FALSE(store->enabled());

  const auto key = make_key("img-disabled", ImageSizePreset::Thumb);
  auto found = store->find(key);
  ASSERT_TRUE(found.has_value());
  EXPECT_TRUE(*found == nullptr);

  // 禁用时 create 直接返回 Closed。
  auto created = store->create(key);
  ASSERT_FALSE(created.has_value());
  EXPECT_EQ(created.error(), CacheError::Closed);

  close_store();
  EXPECT_EQ(count_files(root, ".part"), 0u);
}

// remove 之后句柄与在途读流都失效，且 find 立刻查不到。
TEST_F(CacheStoreTest, RemoveInvalidates) {
  const auto key = make_key("img-remove", ImageSizePreset::Regular);
  const std::string payload = "remove-payload";
  ASSERT_TRUE(write_payload(*store, key, payload, nullptr));

  auto found = store->find(key);
  ASSERT_TRUE(found.has_value());
  ASSERT_TRUE(*found != nullptr);
  auto object = std::move(*found);

  auto reader = object->open_read();
  ASSERT_TRUE(reader.has_value());
  std::vector<std::byte> buffer(4);
  auto first = (*reader)->read(buffer);
  ASSERT_TRUE(first.has_value());
  EXPECT_GT(*first, 0u);

  ASSERT_TRUE(object->remove().has_value());
  // 幂等。
  EXPECT_TRUE(object->remove().has_value());
  EXPECT_EQ((*reader)->read(buffer).error(), tagimg::io::ByteIoError::Closed);
  EXPECT_EQ(object->open_read().error(), CacheError::Closed);
  EXPECT_FALSE(exists(*store, key));
  EXPECT_TRUE(cached_files(root).empty());
}

// 已 finish 未 commit 的句柄，remove 应丢弃暂存并成功。
TEST_F(CacheStoreTest, RemovePendingWrite) {
  const auto key = make_key("img-pending", ImageSizePreset::Thumb);

  auto created = store->create(key);
  ASSERT_TRUE(created.has_value());
  auto object = std::move(*created);
  auto writer = object->open_write();
  ASSERT_TRUE(writer.has_value());
  const std::string payload = "pending";
  ASSERT_TRUE((*writer)
                  ->write(std::span<const std::byte>(
                      reinterpret_cast<const std::byte *>(payload.data()),
                      payload.size()))
                  .has_value());
  ASSERT_TRUE((*writer)->finish().has_value());

  EXPECT_TRUE(object->remove().has_value());
  EXPECT_EQ(count_files(root, ".part"), 0u);
  EXPECT_TRUE(cached_files(root).empty());
  EXPECT_FALSE(exists(*store, key));
}

// remove 之后同 key 可以重新写入：失效标志要换新的一代，否则新对象
// 一创建就处于 Closed，永远写不进去。
TEST_F(CacheStoreTest, RecreateAfterRemove) {
  const auto key = make_key("img-recreate", ImageSizePreset::Regular);
  ASSERT_TRUE(write_payload(*store, key, "first", nullptr));
  EXPECT_TRUE(exists(*store, key));

  auto found = store->find(key);
  ASSERT_TRUE(found.has_value());
  ASSERT_TRUE(*found != nullptr);
  EXPECT_TRUE((*found)->remove().has_value());
  EXPECT_FALSE(exists(*store, key));

  // 重新写入必须成功，且能被 find 命中。
  ASSERT_TRUE(write_payload(*store, key, "second", nullptr));
  EXPECT_TRUE(exists(*store, key));
  auto again = store->find(key);
  ASSERT_TRUE(again.has_value());
  ASSERT_TRUE(*again != nullptr);
  std::string content;
  ASSERT_TRUE(read_all(**again, content));
  EXPECT_EQ(content, "second");
}

TEST_F(CacheStoreTest, TransientEnabled) {
  UnstoredImageCacheSpec spec;
  spec.extension = "img";
  spec.content_type = "image/jpeg";
  auto created = store->create_transient(spec);
  ASSERT_TRUE(created.has_value());
  auto object = std::move(*created);

  auto initial_metadata = object->metadata();
  ASSERT_TRUE(initial_metadata.has_value());
  EXPECT_EQ(initial_metadata->content_type, "image/jpeg");
  EXPECT_EQ(object->size(), 0u);

  auto writer = object->open_write();
  ASSERT_TRUE(writer.has_value());
  const std::string payload = "transient payload";
  auto written = (*writer)->write(std::span<const std::byte>(
      reinterpret_cast<const std::byte *>(payload.data()), payload.size()));
  ASSERT_TRUE(written.has_value());
  EXPECT_EQ(*written, payload.size());
  ASSERT_TRUE((*writer)->finish().has_value());
  writer->reset();

  EXPECT_EQ(object->size(), payload.size());

  auto *local = dynamic_cast<tagimg::cache::ILocalFileObject *>(object.get());
  ASSERT_NE(local, nullptr);
  auto path = local->local_path();
  ASSERT_TRUE(path.has_value());
  EXPECT_TRUE(std::filesystem::exists(*path));
  EXPECT_EQ(path->parent_path(), root / "tmp");

  std::string content;
  ASSERT_TRUE(read_all(*object, content));
  EXPECT_EQ(content, payload);
  ASSERT_TRUE(read_all(*object, content));
  EXPECT_EQ(content, payload);

  tagimg::cache::CacheMetadata metadata;
  metadata.content_type = "image/png";
  ASSERT_TRUE(object->set_metadata(std::move(metadata)).has_value());
  auto updated_metadata = object->metadata();
  ASSERT_TRUE(updated_metadata.has_value());
  EXPECT_EQ(updated_metadata->content_type, "image/png");

  auto committed = object->commit();
  ASSERT_TRUE(committed.has_value());
  EXPECT_EQ(*committed, CacheCommit::Committed);
  auto repeated = object->commit();
  ASSERT_TRUE(repeated.has_value());
  EXPECT_EQ(*repeated, CacheCommit::Committed);

  ASSERT_TRUE(read_all(*object, content));
  EXPECT_EQ(content, payload);
  EXPECT_TRUE(local->local_path().has_value());

  tagimg::cache::CacheMetadata late;
  late.content_type = "image/webp";
  auto rejected = object->set_metadata(std::move(late));
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(rejected.error(), CacheError::InvalidArgument);

  EXPECT_TRUE(cached_files(root).empty());

  EXPECT_TRUE(object->remove().has_value());
  EXPECT_FALSE(local->local_path().has_value());
  auto after_remove = object->open_read();
  ASSERT_FALSE(after_remove.has_value());
  EXPECT_EQ(after_remove.error(), CacheError::Closed);
  EXPECT_TRUE(object->remove().has_value());
  EXPECT_EQ(count_files(root, ".part"), 0u);
}

TEST_F(CacheStoreTest, TransientDisabled) {
  ASSERT_TRUE(open_store_at(temp_dir / "disabled", 0, false));
  EXPECT_FALSE(store->enabled());

  std::filesystem::path path;
  {
    UnstoredImageCacheSpec spec;
    spec.extension = "img";
    auto created = store->create_transient(spec);
    ASSERT_TRUE(created.has_value());
    auto object = std::move(*created);
    auto writer = object->open_write();
    ASSERT_TRUE(writer.has_value());
    const std::string payload = "disabled store";
    auto written = (*writer)->write(std::span<const std::byte>(
        reinterpret_cast<const std::byte *>(payload.data()), payload.size()));
    ASSERT_TRUE(written.has_value());
    ASSERT_TRUE((*writer)->finish().has_value());
    writer->reset();

    auto *local = dynamic_cast<tagimg::cache::ILocalFileObject *>(object.get());
    ASSERT_NE(local, nullptr);
    auto local_path = local->local_path();
    ASSERT_TRUE(local_path.has_value());
    path = *local_path;
    EXPECT_TRUE(std::filesystem::exists(path));
    EXPECT_EQ(path.parent_path(), root / "tmp");
    EXPECT_FALSE(std::filesystem::exists(root / "index.sqlite3"));
  }

  // 对象析构后 tmp 文件被清理，且禁用仓库不产生索引库。
  EXPECT_FALSE(std::filesystem::exists(path));
  close_store();
  EXPECT_EQ(count_files(root, ".part"), 0u);
}

TEST_F(CacheStoreTest, TransientRemoveInvalidates) {
  UnstoredImageCacheSpec spec;
  spec.extension = "img";
  auto created = store->create_transient(spec);
  ASSERT_TRUE(created.has_value());
  auto object = std::move(*created);
  auto writer = object->open_write();
  ASSERT_TRUE(writer.has_value());
  const std::string payload = "0123456789abcdef";
  auto written = (*writer)->write(std::span<const std::byte>(
      reinterpret_cast<const std::byte *>(payload.data()), payload.size()));
  ASSERT_TRUE(written.has_value());
  ASSERT_TRUE((*writer)->finish().has_value());
  writer->reset();

  auto reader = object->open_read();
  ASSERT_TRUE(reader.has_value());
  std::array<std::byte, 4> buffer{};
  auto first = (*reader)->read(buffer);
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(*first, buffer.size());

  EXPECT_TRUE(object->remove().has_value());
  auto next = (*reader)->read(buffer);
  ASSERT_FALSE(next.has_value());
  EXPECT_EQ(next.error(), tagimg::io::ByteIoError::Closed);

  auto *local = dynamic_cast<tagimg::cache::ILocalFileObject *>(object.get());
  ASSERT_NE(local, nullptr);
  EXPECT_FALSE(local->local_path().has_value());
  auto reopened = object->open_read();
  ASSERT_FALSE(reopened.has_value());
  EXPECT_EQ(reopened.error(), CacheError::Closed);
}

TEST_F(CacheStoreTest, TransientCommitKeepsTmpUntilDestroy) {
  std::filesystem::path path;
  {
    UnstoredImageCacheSpec spec;
    spec.extension = "img";
    auto created = store->create_transient(spec);
    ASSERT_TRUE(created.has_value());
    auto object = std::move(*created);
    auto writer = object->open_write();
    ASSERT_TRUE(writer.has_value());
    const std::string payload = "kept";
    auto written = (*writer)->write(std::span<const std::byte>(
        reinterpret_cast<const std::byte *>(payload.data()), payload.size()));
    ASSERT_TRUE(written.has_value());
    ASSERT_TRUE((*writer)->finish().has_value());
    writer->reset();
    ASSERT_TRUE(object->commit().has_value());

    auto *local = dynamic_cast<tagimg::cache::ILocalFileObject *>(object.get());
    ASSERT_NE(local, nullptr);
    auto local_path = local->local_path();
    ASSERT_TRUE(local_path.has_value());
    path = *local_path;
    EXPECT_TRUE(std::filesystem::exists(path));
  }
  EXPECT_FALSE(std::filesystem::exists(path));
  close_store();
  EXPECT_EQ(count_files(root, ".part"), 0u);
}

TEST_F(CacheStoreTest, KeyHelpers) {
  const auto source = tagimg::make_source_cache_key("img-key", "image/jpeg");
  EXPECT_EQ(source.params.preset, ImageSizePreset::Original);
  EXPECT_EQ(source.params.extension, "bin");
  EXPECT_EQ(source.params.content_type, "image/jpeg");

  tagimg::ImageProcessingConfig processing;
  processing.quality = 70;
  processing.speed = 4;
  processing.animated_quality = 30;
  processing.animated_speed = 8;
  const auto variant = tagimg::make_variant_cache_key(
      "img-key", ImageSizePreset::Thumb, processing);
  EXPECT_EQ(variant.params.preset, ImageSizePreset::Thumb);
  EXPECT_EQ(variant.params.extension, "avif");
  EXPECT_EQ(variant.params.content_type, "image/avif");
  EXPECT_EQ(variant.params.quality, 70u);
  EXPECT_EQ(variant.params.speed, 4u);
  EXPECT_NE(tagimg::canonical_cache_key(source),
            tagimg::canonical_cache_key(variant));
}