// ClipEmbedder 的客户端测试：用进程内 HTTP 服务端假扮 AI sidecar，
// 断言向量解析/归一化校验、维度校验、文本向量请求格式，
// 以及 HTTP 状态到 EmbedderError 的映射。
#include <cmath>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "ai/ai_limits.hpp"
#include "ai/clip_embedder.hpp"
#include "support/http_test_server.hpp"
#include "support/memory_reader.hpp"

namespace {

using tagimg::EmbedderError;

std::vector<float> unit_vector(std::size_t dim = tagimg::kClipEmbeddingDim) {
  std::vector<float> values(dim, 0.0F);
  values[0] = 1.0F;
  return values;
}

std::string image_body(const std::vector<float> &values, int dim = -1) {
  nlohmann::json root;
  if (dim >= 0) {
    root["dim"] = dim;
  }
  root["embedding"] = values;
  return root.dump();
}

TEST(ClipEmbedder, ParsesImageEmbedding) {
  tagimg::test::HttpTestServer server;
  ASSERT_TRUE(server.ok());
  server.enqueue(
      {.status = 200,
       .headers = {{"Content-Type", "application/json"}},
       .body = image_body(unit_vector(),
                          static_cast<int>(tagimg::kClipEmbeddingDim))});

  const tagimg::ClipEmbedder embedder(server.base_url());
  const std::string payload = "fake-image-bytes";
  tagimg::test::MemoryReader reader(payload);

  const auto result = embedder.embed_stream(reader, payload.size());
  ASSERT_TRUE(result.has_value()) << tagimg::to_string(result.error());
  ASSERT_EQ(result->values.size(), tagimg::kClipEmbeddingDim);
  EXPECT_FLOAT_EQ(result->values[0], 1.0F);
  EXPECT_FLOAT_EQ(result->values[1], 0.0F);

  const auto requests = server.requests();
  ASSERT_EQ(requests.size(), 1);
  EXPECT_NE(requests[0].target.find("/v1/embed/image"), std::string::npos);
  EXPECT_EQ(requests[0].body, payload);
  EXPECT_EQ(requests[0].content_type, "application/octet-stream");
}

TEST(ClipEmbedder, RejectsDimensionMismatch) {
  tagimg::test::HttpTestServer server;
  ASSERT_TRUE(server.ok());
  server.enqueue({.status = 200, .body = image_body({1.0F, 0.0F, 0.0F})});

  const tagimg::ClipEmbedder embedder(server.base_url());
  tagimg::test::MemoryReader reader("x");
  const auto result = embedder.embed_stream(reader, 1);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error(), EmbedderError::DimensionMismatch);
}

TEST(ClipEmbedder, RejectsDeclaredDimensionMismatch) {
  tagimg::test::HttpTestServer server;
  ASSERT_TRUE(server.ok());
  server.enqueue({.status = 200, .body = image_body(unit_vector(), 512)});

  const tagimg::ClipEmbedder embedder(server.base_url());
  tagimg::test::MemoryReader reader("x");
  const auto result = embedder.embed_stream(reader, 1);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error(), EmbedderError::DimensionMismatch);
}

TEST(ClipEmbedder, RejectsUnnormalizedVector) {
  tagimg::test::HttpTestServer server;
  ASSERT_TRUE(server.ok());
  server.enqueue({.status = 200,
                  .body = image_body(
                      std::vector<float>(tagimg::kClipEmbeddingDim, 0.0F))});

  const tagimg::ClipEmbedder embedder(server.base_url());
  tagimg::test::MemoryReader reader("x");
  const auto result = embedder.embed_stream(reader, 1);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error(), EmbedderError::InvalidResponse);
}

TEST(ClipEmbedder, FoldsNon2xxStatusIntoHttpError) {
  // embed_stream 走 io::IHttpUploader：非 2xx 在上传层就折叠成 HttpError。
  const int statuses[] = {400, 413, 503, 500};
  for (const int status : statuses) {
    SCOPED_TRACE(status);
    tagimg::test::HttpTestServer server;
    ASSERT_TRUE(server.ok());
    server.enqueue({.status = status, .body = "{}"});

    const tagimg::ClipEmbedder embedder(server.base_url());
    tagimg::test::MemoryReader reader("x");
    const auto result = embedder.embed_stream(reader, 1);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), EmbedderError::HttpError);
  }
}

TEST(ClipEmbedder, RejectsOversizedImageBeforeUpload) {
  tagimg::test::HttpTestServer server;
  ASSERT_TRUE(server.ok());
  const tagimg::ClipEmbedder embedder(server.base_url());
  tagimg::test::MemoryReader reader("x");
  const auto result =
      embedder.embed_stream(reader, tagimg::kMaxAiImageBytes + 1);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error(), EmbedderError::ImageTooLarge);
  EXPECT_TRUE(server.requests().empty());
}

TEST(ClipEmbedder, ParsesTextEmbeddings) {
  tagimg::test::HttpTestServer server;
  ASSERT_TRUE(server.ok());
  nlohmann::json root;
  root["embeddings"] = nlohmann::json::array({unit_vector(), unit_vector()});
  server.enqueue({.status = 200,
                  .headers = {{"Content-Type", "application/json"}},
                  .body = root.dump()});

  const tagimg::ClipEmbedder embedder(server.base_url());
  const auto result = embedder.embed_texts({"blue hair", "red eyes"});
  ASSERT_TRUE(result.has_value()) << tagimg::to_string(result.error());
  ASSERT_EQ(result->size(), 2);
  EXPECT_EQ((*result)[0].values.size(), tagimg::kClipEmbeddingDim);

  const auto requests = server.requests();
  ASSERT_EQ(requests.size(), 1);
  EXPECT_NE(requests[0].target.find("/v1/embed/text"), std::string::npos);
  EXPECT_NE(requests[0].content_type.find("application/json"),
            std::string::npos);
  const auto payload = nlohmann::json::parse(requests[0].body);
  ASSERT_EQ(payload["texts"].size(), 2);
  EXPECT_EQ(payload["texts"][0], "blue hair");
}

TEST(ClipEmbedder, RejectsInvalidTextRequests) {
  const tagimg::ClipEmbedder embedder("http://127.0.0.1:1");
  EXPECT_EQ(embedder.embed_texts({}).error(), EmbedderError::InvalidText);
  std::vector<std::string> too_many(tagimg::kClipMaxTextsPerRequest + 1, "x");
  EXPECT_EQ(embedder.embed_texts(too_many).error(), EmbedderError::InvalidText);
}

TEST(ClipEmbedder, ReportsUnavailableSidecar) {
  const tagimg::ClipEmbedder embedder("http://127.0.0.1:1");
  tagimg::test::MemoryReader reader("x");
  const auto result = embedder.embed_stream(reader, 1);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error(), EmbedderError::SidecarUnavailable);
}

} // namespace