// 图片缓存层 smoke：不依赖数据库、sidecar 或网络。
//
// 覆盖：未命中、写入/提交/读取、双轨可见性、未提交清理、写流状态机、
// 优先级淘汰、LRU 刷新、占用中跳过、超上限放弃、自愈、启动对账、
// 并发写同一 key、禁用仓库、remove 失效语义、源/变体 key 构造。
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include "cache/cache_object.hpp"
#include "cache/image_cache_keys.hpp"
#include "cache/image_cache_store.hpp"
#include "common/image_size.hpp"
#include "io/byte_io.hpp"

namespace {

using tagimg::ImageCacheConfig;
using tagimg::ImageCacheKey;
using tagimg::ImageCacheStore;
using tagimg::ImageSizePreset;
using tagimg::UnstoredImageCacheSpec;
using tagimg::cache::CacheCommit;
using tagimg::cache::CacheError;
using tagimg::cache::ICacheObject;

int g_failures = 0;

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      std::cerr << "FAIL " << __FILE__ << ':' << __LINE__ << ": "              \
                << #condition << '\n';                                         \
      ++g_failures;                                                            \
      return false;                                                            \
    }                                                                          \
  } while (false)

std::filesystem::path make_root(const std::string &name) {
  const auto stamp =
      std::chrono::steady_clock::now().time_since_epoch().count();
  return std::filesystem::temp_directory_path() /
         ("tagimg_cache_smoke_" + name + "_" + std::to_string(::getpid()) +
          "_" + std::to_string(stamp));
}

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

bool test_miss() {
  const auto root = make_root("miss");
  {
    auto opened =
        ImageCacheStore::open(make_config(root, 0), root.parent_path());
    CHECK(opened.has_value());
    auto store = std::move(*opened);
    auto found = store.find(make_key("img-miss", ImageSizePreset::Thumb));
    CHECK(found.has_value());
    CHECK(*found == nullptr);
  }
  std::filesystem::remove_all(root);
  return true;
}

bool test_write_commit_read() {
  const auto root = make_root("write");
  {
    auto opened =
        ImageCacheStore::open(make_config(root, 0), root.parent_path());
    CHECK(opened.has_value());
    auto store = std::move(*opened);

    const std::string payload = "hello cache";
    const auto key =
        make_key("img-write", ImageSizePreset::Small, "avif", "image/avif");
    auto created = store.create(key);
    CHECK(created.has_value());
    auto object = std::move(*created);

    auto writer = object->open_write();
    CHECK(writer.has_value());
    auto written = (*writer)->write(std::span<const std::byte>(
        reinterpret_cast<const std::byte *>(payload.data()), payload.size()));
    CHECK(written.has_value());
    CHECK(*written == payload.size());
    CHECK((*writer)->finish().has_value());

    // finish 之后、commit 之前：本句柄可读，find 还看不到。
    CHECK(object->size() == payload.size());
    std::string pending;
    CHECK(read_all(*object, pending));
    CHECK(pending == payload);
    auto early = store.find(key);
    CHECK(early.has_value());
    CHECK(*early == nullptr);

    // finish 后对象转只读。
    CHECK(object->open_write().error() == CacheError::InvalidArgument);
    CHECK(object->set_metadata(tagimg::cache::CacheMetadata{"image/avif"})
              .has_value());

    auto committed = object->commit();
    CHECK(committed.has_value());
    CHECK(*committed == CacheCommit::Committed);
    // commit 幂等。
    CHECK(object->commit().has_value());
    CHECK(*object->commit() == CacheCommit::Committed);

    auto found = store.find(key);
    CHECK(found.has_value());
    CHECK(*found != nullptr);
    auto &hittable = **found;
    CHECK(hittable.size() == payload.size());
    auto metadata = hittable.metadata();
    CHECK(metadata.has_value());
    CHECK(metadata->content_type == "image/avif");
    std::string read_back;
    CHECK(read_all(hittable, read_back));
    CHECK(read_back == payload);
  }
  std::filesystem::remove_all(root);
  return true;
}

