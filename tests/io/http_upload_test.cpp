// 流式 HTTP 上传测试：本机起一个极简 HTTP 服务端，验证 IHttpUploader
// 的定长/chunked 上传、响应透传与各类错误映射。不依赖外部网络。
#include <array>
#include <cstddef>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "io/http_upload.hpp"
#include "support/http_test_server.hpp"
#include "support/memory_reader.hpp"

namespace {

using tagimg::io::HttpUploadError;
using tagimg::io::HttpUploadOptions;
using tagimg::test::MemoryReader;

TEST(HttpUpload, SendsKnownLengthBody) {
  tagimg::test::HttpTestServer server;
  ASSERT_TRUE(server.ok());
  server.enqueue({.status = 200,
                  .headers = {{"Content-Type", "application/json"}},
                  .body = R"({"ok":true})"});

  const auto uploader = tagimg::io::make_http_uploader();
  ASSERT_NE(uploader, nullptr);

  const std::string payload = "the quick brown fox";
  MemoryReader reader(payload);
  const std::array<std::string, 1> headers{
      "Content-Type: application/octet-stream"};
  const auto result = uploader->upload(
      server.url("/v1/tag/image"), std::span<const std::string>(headers),
      reader, payload.size(), HttpUploadOptions{});
  ASSERT_TRUE(result.has_value()) << tagimg::io::to_string(result.error());
  EXPECT_EQ(result->http_status, 200);
  EXPECT_EQ(result->body, R"({"ok":true})");
  EXPECT_EQ(result->content_type, "application/json");

  const auto requests = server.requests();
  ASSERT_EQ(requests.size(), 1);
  EXPECT_EQ(requests[0].method, "POST");
  EXPECT_EQ(requests[0].target, "/v1/tag/image");
  EXPECT_EQ(requests[0].body, payload);
  EXPECT_FALSE(requests[0].chunked);
  EXPECT_EQ(requests[0].content_type, "application/octet-stream");
}

TEST(HttpUpload, UsesChunkedWhenLengthUnknown) {
  tagimg::test::HttpTestServer server;
  ASSERT_TRUE(server.ok());
  server.enqueue({.status = 200,
                  .headers = {{"Content-Type", "application/json"}},
                  .body = "{}"});

  const auto uploader = tagimg::io::make_http_uploader();
  ASSERT_NE(uploader, nullptr);

  const std::string payload(70'000, 'z');
  MemoryReader reader(payload);
  const auto result = uploader->upload(server.url("/v1/embed/image"), {},
                                       reader, 0, HttpUploadOptions{});
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->http_status, 200);

  const auto requests = server.requests();
  ASSERT_EQ(requests.size(), 1);
  EXPECT_TRUE(requests[0].chunked);
  EXPECT_EQ(requests[0].body, payload);
}

TEST(HttpUpload, MapsHttpErrorStatus) {
  tagimg::test::HttpTestServer server;
  ASSERT_TRUE(server.ok());
  server.enqueue({.status = 500, .body = "boom"});

  const auto uploader = tagimg::io::make_http_uploader();
  ASSERT_NE(uploader, nullptr);
  MemoryReader reader("x");
  const auto result =
      uploader->upload(server.url("/nope"), {}, reader, 1, HttpUploadOptions{});
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error(), HttpUploadError::HttpError);
}

TEST(HttpUpload, RejectsOversizedResponse) {
  tagimg::test::HttpTestServer server;
  ASSERT_TRUE(server.ok());
  server.enqueue({.status = 200, .body = std::string(4096, 'a')});

  const auto uploader = tagimg::io::make_http_uploader();
  ASSERT_NE(uploader, nullptr);
  MemoryReader reader("x");
  HttpUploadOptions options;
  options.max_response_bytes = 64;
  const auto result =
      uploader->upload(server.url("/big"), {}, reader, 1, options);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error(), HttpUploadError::ResponseFailed);
}

TEST(HttpUpload, RejectsInvalidUrl) {
  const auto uploader = tagimg::io::make_http_uploader();
  ASSERT_NE(uploader, nullptr);
  MemoryReader reader("x");
  const auto result = uploader->upload("ftp://example.com/x", {}, reader, 1,
                                       HttpUploadOptions{});
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error(), HttpUploadError::InvalidArgument);
}

TEST(HttpUpload, MapsReaderFailure) {
  tagimg::test::HttpTestServer server;
  ASSERT_TRUE(server.ok());
  server.enqueue({.status = 200, .body = "{}"});

  const auto uploader = tagimg::io::make_http_uploader();
  ASSERT_NE(uploader, nullptr);
  // 先成功读一次再失败，确保上传过程已经开始。
  MemoryReader reader(std::string(4096, 'q'), 1);
  const auto result =
      uploader->upload(server.url("/x"), {}, reader, 0, HttpUploadOptions{});
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error(), HttpUploadError::ReadFailed);
}

TEST(HttpUpload, ReportsConnectFailed) {
  const auto uploader = tagimg::io::make_http_uploader();
  ASSERT_NE(uploader, nullptr);
  MemoryReader reader("x");
  HttpUploadOptions options;
  options.connect_timeout_seconds = 2;
  options.total_timeout_seconds = 2;
  // 端口 1 上不会有服务，连接会被拒绝。
  const auto result =
      uploader->upload("http://127.0.0.1:1/x", {}, reader, 1, options);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error(), HttpUploadError::ConnectFailed);
}

} // namespace