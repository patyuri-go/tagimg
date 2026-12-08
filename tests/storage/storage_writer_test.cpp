#include "storage/storage_writer.hpp"

#include <array>
#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "io/byte_io.hpp"
#include "support/http_test_server.hpp"

namespace {

using tagimg::io::ByteIoError;
using tagimg::storage::StorageWriteError;
using tagimg::storage::StorageWriterConfig;
using tagimg::test::HttpTestServer;

constexpr std::string_view kStorageId =
    "00000000-0000-0000-0000-0000000000aa";
constexpr std::string_view kEntityId =
    "11111111-1111-4111-8111-111111111111";

StorageWriterConfig make_config(const HttpTestServer &server) {
  StorageWriterConfig config;
  config.base_url = server.base_url();
  config.storage_id = std::string(kStorageId);
  config.connect_timeout_seconds = 2;
  config.total_timeout_seconds = 5;
  config.max_upload_bytes = 4 * 1024 * 1024;
  config.max_response_bytes = 1024 * 1024;
  return config;
}

void enqueue_json(HttpTestServer &server, int status,
                  const nlohmann::json &body) {
  server.enqueue({.status = status,
                  .headers = {{"Content-Type", "application/json"}},
                  .body = body.dump()});
}

void enqueue_raw(HttpTestServer &server, int status, std::string body) {
  server.enqueue({.status = status,
                  .headers = {{"Content-Type", "application/json"}},
                  .body = std::move(body)});
}

void enqueue_create(HttpTestServer &server, std::string upload_url = "/upload/1",
                    std::string commit_url = "/commit/1",
                    std::size_t max_upload_bytes = 1024) {
  enqueue_json(server, 201,
               {{"upload_url", std::move(upload_url)},
                {"commit_url", std::move(commit_url)},
                {"max_upload_bytes", max_upload_bytes}});
}

std::span<const std::byte> as_bytes(std::string_view text) {
  return {reinterpret_cast<const std::byte *>(text.data()), text.size()};
}

struct OpenedWriter {
  std::unique_ptr<tagimg::storage::IStorageWriter> session;
  std::unique_ptr<tagimg::io::IByteWriter> writer;
};

OpenedWriter open_writer(const HttpTestServer &server) {
  auto factory =
      tagimg::storage::make_storage_writer_factory(make_config(server));
  OpenedWriter result;
  if (factory == nullptr) {
    return result;
  }
  auto session = factory->create();
  if (!session) {
    return result;
  }
  result.session = std::move(*session);
  auto opened = result.session->open_write();
  if (!opened) {
    return result;
  }
  result.writer = std::move(*opened);
  return result;
}

} // namespace

TEST(StorageWriter, CreatesUploadsAndCommits) {
  HttpTestServer server;
  ASSERT_TRUE(server.ok());
  enqueue_create(server);
  server.enqueue({.status = 200});
  enqueue_json(server, 200, {{"entity_id", kEntityId}});

  OpenedWriter opened = open_writer(server);
  ASSERT_NE(opened.session, nullptr);
  ASSERT_NE(opened.writer, nullptr);

  auto first = opened.writer->write(as_bytes("hello"));
  ASSERT_TRUE(first);
  EXPECT_EQ(*first, 5U);
  auto second = opened.writer->write(as_bytes(" world"));
  ASSERT_TRUE(second);
  EXPECT_EQ(*second, 6U);

  auto finished = opened.writer->finish();
  ASSERT_TRUE(finished) << tagimg::io::to_string(finished.error());

  auto entity = opened.session->wait();
  ASSERT_TRUE(entity);
  EXPECT_EQ(entity->value, kEntityId);

  const auto requests = server.requests();
  ASSERT_EQ(requests.size(), 3U);
  EXPECT_EQ(requests[0].method, "POST");
  EXPECT_EQ(requests[0].target,
            "/api/storages/" + std::string(kStorageId) + "/uploads");
  EXPECT_TRUE(requests[0].body.empty());
  EXPECT_EQ(requests[1].method, "PUT");
  EXPECT_EQ(requests[1].target, "/upload/1");
  EXPECT_EQ(requests[1].content_type, "application/octet-stream");
  EXPECT_EQ(requests[1].body, "hello world");
  EXPECT_TRUE(requests[1].chunked);
  EXPECT_EQ(requests[2].method, "POST");
  EXPECT_EQ(requests[2].target, "/commit/1");
}