bool test_write_state_machine() {
  const auto root = make_root("state");
  {
    auto opened =
        ImageCacheStore::open(make_config(root, 0), root.parent_path());
    CHECK(opened.has_value());
    auto store = std::move(*opened);
    const auto key = make_key("img-state", ImageSizePreset::Thumb);

    auto created = store.create(key);
    CHECK(created.has_value());
    auto object = std::move(*created);

    // 未 finish 就 commit 非法，且不破坏现场。
    CHECK(object->commit().error() == CacheError::InvalidArgument);
    CHECK(object->open_read().error() == CacheError::NotFound);

    auto writer = object->open_write();
    CHECK(writer.has_value());
    // 同一对象只允许一个写流。
    CHECK(object->open_write().error() == CacheError::InvalidArgument);

    CHECK((*writer)->write(std::span<const std::byte>()).has_value());
    CHECK((*writer)->finish().has_value());
    // finish 幂等。
    CHECK((*writer)->finish().has_value());
    // finish 之后再写非法。
    const std::byte one{1};
    CHECK((*writer)->write(std::span<const std::byte>(&one, 1)).error() ==
          tagimg::io::ByteIoError::InvalidArgument);
    *writer = nullptr;

    // 提交空内容也可以；size 为 0。
    CHECK(object->size() == 0);
    CHECK(object->commit().has_value());
  }
  std::filesystem::remove_all(root);
  return true;
}

bool test_abort_cleanup() {
  const auto root = make_root("abort");
  {
    auto opened =
        ImageCacheStore::open(make_config(root, 0), root.parent_path());
    CHECK(opened.has_value());
    auto store = std::move(*opened);
    const auto key = make_key("img-abort", ImageSizePreset::Thumb);
    {
      auto created = store.create(key);
      CHECK(created.has_value());
      auto object = std::move(*created);
      auto writer = object->open_write();
      CHECK(writer.has_value());
      const std::string partial = "partial";
      CHECK((*writer)
                ->write(std::span<const std::byte>(
                    reinterpret_cast<const std::byte *>(partial.data()),
                    partial.size()))
                .has_value());
      // 未 finish 直接析构 => 中止。
    }
    CHECK(!exists(store, key));
    CHECK(count_files(root, ".part") == 0);
  }
  std::filesystem::remove_all(root);
  return true;
}

bool test_oversize_skip() {
  const auto root = make_root("oversize");
  {
    auto opened =
        ImageCacheStore::open(make_config(root, 64), root.parent_path());
    CHECK(opened.has_value());
    auto store = std::move(*opened);
    const auto key = make_key("img-big", ImageSizePreset::Regular);
    CacheCommit outcome = CacheCommit::Committed;
    CHECK(write_payload(store, key, std::string(65, 'x'), &outcome));
    CHECK(outcome == CacheCommit::SkippedOverLimit);
    CHECK(!exists(store, key));
    CHECK(count_files(root, ".part") == 0);
    CHECK(cached_files(root).empty());
  }
  std::filesystem::remove_all(root);
  return true;
}

// SkippedOverLimit 之后该句柄读写都应该是 Closed。
bool test_skip_closes_handle() {
  const auto root = make_root("skipclosed");
  {
    auto opened =
        ImageCacheStore::open(make_config(root, 8), root.parent_path());
    CHECK(opened.has_value());
    auto store = std::move(*opened);
    const auto key = make_key("img-skip", ImageSizePreset::Regular);

    auto created = store.create(key);
    CHECK(created.has_value());
    auto object = std::move(*created);
    auto writer = object->open_write();
    CHECK(writer.has_value());
    const std::string payload(9, 'x');
    CHECK((*writer)
              ->write(std::span<const std::byte>(
                  reinterpret_cast<const std::byte *>(payload.data()),
                  payload.size()))
              .has_value());
    CHECK((*writer)->finish().has_value());
    auto committed = object->commit();
    CHECK(committed.has_value());
    CHECK(*committed == CacheCommit::SkippedOverLimit);

    CHECK(object->open_read().error() == CacheError::Closed);
    CHECK(object->open_write().error() == CacheError::Closed);
    CHECK(object->metadata().error() == CacheError::Closed);
    CHECK(count_files(root, ".part") == 0);
  }
  std::filesystem::remove_all(root);
  return true;
}

