#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "ai/ai_limits.hpp"
#include "cache/cache_object.hpp"
#include "cache/image_cache_keys.hpp"
#include "common/storage.hpp"
#include "job/scan_job.hpp"
#include "support/fake_download_factory.hpp"
#include "support/job_context_builder.hpp"
#include "support/mocks.hpp"
#include "support/temp_dir.hpp"
#include "support/test_image.hpp"

namespace {

using ::testing::_;
using ::testing::NiceMock;
using ::testing::Return;

using tagimg::JobError;
using tagimg::ScanResult;
using tagimg::io::DownloadError;
using tagimg::test::ArtworkResult;
using tagimg::test::ExistsResult;
using tagimg::test::FakeDownloadReaderFactory;
using tagimg::test::LookupResult;
using tagimg::test::SavedResult;
using tagimg::test::TempDir;

// 固定 UUID，便于在日志里定位失败的用例。
constexpr char kEntityId[] = "7ec5b000-0000-4000-8000-000000000001";
constexpr char kImageId[] = "7ec5b000-0000-4000-8000-000000000002";

std::vector<float> unit_embedding() {
  std::vector<float> values(768, 0.0F);
  values[0] = 1.0F;
  return values;
}

class ScanJobTest : public ::testing::Test {
protected:
  void SetUp() override {
    lookup_ = std::make_shared<NiceMock<tagimg::test::MockImageLookup>>();
    writer_ = std::make_shared<NiceMock<tagimg::test::MockArtworkWriter>>();
    reader_ = std::make_shared<NiceMock<tagimg::test::MockArtworkReader>>();
    rescan_ =
        std::make_shared<NiceMock<tagimg::test::MockArtworkRescanSession>>();
    tagger_ = std::make_shared<NiceMock<tagimg::test::MockTagger>>();
    embedder_ = std::make_shared<NiceMock<tagimg::test::MockClipEmbedder>>();
    health_ = std::make_shared<NiceMock<tagimg::test::MockAiHealth>>();
    downloader_ = std::make_shared<FakeDownloadReaderFactory>();

    // 默认动作：健康、非重复实体、图片可打标、可生成 768 维向量。
    ON_CALL(*lookup_, image_exists_by_entity_id(_))
        .WillByDefault(Return(ExistsResult(false)));
    ON_CALL(*lookup_, find_image_entity_id(_))
        .WillByDefault(Return(LookupResult(std::nullopt)));
    ON_CALL(*writer_, save_artwork(_))
        .WillByDefault(Return(SavedResult(tagimg::SavedArtwork{})));
    ON_CALL(*writer_, save_artwork_from_images(_))
        .WillByDefault(Return(SavedResult(tagimg::SavedArtwork{})));
    ON_CALL(*reader_, find_artwork(_))
        .WillByDefault(Return(ArtworkResult(std::nullopt)));
    ON_CALL(*health_, check())
        .WillByDefault(Return(
            tagimg::AiHealthResult::ok(tagimg::AiHealthStatus{true, true})));
    ON_CALL(*tagger_, tag_stream(_, _))
        .WillByDefault(Return(tagimg::TaggerResult::ok(tagimg::TaggingResult{
            {{"sunset", 0.9F}}, {{"girl", 0.8F}}, {{"general", 0.7F}}})));
    ON_CALL(*embedder_, embed_stream(_, _))
        .WillByDefault(Return(
            tagimg::EmbedderResult::ok(tagimg::Embedding{unit_embedding()})));

    png_ = tagimg::test::make_png(8, 8);
    ASSERT_FALSE(png_.empty());

    cache_ = tagimg::test::make_cache_store(temp_.path());
    ASSERT_TRUE(cache_);

    services_.image_lookup = lookup_;
    services_.artwork_writer = writer_;
    services_.artwork_reader = reader_;
    services_.artwork_rescan = rescan_;
    services_.tagger = tagger_;
    services_.embedder = embedder_;
    services_.ai_health = health_;
    services_.downloader = downloader_;
    services_.image_cache = cache_;
  }

  [[nodiscard]] std::string png_string() const {
    return std::string(reinterpret_cast<const char *>(png_.data()),
                       png_.size());
  }

  // 准备一条正常下载脚本并返回 PNG 字节数。
  std::uint64_t script_image() {
    tagimg::test::MemoryDownloadReader::Options options;
    options.status = 200;
    options.content_type = "image/png";
    options.content_length = png_.size();
    downloader_->push_data(png_string(), options);
    return png_.size();
  }

