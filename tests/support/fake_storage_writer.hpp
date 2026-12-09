#pragma once

#include <cstddef>
#include <cstdio>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "common/result.hpp"
#include "domain/types.hpp"
#include "io/byte_io.hpp"
#include "storage/storage_writer.hpp"

namespace tagimg::test {

// 存储写入链路的脚本化替身。
//
// 一次上传在 fake 里对应一条 FakeUploadRecord：记录收到的完整字节、
// 是否 finish、是否 wait() 成功（commit）以及回填的 entity_id。
// 工厂额外记录 create()/wait() 调用次数和 commit 顺序；所有状态都用
// mutex 保护，因为上传与 commit 在 manager 的后台池线程执行。
struct FakeStorageScript {
  static constexpr std::size_t npos = std::numeric_limits<std::size_t>::max();

  // create() 直接失败，不产生 FakeStorageWriter。
  bool fail_create = false;
  // open_write() 失败。
  bool fail_open_write = false;
  // 任意一次 write() 失败；返回该错误。
  std::optional<io::ByteIoError> fail_write;
  // finish() 失败；返回该错误。
  std::optional<io::ByteIoError> fail_finish;
  // 该 writer 的 wait() 失败。
  bool fail_wait = false;
  // 全局第 fail_wait_index 次 wait() 失败（从 0 开始，npos 表示不启用）。
  std::size_t fail_wait_index = npos;
  // 该 writer 成功 commit 时使用的 entity_id；不设置时自动生成。
  std::optional<domain::EntityId> entity_id;
};

// 单次上传的快照。data 是最终收到的完整字节。
struct FakeUploadRecord {
  std::size_t index = 0;
  std::string data;
  bool opened = false;
  bool finished = false;
  bool committed = false;
  std::optional<domain::EntityId> entity_id;
};

struct FakeStorageState {
  mutable std::mutex mutex;
  FakeStorageScript default_script;
  std::deque<FakeStorageScript> scripts;
  std::vector<domain::EntityId> entity_ids;
  std::vector<std::shared_ptr<FakeUploadRecord>> records;
  std::vector<domain::EntityId> commit_order;
  std::size_t create_calls = 0;
  std::size_t wait_calls = 0;
};

class FakeByteWriter final : public io::IByteWriter {
public:
  FakeByteWriter(std::shared_ptr<FakeStorageState> state,
                 std::shared_ptr<FakeUploadRecord> record,
                 FakeStorageScript script)
      : state_(std::move(state)), record_(std::move(record)),
        script_(std::move(script)) {
  }

  [[nodiscard]] Result<std::size_t, io::ByteIoError>
  write(std::span<const std::byte> buffer) override {
    if (buffer.empty()) {
      return 0;
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (script_.fail_write) {
      return *script_.fail_write;
    }
    record_->data.append(reinterpret_cast<const char *>(buffer.data()),
                         buffer.size());
    return buffer.size();
  }

  [[nodiscard]] Result<void, io::ByteIoError> finish() override {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (finished_) {
      return Result<void, io::ByteIoError>::ok();
    }
    if (script_.fail_finish) {
      return *script_.fail_finish;
    }
    finished_ = true;
    record_->finished = true;
    return Result<void, io::ByteIoError>::ok();
  }

private:
  std::shared_ptr<FakeStorageState> state_;
  std::shared_ptr<FakeUploadRecord> record_;
  FakeStorageScript script_;
  bool finished_ = false;
};

class FakeStorageWriter final : public storage::IStorageWriter {
public:
  FakeStorageWriter(std::shared_ptr<FakeStorageState> state,
                    std::shared_ptr<FakeUploadRecord> record,
                    FakeStorageScript script)
      : state_(std::move(state)), record_(std::move(record)),
        script_(std::move(script)) {
  }

  [[nodiscard]] Result<std::unique_ptr<io::IByteWriter>,
                       storage::StorageWriteError>
  open_write() override {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (script_.fail_open_write) {
      return storage::StorageWriteError::ConnectFailed;
    }
    record_->opened = true;
    return std::unique_ptr<io::IByteWriter>(
        new FakeByteWriter(state_, record_, script_));
  }

  [[nodiscard]] Result<domain::EntityId, storage::StorageWriteError>
  wait() override {
    std::lock_guard<std::mutex> lock(state_->mutex);
    const std::size_t ordinal = state_->wait_calls;
    ++state_->wait_calls;
    if (script_.fail_wait || ordinal == script_.fail_wait_index) {
      return storage::StorageWriteError::Timeout;
    }
    if (record_->committed && record_->entity_id) {
      return *record_->entity_id;
    }

    const auto generated = [this]() -> domain::EntityId {
      if (script_.entity_id) {
        return *script_.entity_id;
      }
      if (record_->index < state_->entity_ids.size()) {
        return state_->entity_ids[record_->index];
      }
      char buffer[48] = {};
      std::snprintf(buffer, sizeof(buffer), "00000000-0000-4000-8000-%012zx",
                    record_->index + 1);
      return domain::EntityId{std::string(buffer)};
    }();

    record_->committed = true;
    record_->entity_id = generated;
    state_->commit_order.push_back(generated);
    return generated;
  }

private:
  std::shared_ptr<FakeStorageState> state_;
  std::shared_ptr<FakeUploadRecord> record_;
  FakeStorageScript script_;
};

class FakeStorageWriterFactory final : public storage::IStorageWriterFactory {
public:
  static constexpr std::size_t npos = FakeStorageScript::npos;

  FakeStorageWriterFactory() : state_(std::make_shared<FakeStorageState>()) {
  }

  // 设置所有后续 create() 的默认脚本。
  void set_script(FakeStorageScript script) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->default_script = std::move(script);
  }

  // 为下一次 create() 单独排队脚本；队列非空时优先于默认脚本。
  void push_script(FakeStorageScript script) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->scripts.push_back(std::move(script));
  }

  // 按 writer 创建顺序指定 commit 返回的 entity_id。
  void set_entity_ids(std::vector<domain::EntityId> ids) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->entity_ids = std::move(ids);
  }

  [[nodiscard]] Result<std::unique_ptr<storage::IStorageWriter>,
                       storage::StorageWriteError>
  create() override {
    std::lock_guard<std::mutex> lock(state_->mutex);
    const std::size_t index = state_->records.size();
    ++state_->create_calls;

    FakeStorageScript script = state_->default_script;
    if (!state_->scripts.empty()) {
      script = std::move(state_->scripts.front());
      state_->scripts.pop_front();
    }
    if (script.fail_create) {
      return storage::StorageWriteError::Unavailable;
    }

    auto record = std::make_shared<FakeUploadRecord>();
    record->index = index;
    state_->records.push_back(record);
    return std::unique_ptr<storage::IStorageWriter>(
        new FakeStorageWriter(state_, std::move(record), std::move(script)));
  }

  [[nodiscard]] std::vector<FakeUploadRecord> uploads() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    std::vector<FakeUploadRecord> result;
    result.reserve(state_->records.size());
    for (const auto &record : state_->records) {
      result.push_back(*record);
    }
    return result;
  }

  [[nodiscard]] std::vector<domain::EntityId> commit_order() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->commit_order;
  }

  [[nodiscard]] std::size_t create_calls() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->create_calls;
  }

  [[nodiscard]] std::size_t wait_calls() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->wait_calls;
  }

private:
  std::shared_ptr<FakeStorageState> state_;
};

} // namespace tagimg::test