bool test_eviction_priority() {
  const auto root = make_root("priority");
  {
    auto opened =
        ImageCacheStore::open(make_config(root, 30), root.parent_path());
    CHECK(opened.has_value());
    auto store = std::move(*opened);

    const auto mini = make_key("img-mini", ImageSizePreset::Mini);
    const auto thumb = make_key("img-thumb", ImageSizePreset::Thumb);
    const auto regular = make_key("img-regular", ImageSizePreset::Regular);
    const auto original = make_key("img-original", ImageSizePreset::Original);
    CHECK(write_payload(store, mini, "0123456789", nullptr));
    CHECK(write_payload(store, thumb, "0123456789", nullptr));
    CHECK(write_payload(store, regular, "0123456789", nullptr));
    CHECK(exists(store, mini));
    CHECK(exists(store, thumb));
    CHECK(exists(store, regular));

    CHECK(write_payload(store, original, "0123456789", nullptr));
    CHECK(exists(store, mini));
    CHECK(exists(store, thumb));
    CHECK(!exists(store, regular));
    CHECK(exists(store, original));

    const auto small = make_key("img-small", ImageSizePreset::Small);
    CHECK(write_payload(store, small, "0123456789", nullptr));
    CHECK(!exists(store, original));
    CHECK(exists(store, small));
    CHECK(exists(store, thumb));
    CHECK(exists(store, mini));

    const auto regular2 = make_key("img-regular-2", ImageSizePreset::Regular);
    CHECK(write_payload(store, regular2, "0123456789", nullptr));
    CHECK(!exists(store, small));
    CHECK(exists(store, regular2));
    CHECK(exists(store, thumb));
    CHECK(exists(store, mini));
  }
  std::filesystem::remove_all(root);
  return true;
}

bool test_last_hit_lru() {
  const auto root = make_root("lru");
  {
    auto opened =
        ImageCacheStore::open(make_config(root, 20), root.parent_path());
    CHECK(opened.has_value());
    auto store = std::move(*opened);

    const auto a = make_key("img-a", ImageSizePreset::Thumb);
    const auto b = make_key("img-b", ImageSizePreset::Thumb);
    const auto c = make_key("img-c", ImageSizePreset::Thumb);
    CHECK(write_payload(store, a, "AAAAAAAAAA", nullptr));
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(write_payload(store, b, "BBBBBBBBBB", nullptr));
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(exists(store, a));

    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(write_payload(store, c, "CCCCCCCCCC", nullptr));
    CHECK(exists(store, a));
    CHECK(!exists(store, b));
    CHECK(exists(store, c));
  }
  std::filesystem::remove_all(root);
  return true;
}

bool test_skip_in_use() {
  const auto root = make_root("inuse");
  {
    auto opened =
        ImageCacheStore::open(make_config(root, 20), root.parent_path());
    CHECK(opened.has_value());
    auto store = std::move(*opened);

    const auto held = make_key("img-held", ImageSizePreset::Original);
    const auto other = make_key("img-other", ImageSizePreset::Thumb);
    const auto fresh = make_key("img-fresh", ImageSizePreset::Small);
    CHECK(write_payload(store, held, "0123456789", nullptr));
    CHECK(write_payload(store, other, "0123456789", nullptr));

    // find 持有读引用，淘汰时必须跳过它。
    auto held_object = store.find(held);
    CHECK(held_object.has_value());
    CHECK(*held_object != nullptr);

    CHECK(write_payload(store, fresh, "0123456789", nullptr));
    CHECK(exists(store, held));
    CHECK(!exists(store, other));
    CHECK(exists(store, fresh));
  }
  std::filesystem::remove_all(root);
  return true;
}

