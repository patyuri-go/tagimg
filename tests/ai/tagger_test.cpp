// WdTagger 的客户端测试：用进程内 HTTP 服务端假扮 AI sidecar，
// 断言请求格式（路径、threshold 查询参数、octet-stream 正文）、
// 三类标签的解析，以及 HTTP 状态到 TaggerError 的映射。
#include <cstddef>
#include <string>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "ai/ai_limits.hpp"
#include "ai/tagger.hpp"
#include "support/http_test_server.hpp"
#include "support/memory_reader.hpp"

namespace {

using tagimg::TaggerError;

std::string tag_body() {
  nlohmann::json root;
  root["general"] =
      nlohmann::json::array({{{"name", "1girl"}, {"score", 0.9F}},
                             {{"name", "solo"}, {"score", 0.7F}}});
  root["character"] =
      nlohmann::json::array({{{"name", "hatsune miku"}, {"score", 0.8F}}});
  root["rating"] =
      nlohmann::json::array({{{"name", "general"}, {"score", 0.95F}}});
  return root.dump();
}

TEST(Tagger, ParsesAllTagCategories) {
  tagimg::test::HttpTestServer server;
  ASSERT_TRUE(server.ok());
  server.enqueue({.status = 200,
                  .headers = {{"Content-Type", "application/json"}},
                  .body = tag_body()});

  const tagimg::WdTagger tagger(server.base_url(), 0.35F);
  const std::string payload = "fake-image-bytes";
  tagimg::test::MemoryReader reader(payload);

  const auto result = tagger.tag_stream(reader, payload.size());
  ASSERT_TRUE(result.has_value()) << tagimg::to_string(result.error());

  ASSERT_EQ(result->general.size(), 2);
  EXPECT_EQ(result->general[0].name, "1girl");
  EXPECT_FLOAT_EQ(result->general[0].score, 0.9F);
  ASSERT_EQ(result->character.size(), 1);
  EXPECT_EQ(result->character[0].name, "hatsune miku");
  ASSERT_EQ(result->rating.size(), 1);
  EXPECT_EQ(result->rating[0].name, "general");

  const auto requests = server.requests();
  ASSERT_EQ(requests.size(), 1);
  EXPECT_EQ(requests[0].method, "POST");
  EXPECT_NE(requests[0].target.find("/v1/tag/image"), std::string::npos);
  EXPECT_NE(requests[0].target.find("threshold="), std::string::npos);
  EXPECT_EQ(requests[0].body, payload);
  EXPECT_EQ(requests[0].content_type, "application/octet-stream");
}

TEST(Tagger, FoldsNon2xxStatusIntoHttpError) {
  // tag_stream 走 io::IHttpUploader：非 2xx 在上传层就折叠成 HttpError，
  // 不会进入按状态码细分的 parse_tag_response 分支。
  const int statuses[] = {400, 413, 503, 500};
  for (const int status : statuses) {
    SCOPED_TRACE(status);
    tagimg::test::HttpTestServer server;
    ASSERT_TRUE(server.ok());
    server.enqueue({.status = status, .body = "{}"});

    const tagimg::WdTagger tagger(server.base_url(), 0.35F);
    tagimg::test::MemoryReader reader("x");
    const auto result = tagger.tag_stream(reader, 1);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), TaggerError::HttpError);
  }
}

TEST(Tagger, RejectsMalformedResponse) {
  const std::string bodies[] = {
      "not json",
      R"({"general":[],"character":[]})",
      R"({"general":{},"character":[],"rating":[]})",
      R"({"general":[{"name":1,"score":0.5}],"character":[],"rating":[]})",
  };
  for (const std::string &body : bodies) {
    SCOPED_TRACE(body);
    tagimg::test::HttpTestServer server;
    ASSERT_TRUE(server.ok());
    server.enqueue({.status = 200, .body = body});

    const tagimg::WdTagger tagger(server.base_url(), 0.35F);
    tagimg::test::MemoryReader reader("x");
    const auto result = tagger.tag_stream(reader, 1);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), TaggerError::InvalidResponse);
  }
}

TEST(Tagger, RejectsOversizedImageBeforeUpload) {
  tagimg::test::HttpTestServer server;
  ASSERT_TRUE(server.ok());
  const tagimg::WdTagger tagger(server.base_url(), 0.35F);
  tagimg::test::MemoryReader reader("x");
  const auto result = tagger.tag_stream(reader, tagimg::kMaxAiImageBytes + 1);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error(), TaggerError::ImageTooLarge);
  // 没发请求。
  EXPECT_TRUE(server.requests().empty());
}

TEST(Tagger, ReportsUnavailableSidecar) {
  const tagimg::WdTagger tagger("http://127.0.0.1:1", 0.35F);
  tagimg::test::MemoryReader reader("x");
  const auto result = tagger.tag_stream(reader, 1);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error(), TaggerError::SidecarUnavailable);
}

} // namespace