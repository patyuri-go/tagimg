// AiHealthClient 的测试：/health 响应的解析与错误映射。
#include <string>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "ai/health.hpp"
#include "support/http_test_server.hpp"

namespace {

using tagimg::AiHealthError;

TEST(AiHealth, ParsesLoadedFlags) {
  tagimg::test::HttpTestServer server;
  ASSERT_TRUE(server.ok());
  server.enqueue({.status = 200,
                  .headers = {{"Content-Type", "application/json"}},
                  .body = R"({"loaded":true,"clip":{"loaded":false}})"});

  const tagimg::AiHealthClient client(server.base_url());
  const auto result = client.check();
  ASSERT_TRUE(result.has_value()) << tagimg::to_string(result.error());
  EXPECT_TRUE(result->tagger_loaded);
  EXPECT_FALSE(result->clip_loaded);
  EXPECT_FALSE(result->ready());

  const auto requests = server.requests();
  ASSERT_EQ(requests.size(), 1);
  EXPECT_EQ(requests[0].method, "GET");
  EXPECT_EQ(requests[0].target, "/health");
}

TEST(AiHealth, ReportsReadyWhenBothLoaded) {
  tagimg::test::HttpTestServer server;
  ASSERT_TRUE(server.ok());
  server.enqueue(
      {.status = 200, .body = R"({"loaded":true,"clip":{"loaded":true}})"});

  const tagimg::AiHealthClient client(server.base_url());
  const auto result = client.check();
  ASSERT_TRUE(result.has_value());
  EXPECT_TRUE(result->ready());
}

TEST(AiHealth, MapsServiceUnavailable) {
  tagimg::test::HttpTestServer server;
  ASSERT_TRUE(server.ok());
  server.enqueue({.status = 503, .body = "tagger not loaded"});

  const tagimg::AiHealthClient client(server.base_url());
  const auto result = client.check();
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error(), AiHealthError::Unavailable);
}

TEST(AiHealth, RejectsMalformedResponses) {
  const std::string bodies[] = {
      "not json",
      R"({"clip":{"loaded":true}})",
      R"({"loaded":"yes","clip":{"loaded":true}})",
      R"({"loaded":true})",
      R"({"loaded":true,"clip":{"loaded":1}})",
      R"([true,false])",
  };
  for (const std::string &body : bodies) {
    SCOPED_TRACE(body);
    tagimg::test::HttpTestServer server;
    ASSERT_TRUE(server.ok());
    server.enqueue({.status = 200, .body = body});

    const tagimg::AiHealthClient client(server.base_url());
    const auto result = client.check();
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), AiHealthError::InvalidResponse);
  }
}

TEST(AiHealth, ReportsUnavailableWhenSidecarDown) {
  const tagimg::AiHealthClient client("http://127.0.0.1:1");
  const auto result = client.check();
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error(), AiHealthError::Unavailable);
}

} // namespace