bool test_self_heal() {
  const auto root = make_root("heal");
  {
    auto opened =
        ImageCacheStore::open(make_config(root, 0), root.parent_path());
    CHECK(opened.has_value());
    auto store = std::move(*opened);
    const auto key = make_key("img-heal", ImageSizePreset::Thumb);
    CHECK(write_payload(store, key, "0123456789", nullptr));

    auto files = cached_files(root);
    CHECK(files.size() == 1);
    const auto path = files.front();
    CHECK(std::filesystem::exists(path));

    // 文件被外部删除：find 应视为未命中。
    std::filesystem::remove(path);
    CHECK(!exists(store, key));

    CHECK(write_payload(store, key, "0123456789", nullptr));
    files = cached_files(root);
    CHECK(files.size() == 1);
    CHECK(std::filesystem::exists(files.front()));

    // 文件内容被截断：大小不符，同样视为未命中并自愈。
    {
      std::ofstream truncate(files.front(), std::ios::binary | std::ios::trunc);
      truncate.write("abc", 3);
    }
    CHECK(!exists(store, key));
    CHECK(write_payload(store, key, "0123456789", nullptr));
    CHECK(exists(store, key));
  }
  std::filesystem::remove_all(root);
  return true;
}

bool test_reconcile() {
  const auto root = make_root("reconcile");
  const auto key = make_key("img-reconcile", ImageSizePreset::Small);
  std::filesystem::path cached_path;
  {
    auto opened =
        ImageCacheStore::open(make_config(root, 0), root.parent_path());
    CHECK(opened.has_value());
    auto store = std::move(*opened);
    CHECK(write_payload(store, key, "0123456789", nullptr));
    auto files = cached_files(root);
    CHECK(files.size() == 1);
    cached_path = files.front();
  }

  CHECK(std::filesystem::exists(cached_path));
  std::filesystem::remove(cached_path);
  const auto orphan_dir = root / "zz";
  std::filesystem::create_directories(orphan_dir);
  const auto orphan = orphan_dir / "orphan.bin";
  {
    std::ofstream out(orphan, std::ios::binary);
    out << "orphan";
  }

  {
    auto opened =
        ImageCacheStore::open(make_config(root, 0), root.parent_path());
    CHECK(opened.has_value());
    auto store = std::move(*opened);
    CHECK(!exists(store, key));
    CHECK(!std::filesystem::exists(orphan));
    CHECK(write_payload(store, key, "rebuilt", nullptr));
    CHECK(exists(store, key));
  }
  std::filesystem::remove_all(root);
  return true;
}

bool test_concurrent_same_key() {
  const auto root = make_root("concurrent");
  {
    auto opened =
        ImageCacheStore::open(make_config(root, 0), root.parent_path());
    CHECK(opened.has_value());
    auto store = std::move(*opened);
    const auto key = make_key("img-concurrent", ImageSizePreset::Regular);

    constexpr int kThreads = 8;
    constexpr int kIterations = 5;
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int thread = 0; thread < kThreads; ++thread) {
      threads.emplace_back([&store, key, thread]() {
        const std::string payload =
            "thread-" + std::to_string(thread) + std::string(256, 'x');
        for (int i = 0; i < kIterations; ++i) {
          auto found = store.find(key);
          if (found && *found != nullptr) {
            std::string content;
            read_all(**found, content);
            continue;
          }
          write_payload(store, key, payload, nullptr);
        }
      });
    }
    for (auto &thread : threads) {
      thread.join();
    }

    auto found = store.find(key);
    CHECK(found.has_value());
    CHECK(*found != nullptr);
    std::string content;
    CHECK(read_all(**found, content));
    CHECK(content.rfind("thread-", 0) == 0);
    CHECK(content.size() >= 7 + 1 + 256);
  }
  std::filesystem::remove_all(root);
  return true;
}

bool test_disabled_store() {
  const auto root = make_root("disabled");
  {
    auto config = make_config(root, 0);
    config.enabled = false;
    auto opened = ImageCacheStore::open(config, root.parent_path());
    CHECK(opened.has_value());
    auto store = std::move(*opened);
    CHECK(!store.enabled());

    const auto key = make_key("img-disabled", ImageSizePreset::Thumb);
    auto found = store.find(key);
    CHECK(found.has_value());
    CHECK(*found == nullptr);

    // 禁用时 create 直接返回 Closed。
    auto created = store.create(key);
    CHECK(!created.has_value());
    CHECK(created.error() == CacheError::Closed);
  }
  CHECK(count_files(root, ".part") == 0);
  std::filesystem::remove_all(root);
  return true;
}