TEST(StorageWriter, MapsCreateHttpStatus) {
  struct Case {
    int status;
    StorageWriteError error;
  };
  const std::array<Case, 12> cases = {{
      {400, StorageWriteError::InvalidArgument},
      {404, StorageWriteError::InvalidArgument},
      {422, StorageWriteError::InvalidArgument},
      {409, StorageWriteError::Conflict},
      {413, StorageWriteError::TooLarge},
      {415, StorageWriteError::UnsupportedMedia},
      {401, StorageWriteError::Unavailable},
      {403, StorageWriteError::Unavailable},
      {429, StorageWriteError::Unavailable},
      {500, StorageWriteError::Unavailable},
      {503, StorageWriteError::Unavailable},
      {418, StorageWriteError::ResponseInvalid},
  }};

  for (const Case &item : cases) {
    SCOPED_TRACE(item.status);
    HttpTestServer server;
    ASSERT_TRUE(server.ok());
    server.enqueue({.status = item.status,
                    .headers = {{"Content-Type", "text/plain"}},
                    .body = "error"});

    auto factory =
        tagimg::storage::make_storage_writer_factory(make_config(server));
    ASSERT_NE(factory, nullptr);
    auto session = factory->create();
    ASSERT_TRUE(session);

    auto opened = (*session)->open_write();
    ASSERT_FALSE(opened);
    EXPECT_EQ(opened.error(), item.error);
  }
}

TEST(StorageWriter, RejectsMalformedCreateResponse) {
  const std::array<std::string, 5> bodies = {
      "not json",
      R"({"upload_url":"/upload","commit_url":"/commit"})",
      R"({"upload_url":"","commit_url":"/commit","max_upload_bytes":10})",
      R"({"upload_url":"/upload","commit_url":"/commit","max_upload_bytes":0})",
      R"({"upload_url":"/upload","commit_url":"/commit","max_upload_bytes":"ten"})",
  };

  for (const std::string &body : bodies) {
    SCOPED_TRACE(body);
    HttpTestServer server;
    ASSERT_TRUE(server.ok());
    enqueue_raw(server, 200, body);

    auto factory =
        tagimg::storage::make_storage_writer_factory(make_config(server));
    ASSERT_NE(factory, nullptr);
    auto session = factory->create();
    ASSERT_TRUE(session);

    auto opened = (*session)->open_write();
    ASSERT_FALSE(opened);
    EXPECT_EQ(opened.error(), StorageWriteError::ResponseInvalid);
  }
}

TEST(StorageWriter, RejectsWriteAfterFinish) {
  HttpTestServer server;
  ASSERT_TRUE(server.ok());
  enqueue_create(server);
  server.enqueue({.status = 200});
  enqueue_json(server, 200, {{"entity_id", kEntityId}});

  OpenedWriter opened = open_writer(server);
  ASSERT_NE(opened.writer, nullptr);
  EXPECT_TRUE(opened.writer->write(as_bytes("payload")));
  ASSERT_TRUE(opened.writer->finish());

  auto after_finish = opened.writer->write(as_bytes("x"));
  ASSERT_FALSE(after_finish);
  EXPECT_EQ(after_finish.error(), ByteIoError::InvalidArgument);

  ASSERT_TRUE(opened.session->wait());
}

TEST(StorageWriter, WaitBeforeFinishReturnsAborted) {
  HttpTestServer server;
  ASSERT_TRUE(server.ok());
  enqueue_create(server);
  server.enqueue({.status = 200});

  OpenedWriter opened = open_writer(server);
  ASSERT_NE(opened.writer, nullptr);

  auto early = opened.session->wait();
  ASSERT_FALSE(early);
  EXPECT_EQ(early.error(), StorageWriteError::Aborted);

  ASSERT_TRUE(opened.writer->finish());
}

TEST(StorageWriter, WaitAfterFailedPutReturnsAborted) {
  HttpTestServer server;
  ASSERT_TRUE(server.ok());
  enqueue_create(server);
  server.enqueue({.status = 503, .body = "unavailable"});

  OpenedWriter opened = open_writer(server);
  ASSERT_NE(opened.writer, nullptr);
  EXPECT_TRUE(opened.writer->write(as_bytes("payload")));

  auto finished = opened.writer->finish();
  ASSERT_FALSE(finished);
  EXPECT_EQ(finished.error(), ByteIoError::Disconnected);

  auto result = opened.session->wait();
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), StorageWriteError::Aborted);
}

