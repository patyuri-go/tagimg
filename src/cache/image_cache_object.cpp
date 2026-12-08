#include "cache/image_cache_object.hpp"

#include "cache/image_cache_internal.hpp"

#include <fstream>
#include <span>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <unistd.h>

namespace tagimg::cache_detail {
namespace {

bool fsync_file(const std::filesystem::path &path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  const int result = ::fsync(fd);
  ::close(fd);
  return result == 0;
}

} // namespace

// 读流：持有自己的 ifstream；remove() / 丢弃后下一次 read() 返回 Closed。
class FileReader final : public io::IByteReader {
public:
  FileReader(std::shared_ptr<ObjectImpl> impl,
             std::unique_ptr<std::ifstream> input)
      : impl_(std::move(impl)), input_(std::move(input)) {
  }

  ~FileReader() override {
    if (!released_.exchange(true)) {
      release_use(*impl_->state, impl_->canonical_key, true);
    }
  }

  [[nodiscard]] Result<std::size_t, io::ByteIoError>
  read(std::span<std::byte> buffer) override {
    if (buffer.empty()) {
      return 0;
    }
    if (aborted_.load() || is_closed()) {
      return io::ByteIoError::Closed;
    }
    input_->read(reinterpret_cast<char *>(buffer.data()),
                 static_cast<std::streamsize>(buffer.size()));
    const auto got = input_->gcount();
    if (got > 0) {
      return static_cast<std::size_t>(got);
    }
    if (input_->bad()) {
      return io::ByteIoError::Io;
    }
    return 0;
  }

  void abort() noexcept override {
    aborted_.store(true);
  }

private:
  [[nodiscard]] bool is_closed() const noexcept {
    return impl_->closed_flag && impl_->closed_flag->load();
  }

  std::shared_ptr<ObjectImpl> impl_;
  std::unique_ptr<std::ifstream> input_;
  std::atomic<bool> aborted_{false};
  std::atomic<bool> released_{false};
};

// 写流：第一次 write() 时才真正打开临时文件；finish() 落盘并交给句柄。
class FileWriter final : public io::IByteWriter {
public:
  explicit FileWriter(std::shared_ptr<ObjectImpl> impl)
      : impl_(std::move(impl)) {
  }

  ~FileWriter() override {
    discard();
  }

  [[nodiscard]] Result<std::size_t, io::ByteIoError>
  write(std::span<const std::byte> buffer) override {
    if (buffer.empty()) {
      return 0;
    }
    if (finished_) {
      return io::ByteIoError::InvalidArgument;
    }
    if (is_closed()) {
      return io::ByteIoError::Closed;
    }
    if (!output_) {
      output_ = std::make_unique<std::ofstream>(
          impl_->temporary_path, std::ios::binary | std::ios::trunc);
      if (!*output_) {
        return io::ByteIoError::Io;
      }
    }
    output_->write(reinterpret_cast<const char *>(buffer.data()),
                   static_cast<std::streamsize>(buffer.size()));
    if (!*output_) {
      return io::ByteIoError::Io;
    }
    return buffer.size();
  }

  [[nodiscard]] Result<void, io::ByteIoError> finish() override {
    if (finished_) {
      return {};
    }
    if (is_closed()) {
      return io::ByteIoError::Closed;
    }
    if (output_) {
      output_->flush();
      if (!output_->good()) {
        fail();
        return io::ByteIoError::Io;
      }
      output_->close();
      if (output_->fail()) {
        fail();
        return io::ByteIoError::Io;
      }
      output_.reset();
    } else {
      // 一个字节都没写：仍要落一个空文件，后续 open_read() 才有内容可读。
      std::ofstream empty(impl_->temporary_path,
                          std::ios::binary | std::ios::trunc);
      if (!empty) {
        fail();
        return io::ByteIoError::Io;
      }
    }
    if (!fsync_file(impl_->temporary_path)) {
      fail();
      return io::ByteIoError::Io;
    }
    std::error_code error;
    const auto size = std::filesystem::file_size(impl_->temporary_path, error);
    if (error) {
      fail();
      return io::ByteIoError::Io;
    }

    finished_ = true;
    std::lock_guard<std::mutex> lock(impl_->state->mutex);
    impl_->write_in_progress = false;
    impl_->finished = true;
    impl_->readable = true;
    impl_->size_bytes = static_cast<std::uint64_t>(size);
    return {};
  }

private:
  [[nodiscard]] bool is_closed() const noexcept {
    return impl_->closed_flag && impl_->closed_flag->load();
  }