  TempDir temp_{"scan"};
  tagimg::StorageConfig storage_{"http", "storage.test", 5666};
  tagimg::JobServices services_;
  std::shared_ptr<NiceMock<tagimg::test::MockImageLookup>> lookup_;
  std::shared_ptr<NiceMock<tagimg::test::MockArtworkWriter>> writer_;
  std::shared_ptr<NiceMock<tagimg::test::MockArtworkReader>> reader_;
  std::shared_ptr<NiceMock<tagimg::test::MockArtworkRescanSession>> rescan_;
  std::shared_ptr<NiceMock<tagimg::test::MockTagger>> tagger_;
  std::shared_ptr<NiceMock<tagimg::test::MockClipEmbedder>> embedder_;
  std::shared_ptr<NiceMock<tagimg::test::MockAiHealth>> health_;
  std::shared_ptr<FakeDownloadReaderFactory> downloader_;
  std::shared_ptr<tagimg::ImageCacheStore> cache_;
  std::vector<std::byte> png_;
};

TEST_F(ScanJobTest, RunsFullPipeline) {
  const std::uint64_t bytes = script_image();

  EXPECT_CALL(*lookup_, image_exists_by_entity_id(kEntityId))
      .WillOnce(Return(ExistsResult(false)));
  EXPECT_CALL(*health_, check())
      .WillOnce(Return(
          tagimg::AiHealthResult::ok(tagimg::AiHealthStatus{true, true})));
  EXPECT_CALL(*tagger_, tag_stream(_, bytes))
      .WillOnce(Return(tagimg::TaggerResult::ok(tagimg::TaggingResult{
          {{"sunset", 0.9F}}, {{"girl", 0.8F}}, {{"general", 0.7F}}})));
  EXPECT_CALL(*embedder_, embed_stream(_, bytes))
      .WillOnce(Return(
          tagimg::EmbedderResult::ok(tagimg::Embedding{unit_embedding()})));

  tagimg::test::JobContextBuilder builder(storage_, services_);
  const auto result =
      tagimg::ScanJob::scan_entity(builder.context(), kEntityId);
  ASSERT_TRUE(result) << tagimg::to_string(result.error());

  EXPECT_EQ(result->entity_id, kEntityId);
  EXPECT_EQ(result->bytes, bytes);
  ASSERT_EQ(result->tags.general.size(), 1U);
  EXPECT_EQ(result->tags.general[0].name, "sunset");
  ASSERT_EQ(result->tags.character.size(), 1U);
  EXPECT_EQ(result->tags.character[0].name, "girl");
  ASSERT_EQ(result->tags.rating.size(), 1U);
  ASSERT_EQ(result->embedding.size(), 768U);
  EXPECT_FLOAT_EQ(result->embedding[0], 1.0F);
  ASSERT_TRUE(result->metadata.width.has_value());
  EXPECT_EQ(*result->metadata.width, 8);
  ASSERT_TRUE(result->metadata.height.has_value());
  EXPECT_EQ(*result->metadata.height, 8);
  // 初次扫描没有 image_id，使用未入库的临时对象。
  EXPECT_FALSE(result->source_cache);

  const auto opened = downloader_->opened();
  ASSERT_EQ(opened.size(), 1U);
  EXPECT_EQ(opened[0].options.max_bytes, tagimg::kMaxAiImageBytes);
  EXPECT_NE(opened[0].url.find(kEntityId), std::string::npos);
}

TEST_F(ScanJobTest, RejectsInvalidEntityId) {
  EXPECT_CALL(*lookup_, image_exists_by_entity_id(_)).Times(0);
  EXPECT_CALL(*health_, check()).Times(0);

  tagimg::test::JobContextBuilder builder(storage_, services_);
  const auto result =
      tagimg::ScanJob::scan_entity(builder.context(), "not-a-uuid");
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), JobError::InvalidEntityId);
  EXPECT_TRUE(downloader_->opened().empty());
}

TEST_F(ScanJobTest, RejectsDuplicateEntity) {
  EXPECT_CALL(*lookup_, image_exists_by_entity_id(kEntityId))
      .WillOnce(Return(ExistsResult(true)));
  // 查重命中后不应再探测 AI 或下载。
  EXPECT_CALL(*health_, check()).Times(0);

  tagimg::test::JobContextBuilder builder(storage_, services_);
  const auto result =
      tagimg::ScanJob::scan_entity(builder.context(), kEntityId);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), JobError::DuplicateImage);
  EXPECT_TRUE(downloader_->opened().empty());
}

TEST_F(ScanJobTest, MapsLookupFailure) {
  EXPECT_CALL(*lookup_, image_exists_by_entity_id(kEntityId))
      .WillOnce(
          Return(ExistsResult(tagimg::TagimgRepositoryError::QueryFailed)));
  EXPECT_CALL(*health_, check()).Times(0);

  tagimg::test::JobContextBuilder builder(storage_, services_);
  const auto result =
      tagimg::ScanJob::scan_entity(builder.context(), kEntityId);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), JobError::RepositoryFailed);
}

TEST_F(ScanJobTest, ReportsAiUnavailable) {
  ON_CALL(*health_, check())
      .WillByDefault(Return(
          tagimg::AiHealthResult::ok(tagimg::AiHealthStatus{false, true})));

  tagimg::test::JobContextBuilder builder(storage_, services_);
  const auto result =
      tagimg::ScanJob::scan_entity(builder.context(), kEntityId);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), JobError::AiUnavailable);
  EXPECT_TRUE(downloader_->opened().empty());
}

