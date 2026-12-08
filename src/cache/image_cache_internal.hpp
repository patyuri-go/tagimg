#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

#include <soci/soci.h>

#include "cache/cache_object.hpp"
#include "cache/image_cache_key.hpp"
#include "common/result.hpp"

namespace tagimg::cache_detail {

struct EntryRow {
  std::string cache_key;
  std::string file_path;
  std::uint64_t size_bytes = 0;
  std::string content_type;
};

// 缓存仓库的共享状态。读写对象可能比 ImageCacheStore 活得更久，所以
// 对象里保存 shared_ptr。
//
// 一把 mutex 同时保护数据库会话、使用计数和对象状态：图片缓存的所有
// 操作都很短，串行化换来的简单性比并发收益更重要。
struct SharedState {
  std::filesystem::path root;
  std::uint64_t max_bytes = 0;
  // false 时：find 永远 miss，create 返回 Closed，SQLite 不允许访问。
  bool enabled = true;
  soci::session sql;
  std::mutex mutex;
  std::unordered_map<std::string, int> readers;
  std::unordered_map<std::string, int> writers;
  // 每个 key 一个「已失效」标志，同 key 的所有句柄和在途流共享。
  std::unordered_map<std::string, std::shared_ptr<std::atomic<bool>>> closed;
  std::uint64_t total_bytes = 0;
};

// 一个缓存对象的核心状态，句柄和它派生出的读写流共享这份状态。
//
// 句柄销毁后流仍能继续工作，因此由 shared_ptr 管理；临时文件、数据库
// 使用计数等清理也放在这里，最后一个引用释放时才收尾。
struct ObjectImpl {
  std::shared_ptr<SharedState> state;
  ImageCacheKey key;
  std::string canonical_key;
  std::string hash;
  std::string extension;
  cache::CacheMetadata metadata;

  std::uint64_t size_bytes = 0;
  std::filesystem::path final_path;
  std::filesystem::path temporary_path;

  // 未入库对象：commit() 只固化内容，文件始终留在 temporary_path，
  // 最后一个引用释放时删除。
  bool transient = false;
  // find() 得到的只读句柄。
  bool from_find = false;
  // create() 得到的写句柄；写引用由句柄持有，commit() 或析构时归还。
  bool writer = false;
  bool writer_released = false;
  // 句柄自身持有的读引用（find 命中时登记，析构时归还）。
  bool reader = false;
  bool reader_released = false;
  // 有写流正在写（同一对象最多一个）。
  bool write_in_progress = false;
  // 字节已 finish，可以 open_read()；commit() 之后对其它句柄可见。
  bool readable = false;
  bool finished = false;
  bool committed = false;
  bool removed = false;

  // 同 key 的所有句柄与在途流共享的「已失效」标志。
  std::shared_ptr<std::atomic<bool>> closed_flag;

  ~ObjectImpl();
};

[[nodiscard]] std::int64_t now_millis() noexcept;

// 以下两个 acquire 要求调用方已经持有 state.mutex。
void acquire_reader_locked(SharedState &state, const std::string &key);
void acquire_writer_locked(SharedState &state, const std::string &key);

// 自带加锁，可在任意位置调用。
void release_use(SharedState &state, const std::string &key,
                 bool reader) noexcept;

// 要求调用方已经持有 state.mutex。
void release_use_locked(SharedState &state, const std::string &key,
                        bool reader) noexcept;

[[nodiscard]] bool is_in_use_locked(const SharedState &state,
                                    const std::string &key) noexcept;

// 取该 key 的失效标志，没有就创建。要求调用方持有 state.mutex。
[[nodiscard]] std::shared_ptr<std::atomic<bool>>
closed_flag_locked(SharedState &state, const std::string &key);

// 在缓存根目录下生成正式文件相对路径：<hash前2位>/<hash>.<ext>。
[[nodiscard]] std::string relative_cache_path(std::string_view hash,
                                              std::string_view extension);

// 把已写完的临时文件搬入正式位置并更新索引，必要时淘汰。
[[nodiscard]] Result<cache::CacheCommit, cache::CacheError>
commit_entry(const std::shared_ptr<SharedState> &state,
             const std::string &canonical_key, const std::string &hash,
             const std::string &extension, std::string content_type,
             int priority, const std::filesystem::path &temporary_path,
             std::uint64_t size_bytes);

// 读路径发现文件缺失 / 大小不符时删除索引行。要求调用方持有 mutex。
void self_heal_locked(SharedState &state, const std::string &canonical_key,
                      const std::string &relative_path,
                      std::uint64_t size_bytes) noexcept;

} // namespace tagimg::cache_detail