  // 失败或放弃：关闭并删除临时文件，把对象恢复到「未写过」状态。
  void fail() {
    if (output_) {
      output_->close();
      output_.reset();
    }
    std::error_code error;
    std::filesystem::remove(impl_->temporary_path, error);
    finished_ = true;
    std::lock_guard<std::mutex> lock(impl_->state->mutex);
    impl_->write_in_progress = false;
    impl_->finished = false;
    impl_->readable = false;
    impl_->size_bytes = 0;
  }

  void discard() {
    if (!finished_) {
      fail();
    }
  }

  std::shared_ptr<ObjectImpl> impl_;
  std::unique_ptr<std::ofstream> output_;
  bool finished_ = false;
};

ObjectImpl::~ObjectImpl() {
  if (!temporary_path.empty() && (transient || (writer && !committed))) {
    std::error_code error;
    std::filesystem::remove(temporary_path, error);
  }
  if (writer && !writer_released && state) {
    release_use(*state, canonical_key, false);
    writer_released = true;
  }
  if (reader && !reader_released && state) {
    release_use(*state, canonical_key, true);
    reader_released = true;
  }
}

} // namespace tagimg::cache_detail

namespace tagimg::cache {

StoredImageCacheObject::StoredImageCacheObject(
    std::shared_ptr<cache_detail::ObjectImpl> impl)
    : impl_(std::move(impl)) {
}

StoredImageCacheObject::~StoredImageCacheObject() = default;

Result<std::unique_ptr<io::IByteReader>, CacheError>
StoredImageCacheObject::open_read() {
  if (!impl_) {
    return CacheError::Closed;
  }
  auto &impl = *impl_;
  std::lock_guard<std::mutex> lock(impl.state->mutex);
  if (impl.removed || (impl.closed_flag && impl.closed_flag->load())) {
    return CacheError::Closed;
  }
  if (!impl.readable) {
    return CacheError::NotFound;
  }

  const auto &path = (impl.transient || !impl.committed) ? impl.temporary_path
                                                         : impl.final_path;
  auto input = std::make_unique<std::ifstream>(path, std::ios::binary);
  if (!*input) {
    // 文件被淘汰或删除：按未命中处理，下一次 find 会自愈索引。
    return CacheError::NotFound;
  }
  cache_detail::acquire_reader_locked(*impl.state, impl.canonical_key);
  return std::unique_ptr<io::IByteReader>(
      new cache_detail::FileReader(impl_, std::move(input)));
}

Result<std::unique_ptr<io::IByteWriter>, CacheError>
StoredImageCacheObject::open_write() {
  if (!impl_) {
    return CacheError::Closed;
  }
  auto &impl = *impl_;
  std::lock_guard<std::mutex> lock(impl.state->mutex);
  if (impl.removed || (impl.closed_flag && impl.closed_flag->load())) {
    return CacheError::Closed;
  }
  if (!impl.writer || impl.finished || impl.write_in_progress) {
    return CacheError::InvalidArgument;
  }
  impl.write_in_progress = true;
  return std::unique_ptr<io::IByteWriter>(new cache_detail::FileWriter(impl_));
}

Result<CacheCommit, CacheError> StoredImageCacheObject::commit() {
  if (!impl_) {
    return CacheError::Closed;
  }
  auto &impl = *impl_;

  std::string content_type;
  int priority = 0;
  std::uint64_t size = 0;
  {
    std::lock_guard<std::mutex> lock(impl.state->mutex);
    if (impl.committed) {
      return CacheCommit::Committed;
    }
    if (impl.removed || (impl.closed_flag && impl.closed_flag->load())) {
      return CacheError::Closed;
    }
    if (!impl.writer || !impl.finished) {
      return CacheError::InvalidArgument;
    }
    if (impl.transient) {
      // 未入库对象只固化内容：不写索引、不 rename，文件留在 tmp 到析构。
      impl.committed = true;
      impl.readable = true;
      if (impl.writer && !impl.writer_released) {
        cache_detail::release_use_locked(*impl.state, impl.canonical_key,
                                         false);
        impl.writer_released = true;
      }
      return CacheCommit::Committed;
    }
    content_type = impl.metadata.content_type;
    priority = preset_priority(impl.key.params.preset);
    size = impl.size_bytes;
  }

  if (content_type.empty()) {
    content_type = std::string(infer_content_type(impl.extension));
  }

  if (!impl.state->enabled) {
    std::error_code error;
    std::filesystem::remove(impl.temporary_path, error);
    std::lock_guard<std::mutex> lock(impl.state->mutex);
    if (impl.closed_flag) {
      impl.closed_flag->store(true);
    }
    impl.readable = false;
    return CacheError::Closed;
  }

  auto result = cache_detail::commit_entry(
      impl.state, impl.canonical_key, impl.hash, impl.extension,
      std::move(content_type), priority, impl.temporary_path, size);
  if (result.has_error()) {
    return result.error();
  }

  std::lock_guard<std::mutex> lock(impl.state->mutex);
  if (result.value() == CacheCommit::SkippedOverLimit) {
    std::error_code error;
    std::filesystem::remove(impl.temporary_path, error);
    if (impl.closed_flag) {
      impl.closed_flag->store(true);
    }
    impl.readable = false;
    return CacheCommit::SkippedOverLimit;
  }

  impl.committed = true;
  impl.readable = true;
  impl.size_bytes = size;
  impl.final_path = impl.state->root / cache_detail::relative_cache_path(
                                           impl.hash, impl.extension);
  if (impl.writer && !impl.writer_released) {
    cache_detail::release_use_locked(*impl.state, impl.canonical_key, false);
    impl.writer_released = true;
  }
  return CacheCommit::Committed;
}

Result<void, CacheError>
StoredImageCacheObject::set_metadata(CacheMetadata metadata) {
  if (!impl_) {
    return CacheError::Closed;
  }
  auto &impl = *impl_;
  std::lock_guard<std::mutex> lock(impl.state->mutex);
  if (impl.removed || (impl.closed_flag && impl.closed_flag->load())) {
    return CacheError::Closed;
  }
  if (impl.committed) {
    return CacheError::InvalidArgument;
  }
  impl.metadata = std::move(metadata);
  return {};
}

Result<CacheMetadata, CacheError> StoredImageCacheObject::metadata() const {
  if (!impl_) {
    return CacheError::Closed;
  }
  auto &impl = *impl_;
  std::lock_guard<std::mutex> lock(impl.state->mutex);
  if (impl.removed || (impl.closed_flag && impl.closed_flag->load())) {
    return CacheError::Closed;
  }
  return impl.metadata;
}

std::uint64_t StoredImageCacheObject::size() const noexcept {
  if (!impl_) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(impl_->state->mutex);
  return impl_->size_bytes;
}

Result<void, CacheError> StoredImageCacheObject::remove() {
  if (!impl_) {
    return {};
  }
  auto &impl = *impl_;

  // 先让同 key 的所有在途流转为失效，再删文件和索引行。
  std::string temporary;
  bool has_file = false;
  {
    std::lock_guard<std::mutex> lock(impl.state->mutex);
    if (impl.removed) {
      return {};
    }
    impl.removed = true;
    impl.readable = false;
    temporary = impl.temporary_path;
    has_file = impl.finished || impl.committed;
    if (impl.closed_flag) {
      impl.closed_flag->store(true);
    }
    if (impl.writer && !impl.writer_released) {
      cache_detail::release_use_locked(*impl.state, impl.canonical_key, false);
      impl.writer_released = true;
    }
  }

  std::error_code error;
  std::filesystem::remove(temporary, error);
  if (impl.transient) {
    return {};
  }
  if (!has_file) {
    return {};
  }

  auto state = impl.state;
  std::lock_guard<std::mutex> lock(state->mutex);
  std::string relative;
  std::uint64_t stored_size = 0;
  try {
    soci::rowset<soci::row> rows =
        (state->sql.prepare
             << "SELECT file_path, size_bytes FROM image_cache WHERE "
                "cache_key = :key",
         soci::use(impl.canonical_key));
    auto it = rows.begin();
    if (it == rows.end()) {
      return {};
    }
    relative = (*it).get<std::string>(0);
    stored_size = static_cast<std::uint64_t>((*it).get<long long>(1));
    state->sql << "DELETE FROM image_cache WHERE cache_key = :key",
        soci::use(impl.canonical_key);
  } catch (const std::exception &) {
    return CacheError::Io;
  }
  if (state->total_bytes >= stored_size) {
    state->total_bytes -= stored_size;
  } else {
    state->total_bytes = 0;
  }
  std::filesystem::remove(state->root / relative, error);
  return {};
}

std::optional<std::filesystem::path>
StoredImageCacheObject::local_path() const {
  if (!impl_) {
    return std::nullopt;
  }
  auto &impl = *impl_;
  std::lock_guard<std::mutex> lock(impl.state->mutex);
  if (impl.removed || (impl.closed_flag && impl.closed_flag->load()) ||
      !impl.readable) {
    return std::nullopt;
  }
  if (impl.transient || !impl.committed) {
    return impl.temporary_path;
  }
  return impl.final_path;
}

} // namespace tagimg::cache
