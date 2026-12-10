#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "common/config.hpp"
#include "support/temp_dir.hpp"

namespace tagimg {
namespace {

constexpr std::string_view kBaseConfig = R"json({
  "database": {
    "host": "localhost",
    "port": 5432,
    "user": "user",
    "password": "pass",
    "image_dbname": "tagimg"
  },
  "storage": {
    "host": "localhost",
    "port": 5666
  },
  "ai": {
    "wd14_threshold": 0.35
  }
})json";

std::filesystem::path write_config(const test::TempDir &dir,
                                   std::string_view contents) {
  const auto path = dir / "config.json";
  std::ofstream output(path, std::ios::binary);
  output << contents;
  output.close();
  return path;
}

std::string config_with_upload(std::string_view upload) {
  std::string text(kBaseConfig);
  text.pop_back();
  text += R"(,
  "upload": )";
  text += upload;
  text += "\n}";
  return text;
}

TEST(ConfigTest, UploadDefaultsWhenSectionMissing) {
  test::TempDir dir("config_upload_defaults");
  const auto config = load_config(write_config(dir, kBaseConfig));

  ASSERT_TRUE(config);
  EXPECT_EQ(config->upload.receive_stream_threads, 4U);
  EXPECT_EQ(config->upload.ingest_task_threads, 2U);
  EXPECT_EQ(config->upload.max_active_tasks, 64U);
  EXPECT_EQ(config->upload.completed_task_limit, 1024U);
  EXPECT_EQ(config->upload.max_image_bytes, 32U * 1024U * 1024U);
}

TEST(ConfigTest, ParsesUploadSection) {
  test::TempDir dir("config_upload_values");
  const auto config = load_config(write_config(dir, config_with_upload(R"({
        "receive_stream_threads": 8,
        "ingest_task_threads": 3,
        "max_active_tasks": 128,
        "completed_task_limit": 2048,
        "max_image_bytes": 1048576
      })")));

  ASSERT_TRUE(config);
  EXPECT_EQ(config->upload.receive_stream_threads, 8U);
  EXPECT_EQ(config->upload.ingest_task_threads, 3U);
  EXPECT_EQ(config->upload.max_active_tasks, 128U);
  EXPECT_EQ(config->upload.completed_task_limit, 2048U);
  EXPECT_EQ(config->upload.max_image_bytes, 1048576U);
}

TEST(ConfigTest, RejectsInvalidUploadSection) {
  const auto check = [](std::string_view upload) {
    SCOPED_TRACE(std::string(upload));
    test::TempDir dir("config_upload_invalid");
    const auto config =
        load_config(write_config(dir, config_with_upload(upload)));

    ASSERT_FALSE(config);
    EXPECT_EQ(config.error(), ConfigError::InvalidField);
  };

  check("[]");
  check(R"({"receive_stream_threads": 0})");
  check(R"({"ingest_task_threads": 65})");
  check(R"({"max_active_tasks": "64"})");
  check(R"({"completed_task_limit": 1.5})");
  check(R"({"max_image_bytes": 0})");
}

} // namespace
} // namespace tagimg