// remove 之后句柄与在途读流都失效，且 find 立刻查不到。
bool test_remove_invalidates() {
  const auto root = make_root("remove");
  {
    auto opened =
        ImageCacheStore::open(make_config(root, 0), root.parent_path());
    CHECK(opened.has_value());
    auto store = std::move(*opened);
    const auto key = make_key("img-remove", ImageSizePreset::Regular);
    const std::string payload = "remove-payload";
    CHECK(write_payload(store, key, payload, nullptr));

    auto found = store.find(key);
    CHECK(found.has_value());
    CHECK(*found != nullptr);
    auto object = std::move(*found);

    auto reader = object->open_read();
    CHECK(reader.has_value());
    std::vector<std::byte> buffer(4);
    auto first = (*reader)->read(buffer);
    CHECK(first.has_value());
    CHECK(*first > 0);

    CHECK(object->remove().has_value());
    // 幂等。
    CHECK(object->remove().has_value());
    CHECK((*reader)->read(buffer).error() == tagimg::io::ByteIoError::Closed);
    CHECK(object->open_read().error() == CacheError::Closed);
    CHECK(!exists(store, key));
    CHECK(cached_files(root).empty());
  }
  std::filesystem::remove_all(root);
  return true;
}

// 已 finish 未 commit 的句柄，remove 应丢弃暂存并成功。
bool test_remove_pending_write() {
  const auto root = make_root("removepending");
  {
    auto opened =
        ImageCacheStore::open(make_config(root, 0), root.parent_path());
    CHECK(opened.has_value());
    auto store = std::move(*opened);
    const auto key = make_key("img-pending", ImageSizePreset::Thumb);

    auto created = store.create(key);
    CHECK(created.has_value());
    auto object = std::move(*created);
    auto writer = object->open_write();
    CHECK(writer.has_value());
    const std::string payload = "pending";
    CHECK((*writer)
              ->write(std::span<const std::byte>(
                  reinterpret_cast<const std::byte *>(payload.data()),
                  payload.size()))
              .has_value());
    CHECK((*writer)->finish().has_value());

    CHECK(object->remove().has_value());
    CHECK(count_files(root, ".part") == 0);
    CHECK(cached_files(root).empty());
    CHECK(!exists(store, key));
  }
  std::filesystem::remove_all(root);
  return true;
}

// remove 之后同 key 可以重新写入：失效标志要换新的一代，否则新对象
// 一创建就处于 Closed，永远写不进去。
bool test_recreate_after_remove() {
  const auto root = make_root("recreate");
  {
    auto opened =
        ImageCacheStore::open(make_config(root, 0), root.parent_path());
    CHECK(opened.has_value());
    auto store = std::move(*opened);
    const auto key = make_key("img-recreate", ImageSizePreset::Regular);
    CHECK(write_payload(store, key, "first", nullptr));
    CHECK(exists(store, key));

    auto found = store.find(key);
    CHECK(found.has_value());
    CHECK(*found != nullptr);
    CHECK((*found)->remove().has_value());
    CHECK(!exists(store, key));

    // 重新写入必须成功，且能被 find 命中。
    CHECK(write_payload(store, key, "second", nullptr));
    CHECK(exists(store, key));
    auto again = store.find(key);
    CHECK(again.has_value());
    CHECK(*again != nullptr);
    std::string content;
    CHECK(read_all(**again, content));
    CHECK(content == "second");
  }
  std::filesystem::remove_all(root);
  return true;
}

