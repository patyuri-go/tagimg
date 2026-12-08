#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "ai/ai_limits.hpp"
#include "common/storage.hpp"
#include "job/job.hpp"
#include "job/rescan_artwork_job.hpp"
#include "support/fake_download_factory.hpp"
#include "support/job_context_builder.hpp"
#include "support/mocks.hpp"
#include "support/temp_dir.hpp"
#include "support/test_image.hpp"

namespace {

using ::testing::_;
using ::testing::NiceMock;
using ::testing::Return;

using tagimg::AddResult;
using tagimg::IRescanTransaction;
using tagimg::JobError;
using tagimg::StepResult;
using tagimg::test::ArtworkResult;
using tagimg::test::CountResult;
using tagimg::test::FakeDownloadReaderFactory;
using tagimg::test::LookupResult;
using tagimg::test::RescanOpenResult;
using tagimg::test::TempDir;
using tagimg::test::VoidResult;

constexpr char kArtworkId[] = "7ec5b000-0000-4000-8000-000000000021";
constexpr char kEntityId[] = "7ec5b000-0000-4000-8000-000000000022";
constexpr char kImageId[] = "7ec5b000-0000-4000-8000-000000000023";

std::vector<float> unit_embedding() {
  std::vector<float> values(768, 0.0F);
  values[0] = 1.0F;
  return values;
}

tagimg::ArtworkSummary make_artwork(std::vector<std::string> image_ids = {
                                        kImageId}) {
  tagimg::ArtworkSummary artwork;
  artwork.id = kArtworkId;
  artwork.title = "Test artwork";
  artwork.image_ids = std::move(image_ids);
  return artwork;
}

tagimg::Result<tagimg::JobOutcome, JobError>
run_job(tagimg::Job &job, tagimg::JobContext &context) {
  tagimg::JobWorker worker(context);
  tagimg::JobRun runtime{0, worker};
  EXPECT_EQ(job.step(context, runtime), StepResult::Done);
  return job.take_outcome();
}

class RescanArtworkJobTest : public ::testing::Test {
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

    ON_CALL(*lookup_, find_image_entity_id(_))
        .WillByDefault(Return(LookupResult(std::nullopt)));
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

  void script_image() {
    tagimg::test::MemoryDownloadReader::Options options;
    options.content_type = "image/png";
    options.content_length = png_.size();
    downloader_->push_data(
        std::string(reinterpret_cast<const char *>(png_.data()), png_.size()),
        options);
  }