TEST(StorageWriter, EnforcesLocalMaxUploadBytes) {
  HttpTestServer server;
  ASSERT_TRUE(server.ok());
  enqueue_create(server, "/upload/limited", "/commit/limited", 4);
  server.enqueue({.status = 200});

  OpenedWriter opened = open_writer(server);
  ASSERT_NE(opened.writer, nullptr);

  auto too_large = opened.writer->write(as_bytes("12345"));
  ASSERT_FALSE(too_large);
  EXPECT_EQ(too_large.error(), ByteIoError::TooLarge);

  // 保留第一个错误：PUT 线程结束后不能把它覆盖成读失败。
  auto finished = opened.writer->finish();
  ASSERT_FALSE(finished);
  EXPECT_EQ(finished.error(), ByteIoError::TooLarge);

  auto result = opened.session->wait();
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), StorageWriteError::Aborted);

  for (const auto &request : server.requests()) {
    EXPECT_NE(request.target, "/commit/limited");
  }
}

TEST(StorageWriter, OnlyAllowsOneOpenWrite) {
  HttpTestServer server;
  ASSERT_TRUE(server.ok());
  enqueue_create(server);
  server.enqueue({.status = 200});
  enqueue_json(server, 200, {{"entity_id", kEntityId}});

  OpenedWriter opened = open_writer(server);
  ASSERT_NE(opened.session, nullptr);
  ASSERT_NE(opened.writer, nullptr);

  auto second = opened.session->open_write();
  ASSERT_FALSE(second);
  EXPECT_EQ(second.error(), StorageWriteError::InvalidArgument);

  EXPECT_TRUE(opened.writer->write(as_bytes("payload")));
  ASSERT_TRUE(opened.writer->finish());
  ASSERT_TRUE(opened.session->wait());
}

TEST(StorageWriter, StreamsBodyLargerThanBuffer) {
  HttpTestServer server;
  ASSERT_TRUE(server.ok());
  enqueue_create(server, "/upload/large", "/commit/large",
                 4 * 1024 * 1024);
  server.enqueue({.status = 200});
  enqueue_json(server, 200, {{"entity_id", kEntityId}});

  OpenedWriter opened = open_writer(server);
  ASSERT_NE(opened.writer, nullptr);

  // 超过 1 MiB 的写缓冲上限，write() 必须等待 PUT 线程消费。
  const std::vector<std::byte> payload(1536 * 1024, std::byte{0x5a});
  auto written = opened.writer->write(payload);
  ASSERT_TRUE(written);
  EXPECT_EQ(*written, payload.size());

  ASSERT_TRUE(opened.writer->finish());
  ASSERT_TRUE(opened.session->wait());

  const auto requests = server.requests();
  ASSERT_EQ(requests.size(), 3U);
  EXPECT_EQ(requests[1].target, "/upload/large");
  EXPECT_EQ(requests[1].body.size(), payload.size());
}

TEST(StorageWriter, UsesAbsoluteUploadAndCommitUrls) {
  HttpTestServer server;
  ASSERT_TRUE(server.ok());
  enqueue_create(server, server.url("/absolute/upload"),
                 server.url("/absolute/commit"));
  server.enqueue({.status = 200});
  enqueue_json(server, 200, {{"entity_id", kEntityId}});

  OpenedWriter opened = open_writer(server);
  ASSERT_NE(opened.writer, nullptr);
  EXPECT_TRUE(opened.writer->write(as_bytes("payload")));
  ASSERT_TRUE(opened.writer->finish());
  ASSERT_TRUE(opened.session->wait());

  const auto requests = server.requests();
  ASSERT_EQ(requests.size(), 3U);
  EXPECT_EQ(requests[1].target, "/absolute/upload");
  EXPECT_EQ(requests[2].target, "/absolute/commit");
}

TEST(StorageWriter, RejectsInvalidFactoryConfig) {
  StorageWriterConfig config;
  config.base_url = "ftp://example.invalid";
  config.storage_id = "not-a-uuid";
  auto factory = tagimg::storage::make_storage_writer_factory(config);
  ASSERT_NE(factory, nullptr);

  auto created = factory->create();
  ASSERT_FALSE(created);
  EXPECT_EQ(created.error(), StorageWriteError::InvalidArgument);
}