bool test_transient_enabled() {
  const auto root = make_root("transient_enabled");
  {
    auto opened =
        ImageCacheStore::open(make_config(root, 0), root.parent_path());
    CHECK(opened);
    auto store = std::move(*opened);

    UnstoredImageCacheSpec spec;
    spec.extension = "img";
    spec.content_type = "image/jpeg";
    auto created = store.create_transient(spec);
    CHECK(created);
    auto object = std::move(*created);

    CHECK(object->metadata().has_value());
    CHECK(object->metadata()->content_type == "image/jpeg");
    CHECK(object->size() == 0);

    auto writer = object->open_write();
    CHECK(writer);
    const std::string payload = "transient payload";
    auto written = (*writer)->write(std::span<const std::byte>(
        reinterpret_cast<const std::byte *>(payload.data()), payload.size()));
    CHECK(written);
    CHECK(*written == payload.size());
    CHECK((*writer)->finish());
    writer->reset();

    CHECK(object->size() == payload.size());

    auto *local = dynamic_cast<tagimg::cache::ILocalFileObject *>(object.get());
    CHECK(local != nullptr);
    auto path = local->local_path();
    CHECK(path.has_value());
    CHECK(std::filesystem::exists(*path));
    CHECK(path->parent_path() == root / "tmp");

    std::string content;
    CHECK(read_all(*object, content));
    CHECK(content == payload);
    CHECK(read_all(*object, content));
    CHECK(content == payload);

    tagimg::cache::CacheMetadata metadata;
    metadata.content_type = "image/png";
    CHECK(object->set_metadata(std::move(metadata)));
    CHECK(object->metadata()->content_type == "image/png");

    auto committed = object->commit();
    CHECK(committed);
    CHECK(*committed == CacheCommit::Committed);
    auto repeated = object->commit();
    CHECK(repeated);
    CHECK(*repeated == CacheCommit::Committed);

    CHECK(read_all(*object, content));
    CHECK(content == payload);
    CHECK(local->local_path().has_value());

    tagimg::cache::CacheMetadata late;
    late.content_type = "image/webp";
    auto rejected = object->set_metadata(std::move(late));
    CHECK(!rejected);
    CHECK(rejected.error() == CacheError::InvalidArgument);

    CHECK(cached_files(root).empty());

    CHECK(object->remove().has_value());
    CHECK(!local->local_path().has_value());
    auto after_remove = object->open_read();
    CHECK(!after_remove);
    CHECK(after_remove.error() == CacheError::Closed);
    CHECK(object->remove().has_value());
    CHECK(count_files(root, ".part") == 0);
  }
  std::filesystem::remove_all(root);
  return true;
}

bool test_transient_disabled() {
  const auto root = make_root("transient_disabled");
  std::filesystem::path path;
  {
    ImageCacheConfig config;
    config.enabled = false;
    config.directory = root;
    config.reconcile_on_open = true;
    auto opened = ImageCacheStore::open(config, root.parent_path());
    CHECK(opened);
    auto store = std::move(*opened);
    CHECK(!store.enabled());

    UnstoredImageCacheSpec spec;
    spec.extension = "img";
    auto created = store.create_transient(spec);
    CHECK(created);
    auto object = std::move(*created);
    auto writer = object->open_write();
    CHECK(writer);
    const std::string payload = "disabled store";
    auto written = (*writer)->write(std::span<const std::byte>(
        reinterpret_cast<const std::byte *>(payload.data()), payload.size()));
    CHECK(written);
    CHECK((*writer)->finish());
    writer->reset();

    auto *local = dynamic_cast<tagimg::cache::ILocalFileObject *>(object.get());
    CHECK(local != nullptr);
    auto local_path = local->local_path();
    CHECK(local_path.has_value());
    path = *local_path;
    CHECK(std::filesystem::exists(path));
    CHECK(path.parent_path() == root / "tmp");
    CHECK(!std::filesystem::exists(root / "index.sqlite3"));
  }
  CHECK(!std::filesystem::exists(path));
  CHECK(count_files(root, ".part") == 0);
  std::filesystem::remove_all(root);
  return true;
}