  TempDir temp_{"rescan"};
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

TEST_F(RescanArtworkJobTest, RescansArtworkAndCommitsTransaction) {
  script_image();
  EXPECT_CALL(*reader_, find_artwork(kArtworkId))
      .WillOnce(Return(ArtworkResult(make_artwork())));
  EXPECT_CALL(*lookup_, find_image_entity_id(kImageId))
      .WillOnce(Return(LookupResult(std::optional<std::string>(kEntityId))));

  auto *txn = new tagimg::test::MockRescanTransaction();
  std::unique_ptr<IRescanTransaction> transaction(txn);
  EXPECT_CALL(*rescan_, begin_rescan(kArtworkId)).WillOnce([&]() {
    return RescanOpenResult(std::optional<std::unique_ptr<IRescanTransaction>>(
        std::move(transaction)));
  });
  EXPECT_CALL(*txn, replace_embeddings(_))
      .WillOnce([&](const std::vector<tagimg::ImageEmbeddingInput> &items) {
        EXPECT_EQ(items.size(), 1U);
        EXPECT_EQ(items[0].image_id, kImageId);
        EXPECT_EQ(items[0].values.size(), 768U);
        return CountResult(1U);
      });
  EXPECT_CALL(*txn, add_scanned_tags(_))
      .WillOnce([&](const std::vector<tagimg::ImageScannedTags> &items) {
        EXPECT_EQ(items.size(), 1U);
        EXPECT_EQ(items[0].image_id, kImageId);
        EXPECT_EQ(items[0].tags.size(), 3U);
        return CountResult(3U);
      });
  EXPECT_CALL(*txn, update_image_metadata(_))
      .WillOnce([&](const std::vector<tagimg::ImageMetadataInput> &items) {
        EXPECT_EQ(items.size(), 1U);
        EXPECT_EQ(items[0].image_id, kImageId);
        return CountResult(1U);
      });
  EXPECT_CALL(*txn, commit()).WillOnce(Return(VoidResult()));

  tagimg::RescanArtworkJob job(tagimg::RescanArtworkRequest{kArtworkId});
  tagimg::test::JobContextBuilder context(storage_, services_);
  const auto outcome = run_job(job, context.context());
  ASSERT_TRUE(outcome) << tagimg::to_string(outcome.error());

  const auto &result = std::get<AddResult>(*outcome);
  EXPECT_EQ(result.artwork_id, kArtworkId);
  ASSERT_EQ(result.image_ids.size(), 1U);
  EXPECT_EQ(result.image_ids[0], kImageId);
  ASSERT_EQ(result.scans.size(), 1U);
  EXPECT_EQ(result.scans[0].entity_id, kEntityId);
  EXPECT_EQ(result.tag_count, 3U);
  EXPECT_TRUE(result.failures.empty());
}

TEST_F(RescanArtworkJobTest, RejectsMissingArtwork) {
  EXPECT_CALL(*reader_, find_artwork(kArtworkId))
      .WillOnce(Return(ArtworkResult(std::nullopt)));
  EXPECT_CALL(*rescan_, begin_rescan(_)).Times(0);

  tagimg::RescanArtworkJob job(tagimg::RescanArtworkRequest{kArtworkId});
  tagimg::test::JobContextBuilder context(storage_, services_);
  const auto outcome = run_job(job, context.context());
  ASSERT_FALSE(outcome);
  EXPECT_EQ(outcome.error(), JobError::EntityNotFound);
}

TEST_F(RescanArtworkJobTest, MapsArtworkLookupFailure) {
  EXPECT_CALL(*reader_, find_artwork(kArtworkId))
      .WillOnce(
          Return(ArtworkResult(tagimg::TagimgRepositoryError::QueryFailed)));

  tagimg::RescanArtworkJob job(tagimg::RescanArtworkRequest{kArtworkId});
  tagimg::test::JobContextBuilder context(storage_, services_);
  const auto outcome = run_job(job, context.context());
  ASSERT_FALSE(outcome);
  EXPECT_EQ(outcome.error(), JobError::RepositoryFailed);
}

TEST_F(RescanArtworkJobTest, RejectsArtworkWithoutImages) {
  EXPECT_CALL(*reader_, find_artwork(kArtworkId))
      .WillOnce(Return(ArtworkResult(make_artwork({}))));
  EXPECT_CALL(*rescan_, begin_rescan(_)).Times(0);

  tagimg::RescanArtworkJob job(tagimg::RescanArtworkRequest{kArtworkId});
  tagimg::test::JobContextBuilder context(storage_, services_);
  const auto outcome = run_job(job, context.context());
  ASSERT_FALSE(outcome);
  EXPECT_EQ(outcome.error(), JobError::InvalidArgument);
}

TEST_F(RescanArtworkJobTest, SkipsWriteWhenImageMissing) {
  EXPECT_CALL(*reader_, find_artwork(kArtworkId))
      .WillOnce(Return(ArtworkResult(make_artwork())));
  EXPECT_CALL(*lookup_, find_image_entity_id(kImageId))
      .WillOnce(Return(LookupResult(std::nullopt)));
  EXPECT_CALL(*rescan_, begin_rescan(_)).Times(0);

  tagimg::RescanArtworkJob job(tagimg::RescanArtworkRequest{kArtworkId});
  tagimg::test::JobContextBuilder context(storage_, services_);
  const auto outcome = run_job(job, context.context());
  ASSERT_TRUE(outcome) << tagimg::to_string(outcome.error());

  const auto &result = std::get<AddResult>(*outcome);
  ASSERT_EQ(result.failures.size(), 1U);
  EXPECT_EQ(result.failures[0].error, JobError::EntityNotFound);
  EXPECT_EQ(result.failures[0].image_id, kImageId);
  EXPECT_TRUE(result.artwork_id.empty());
}

TEST_F(RescanArtworkJobTest, SkipsWriteWhenScanFails) {
  // 不准备下载脚本：扫描失败，事务不应开启。
  EXPECT_CALL(*reader_, find_artwork(kArtworkId))
      .WillOnce(Return(ArtworkResult(make_artwork())));
  EXPECT_CALL(*lookup_, find_image_entity_id(kImageId))
      .WillOnce(Return(LookupResult(std::optional<std::string>(kEntityId))));
  EXPECT_CALL(*rescan_, begin_rescan(_)).Times(0);

  tagimg::RescanArtworkJob job(tagimg::RescanArtworkRequest{kArtworkId});
  tagimg::test::JobContextBuilder context(storage_, services_);
  const auto outcome = run_job(job, context.context());
  ASSERT_TRUE(outcome) << tagimg::to_string(outcome.error());

  const auto &result = std::get<AddResult>(*outcome);
  ASSERT_EQ(result.failures.size(), 1U);
  EXPECT_EQ(result.failures[0].error, JobError::DownloadFailed);
  EXPECT_TRUE(result.artwork_id.empty());
}

TEST_F(RescanArtworkJobTest, MapsTransactionFailure) {
  script_image();
  EXPECT_CALL(*reader_, find_artwork(kArtworkId))
      .WillOnce(Return(ArtworkResult(make_artwork())));
  EXPECT_CALL(*lookup_, find_image_entity_id(kImageId))
      .WillOnce(Return(LookupResult(std::optional<std::string>(kEntityId))));

  auto *txn = new tagimg::test::MockRescanTransaction();
  std::unique_ptr<IRescanTransaction> transaction(txn);
  EXPECT_CALL(*rescan_, begin_rescan(kArtworkId)).WillOnce([&]() {
    return RescanOpenResult(std::optional<std::unique_ptr<IRescanTransaction>>(
        std::move(transaction)));
  });
  EXPECT_CALL(*txn, replace_embeddings(_))
      .WillOnce(
          Return(CountResult(tagimg::TagimgRepositoryError::InvalidArgument)));
  // 第一步失败，后续写入与提交都不能执行。
  EXPECT_CALL(*txn, add_scanned_tags(_)).Times(0);
  EXPECT_CALL(*txn, update_image_metadata(_)).Times(0);
  EXPECT_CALL(*txn, commit()).Times(0);

  tagimg::RescanArtworkJob job(tagimg::RescanArtworkRequest{kArtworkId});
  tagimg::test::JobContextBuilder context(storage_, services_);
  const auto outcome = run_job(job, context.context());
  ASSERT_FALSE(outcome);
  EXPECT_EQ(outcome.error(), JobError::InvalidArgument);
}

TEST_F(RescanArtworkJobTest, RejectsInvalidArtworkId) {
  EXPECT_CALL(*reader_, find_artwork(_)).Times(0);

  tagimg::RescanArtworkJob job(tagimg::RescanArtworkRequest{"not-a-uuid"});
  tagimg::test::JobContextBuilder context(storage_, services_);
  const auto outcome = run_job(job, context.context());
  ASSERT_FALSE(outcome);
  EXPECT_EQ(outcome.error(), JobError::InvalidArgument);
}

} // namespace