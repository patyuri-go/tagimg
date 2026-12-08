// 流式下载读流的连接测试：真实 libcurl 对上回环 HTTP 服务端。
//
// 覆盖打开阶段的错误（URL / 连接 / 非 2xx / 空正文）、正常读取与元数据、
// 超过 max_bytes 的中止，以及传输中途 abort() 之后的读取语义。
#include <cstddef>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "io/download_reader.hpp"
#include "io/http_download_reader.hpp"
#include "support/http_test_server.hpp"

namespace {

using tagimg::io::DownloadError;
using tagimg::io::DownloadOptions;
using tagimg::io::IDownloadReader;

TEST(HttpDownloadReader, ReadsBodyAndMetadata) {
  tagimg::test::HttpTestServer server;
  ASSERT_TRUE(server.ok());
  const std::string body = "0123456789abcdef";
  server.enqueue({.status = 200,
                  .headers = {{"Content-Type", "image/png"}},
                  .body = body});

  const auto factory = tagimg::io::make_http_download_reader_factory();
  auto opened = factory->open(server.url("/file.png"));
  ASSERT_TRUE(opened.has_value()) << tagimg::io::to_string(opened.error());

  auto &reader = **opened;
  ASSERT_TRUE(reader.wait_started().has_value())
      << tagimg::io::to_string(reader.wait_started().error());
  EXPECT_EQ(reader.http_status(), 200);
  EXPECT_EQ(reader.content_type(), "image/png");
  ASSERT_TRUE(reader.content_length().has_value());
  EXPECT_EQ(*reader.content_length(), body.size());

  std::string collected;
  std::vector<std::byte> buffer(64);
  for (;;) {
    const auto read = reader.read(buffer);
    ASSERT_TRUE(read.has_value()) << tagimg::io::to_string(read.error());
    if (*read == 0) {
      break;
    }
    collected.append(reinterpret_cast<const char *>(buffer.data()), *read);
  }
  EXPECT_EQ(collected, body);

  // 读完之后仍然是 EOF，不会重复给数据。
  const auto eof = reader.read(buffer);
  ASSERT_TRUE(eof.has_value());
  EXPECT_EQ(*eof, 0);
}

TEST(HttpDownloadReader, ReadsChunkedBody) {
  tagimg::test::HttpTestServer server;
  ASSERT_TRUE(server.ok());
  const std::string body(70'000, 'c');
  server.enqueue({.status = 200, .body = body, .chunked = true});

  const auto factory = tagimg::io::make_http_download_reader_factory();
  auto opened = factory->open(server.url("/chunked"));
  ASSERT_TRUE(opened.has_value());
  auto &reader = **opened;
  ASSERT_TRUE(reader.wait_started().has_value())
      << tagimg::io::to_string(reader.wait_started().error());

  std::string collected;
  std::vector<std::byte> buffer(4096);
  for (;;) {
    const auto read = reader.read(buffer);
    ASSERT_TRUE(read.has_value()) << tagimg::io::to_string(read.error());
    if (*read == 0) {
      break;
    }
    collected.append(reinterpret_cast<const char *>(buffer.data()), *read);
  }
  EXPECT_EQ(collected, body);
}

TEST(HttpDownloadReader, RejectsOversizedBody) {
  tagimg::test::HttpTestServer server;
  ASSERT_TRUE(server.ok());
  server.enqueue({.status = 200, .body = std::string(64, 'x')});

  const auto factory = tagimg::io::make_http_download_reader_factory();
  DownloadOptions options;
  options.max_bytes = 8;
  auto opened = factory->open(server.url("/big"), options);
  ASSERT_TRUE(opened.has_value());
  auto &reader = **opened;
  // 服务端给了 Content-Length，curl 可能在等响应头时就发现超出上限；
  // 也可能先建立连接、等到读正文时才由 on_data 判超限。
  const auto started = reader.wait_started();
  if (!started) {
    EXPECT_EQ(started.error(), tagimg::io::DownloadError::TooLarge);
    return;
  }

  std::size_t total = 0;
  std::vector<std::byte> buffer(32);
  bool failed = false;
  tagimg::io::ByteIoError failure = tagimg::io::ByteIoError::Io;
  for (;;) {
    const auto read = reader.read(buffer);
    if (!read) {
      failed = true;
      failure = read.error();
      break;
    }
    if (*read == 0) {
      break;
    }
    total += *read;
  }
  ASSERT_TRUE(failed);
  EXPECT_EQ(failure, tagimg::io::ByteIoError::TooLarge);
  EXPECT_LE(total, options.max_bytes);
}

TEST(HttpDownloadReader, ReportsHttpErrorStatus) {
  tagimg::test::HttpTestServer server;
  ASSERT_TRUE(server.ok());
  server.enqueue({.status = 404, .body = "missing"});

  const auto factory = tagimg::io::make_http_download_reader_factory();
  auto opened = factory->open(server.url("/missing"));
  ASSERT_TRUE(opened.has_value());
  auto &reader = **opened;
  const auto started = reader.wait_started();
  ASSERT_FALSE(started.has_value());
  EXPECT_EQ(started.error(), DownloadError::HttpError);
  EXPECT_EQ(reader.http_status(), 404);
}

TEST(HttpDownloadReader, RejectsEmptyBody) {
  tagimg::test::HttpTestServer server;
  ASSERT_TRUE(server.ok());
  server.enqueue({.status = 200, .body = ""});

  const auto factory = tagimg::io::make_http_download_reader_factory();
  auto opened = factory->open(server.url("/empty"));
  ASSERT_TRUE(opened.has_value());
  const auto started = (**opened).wait_started();
  ASSERT_FALSE(started.has_value());
  EXPECT_EQ(started.error(), DownloadError::HttpError);
}

TEST(HttpDownloadReader, RejectsInvalidUrl) {
  const auto factory = tagimg::io::make_http_download_reader_factory();
  const auto opened = factory->open("ftp://example.com/file.png");
  ASSERT_FALSE(opened.has_value());
  EXPECT_EQ(opened.error(), DownloadError::InvalidUrl);
}

TEST(HttpDownloadReader, ReportsConnectFailed) {
  const auto factory = tagimg::io::make_http_download_reader_factory();
  DownloadOptions options;
  options.connect_timeout = std::chrono::seconds(2);
  auto opened = factory->open("http://127.0.0.1:1/file.png", options);
  if (opened.has_value()) {
    // 连接建立阶段才失败时由 wait_started() 报告。
    const auto started = (**opened).wait_started();
    ASSERT_FALSE(started.has_value());
    EXPECT_TRUE(started.error() == DownloadError::ConnectFailed ||
                started.error() == DownloadError::Timeout);
    return;
  }
  EXPECT_TRUE(opened.error() == DownloadError::ConnectFailed ||
              opened.error() == DownloadError::Timeout);
}

TEST(HttpDownloadReader, AbortMidTransferReportsAborted) {
  tagimg::test::HttpTestServer server;
  ASSERT_TRUE(server.ok());
  // 响应头立刻发出，正文延迟：wait_started() 返回后正文还没开始，
  // 此时 abort() 一定发生在传输中途。
  server.enqueue({.status = 200,
                  .headers = {{"Content-Type", "image/png"}},
                  .body = std::string(1024, 'b'),
                  .delay_before_body = std::chrono::milliseconds(500)});

  const auto factory = tagimg::io::make_http_download_reader_factory();
  auto opened = factory->open(server.url("/slow"));
  ASSERT_TRUE(opened.has_value());
  IDownloadReader &reader = **opened;
  ASSERT_TRUE(reader.wait_started().has_value())
      << tagimg::io::to_string(reader.wait_started().error());
  reader.abort();

  std::vector<std::byte> buffer(64);
  bool failed = false;
  tagimg::io::ByteIoError failure = tagimg::io::ByteIoError::Io;
  for (;;) {
    const auto read = reader.read(buffer);
    if (!read) {
      failed = true;
      failure = read.error();
      break;
    }
    if (*read == 0) {
      break;
    }
  }
  ASSERT_TRUE(failed);
  EXPECT_EQ(failure, tagimg::io::ByteIoError::Aborted);
}

} // namespace