bool test_transient_remove_invalidates() {
  const auto root = make_root("transient_remove");
  {
    auto opened =
        ImageCacheStore::open(make_config(root, 0), root.parent_path());
    CHECK(opened);
    auto store = std::move(*opened);
    UnstoredImageCacheSpec spec;
    spec.extension = "img";
    auto created = store.create_transient(spec);
    CHECK(created);
    auto object = std::move(*created);
    auto writer = object->open_write();
    CHECK(writer);
    const std::string payload = "0123456789abcdef";
    auto written = (*writer)->write(std::span<const std::byte>(
        reinterpret_cast<const std::byte *>(payload.data()), payload.size()));
    CHECK(written);
    CHECK((*writer)->finish());
    writer->reset();

    auto reader = object->open_read();
    CHECK(reader);
    std::array<std::byte, 4> buffer{};
    auto first = (*reader)->read(buffer);
    CHECK(first);
    CHECK(*first == buffer.size());

    CHECK(object->remove().has_value());
    auto next = (*reader)->read(buffer);
    CHECK(!next);
    CHECK(next.error() == tagimg::io::ByteIoError::Closed);

    auto *local = dynamic_cast<tagimg::cache::ILocalFileObject *>(object.get());
    CHECK(local != nullptr);
    CHECK(!local->local_path().has_value());
    auto reopened = object->open_read();
    CHECK(!reopened);
    CHECK(reopened.error() == CacheError::Closed);
  }
  std::filesystem::remove_all(root);
  return true;
}

bool test_transient_commit_keeps_tmp_until_destroy() {
  const auto root = make_root("transient_commit");
  std::filesystem::path path;
  {
    auto opened =
        ImageCacheStore::open(make_config(root, 0), root.parent_path());
    CHECK(opened);
    auto store = std::move(*opened);
    UnstoredImageCacheSpec spec;
    spec.extension = "img";
    auto created = store.create_transient(spec);
    CHECK(created);
    auto object = std::move(*created);
    auto writer = object->open_write();
    CHECK(writer);
    const std::string payload = "kept";
    auto written = (*writer)->write(std::span<const std::byte>(
        reinterpret_cast<const std::byte *>(payload.data()), payload.size()));
    CHECK(written);
    CHECK((*writer)->finish());
    writer->reset();
    CHECK(object->commit().has_value());

    auto *local = dynamic_cast<tagimg::cache::ILocalFileObject *>(object.get());
    CHECK(local != nullptr);
    auto local_path = local->local_path();
    CHECK(local_path.has_value());
    path = *local_path;
    CHECK(std::filesystem::exists(path));
  }
  CHECK(!std::filesystem::exists(path));
  CHECK(count_files(root, ".part") == 0);
  std::filesystem::remove_all(root);
  return true;
}

bool test_key_helpers() {
  const auto source = tagimg::make_source_cache_key("img-key", "image/jpeg");
  CHECK(source.params.preset == ImageSizePreset::Original);
  CHECK(source.params.extension == "bin");
  CHECK(source.params.content_type == "image/jpeg");

  tagimg::ImageProcessingConfig processing;
  processing.quality = 70;
  processing.speed = 4;
  processing.animated_quality = 30;
  processing.animated_speed = 8;
  const auto variant = tagimg::make_variant_cache_key(
      "img-key", ImageSizePreset::Thumb, processing);
  CHECK(variant.params.preset == ImageSizePreset::Thumb);
  CHECK(variant.params.extension == "avif");
  CHECK(variant.params.content_type == "image/avif");
  CHECK(variant.params.quality == 70);
  CHECK(variant.params.speed == 4);
  CHECK(tagimg::canonical_cache_key(source) !=
        tagimg::canonical_cache_key(variant));
  return true;
}

} // namespace

int main() {
  const bool ok =
      test_miss() && test_write_commit_read() && test_write_state_machine() &&
      test_abort_cleanup() && test_oversize_skip() &&
      test_skip_closes_handle() && test_eviction_priority() &&
      test_last_hit_lru() && test_skip_in_use() && test_self_heal() &&
      test_reconcile() && test_concurrent_same_key() && test_disabled_store() &&
      test_remove_invalidates() && test_remove_pending_write() &&
      test_recreate_after_remove() && test_transient_enabled() &&
      test_transient_disabled() && test_transient_remove_invalidates() &&
      test_transient_commit_keeps_tmp_until_destroy() && test_key_helpers();
  if (!ok || g_failures != 0) {
    std::cerr << "cache smoke failed: " << g_failures << " failure(s)\n";
    return 1;
  }
  std::cout << "cache smoke passed\n";
  return 0;
}