TEST_F(ScanJobTest, MapsNotFoundStatus) {
  tagimg::test::MemoryDownloadReader::Options options;
  options.status = 404;
  options.content_type = "text/plain";
  options.wait_error = DownloadError::HttpError;
  downloader_->push_data("not found", options);

  tagimg::test::JobContextBuilder builder(storage_, services_);
  const auto result =
      tagimg::ScanJob::scan_entity(builder.context(), kEntityId);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), JobError::EntityNotFound);
}

TEST_F(ScanJobTest, MapsOversizedContentLength) {
  tagimg::test::MemoryDownloadReader::Options options;
  options.content_type = "image/png";
  options.content_length = tagimg::kMaxAiImageBytes + 1;
  downloader_->push_data(png_string(), options);

  tagimg::test::JobContextBuilder builder(storage_, services_);
  const auto result =
      tagimg::ScanJob::scan_entity(builder.context(), kEntityId);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), JobError::ImageTooLarge);
}

TEST_F(ScanJobTest, MapsOversizedDownload) {
  tagimg::test::MemoryDownloadReader::Options options;
  options.content_type = "image/png";
  options.too_large = true;
  downloader_->push_data(png_string(), options);

  tagimg::test::JobContextBuilder builder(storage_, services_);
  const auto result =
      tagimg::ScanJob::scan_entity(builder.context(), kEntityId);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), JobError::ImageTooLarge);
}

TEST_F(ScanJobTest, MapsDisconnectedDownload) {
  tagimg::test::MemoryDownloadReader::Options options;
  options.content_type = "image/png";
  options.content_length = png_.size();
  options.disconnect_after_bytes = 16;
  downloader_->push_data(png_string(), options);

  tagimg::test::JobContextBuilder builder(storage_, services_);
  const auto result =
      tagimg::ScanJob::scan_entity(builder.context(), kEntityId);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), JobError::DownloadFailed);
}

TEST_F(ScanJobTest, RejectsNonImageContent) {
  tagimg::test::MemoryDownloadReader::Options options;
  options.content_type = "text/plain";
  downloader_->push_data("hello, this is not an image", options);

  tagimg::test::JobContextBuilder builder(storage_, services_);
  const auto result =
      tagimg::ScanJob::scan_entity(builder.context(), kEntityId);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), JobError::NotImage);
}

TEST_F(ScanJobTest, MapsTaggerFailure) {
  script_image();
  EXPECT_CALL(*tagger_, tag_stream(_, _))
      .WillOnce(Return(
          tagimg::TaggerResult::err(tagimg::TaggerError::SidecarUnavailable)));

  tagimg::test::JobContextBuilder builder(storage_, services_);
  const auto result =
      tagimg::ScanJob::scan_entity(builder.context(), kEntityId);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), JobError::AiUnavailable);
}

TEST_F(ScanJobTest, MapsEmbedderFailure) {
  script_image();
  EXPECT_CALL(*embedder_, embed_stream(_, _))
      .WillOnce(Return(tagimg::EmbedderResult::err(
          tagimg::EmbedderError::DimensionMismatch)));

  tagimg::test::JobContextBuilder builder(storage_, services_);
  const auto result =
      tagimg::ScanJob::scan_entity(builder.context(), kEntityId);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), JobError::EmbeddingFailed);
}

TEST_F(ScanJobTest, RejectsMissingCache) {
  script_image();
  services_.image_cache.reset();

  tagimg::test::JobContextBuilder builder(storage_, services_);
  const auto result =
      tagimg::ScanJob::scan_entity(builder.context(), kEntityId);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), JobError::InternalError);
}

TEST_F(ScanJobTest, RescanWritesAndReusesSourceCache) {
  const std::uint64_t bytes = script_image();

  tagimg::test::JobContextBuilder builder(storage_, services_);

  auto first =
      tagimg::ScanJob::rescan_entity(builder.context(), kEntityId, kImageId);
  ASSERT_TRUE(first) << tagimg::to_string(first.error());
  EXPECT_EQ(first->bytes, bytes);
  // 重扫带 image_id 且缓存启用，扫描结果应转交事务 commit。
  ASSERT_TRUE(first->source_cache);
  // 源缓存以 commit() 为可见性边界；生产流程在事务成功后统一提交。
  const auto committed = first->source_cache->commit();
  ASSERT_TRUE(committed) << tagimg::cache::to_string(committed.error());
  EXPECT_EQ(*committed, tagimg::cache::CacheCommit::Committed);
  first->source_cache.reset();

  const auto probe = cache_->find(tagimg::make_source_cache_key(kImageId));
  ASSERT_TRUE(probe) << tagimg::cache::to_string(probe.error());
  ASSERT_TRUE(*probe);

  // 第二次重扫应命中源缓存：只建连接到取响应头，正文不再传输。
  script_image();
  const auto second =
      tagimg::ScanJob::rescan_entity(builder.context(), kEntityId, kImageId);
  ASSERT_TRUE(second) << tagimg::to_string(second.error());
  EXPECT_EQ(second->bytes, bytes);
  ASSERT_TRUE(second->source_cache);
  EXPECT_EQ(downloader_->opened().size(), 2U);
  EXPECT_EQ(downloader_->remaining(), 0U);
}

} // namespace