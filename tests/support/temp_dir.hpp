#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

#include <unistd.h>

namespace tagimg::test {

// 每个用例独立的临时目录；析构时递归删除。
//
// 目录名带进程号与自增序号，并行跑用例也不会互相覆盖。
class TempDir {
public:
  explicit TempDir(std::string_view name) {
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    path_ = std::filesystem::temp_directory_path() /
            ("tagimg_test_" + std::string(name) + "_" +
             std::to_string(::getpid()) + "_" + std::to_string(stamp) + "_" +
             std::to_string(counter().fetch_add(1)));
    std::error_code error;
    std::filesystem::create_directories(path_, error);
  }

  ~TempDir() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  TempDir(const TempDir &) = delete;
  TempDir &operator=(const TempDir &) = delete;

  [[nodiscard]] const std::filesystem::path &path() const noexcept {
    return path_;
  }

  [[nodiscard]] std::filesystem::path operator/(std::string_view name) const {
    return path_ / name;
  }

private:
  static std::atomic<std::uint64_t> &counter() {
    static std::atomic<std::uint64_t> value{0};
    return value;
  }

  std::filesystem::path path_;
};

} // namespace tagimg::test