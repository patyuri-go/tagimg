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
#include "job/add_job.hpp"
#include "job/job.hpp"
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
using tagimg::JobError;
using tagimg::StepResult;
using tagimg::test::ArtworkResult;
using tagimg::test::ExistsResult;
using tagimg::test::FakeDownloadReaderFactory;
using tagimg::test::LookupResult;
using tagimg::test::SavedResult;
using tagimg::test::TempDir;

constexpr char kEntityId[] = "7ec5b000-0000-4000-8000-000000000011";
constexpr char kImageId[] = "7ec5b000-0000-4000-8000-000000000012";
constexpr char kArtworkId[] = "7ec5b000-0000-4000-8000-000000000013";

std::vector<float> unit_embedding() {
  std::vector<float> values(768, 0.0F);
  values[0] = 1.0F;
  return values;
}

// 跑完一个 job：step() 必须一次完成，结果由 take_outcome() 取走。
tagimg::Result<tagimg::JobOutcome, JobError>
run_job(tagimg::Job &job, tagimg::JobContext &context) {
  tagimg::JobWorker worker(context);
  tagimg::JobRun runtime{0, worker};
  EXPECT_EQ(job.step(context, runtime), StepResult::Done);
  return job.take_outcome();
}

class AddJobTest : public ::testing::Test {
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

  void script_image() {
    tagimg::test::MemoryDownloadReader::Options options;
    options.content_type = "image/png";
    options.content_length = png_.size();
    downloader_->push_data(png_string(), options);
  }

  TempDir temp_{"add"};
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

TEST_F(AddJobTest, AddsEntityAndWritesArtwork) {
  script_image();
  EXPECT_CALL(*lookup_, image_exists_by_entity_id(kEntityId))
      .WillOnce(Return(ExistsResult(false)));

  std::optional<tagimg::ArtworkInput> written;
  EXPECT_CALL(*writer_, save_artwork(_))
      .WillOnce([&](const tagimg::ArtworkInput &input) {
        written = input;
        return SavedResult(tagimg::SavedArtwork{kArtworkId, {kImageId}});
      });

  tagimg::AddRequest request;
  request.entity_ids = {kEntityId};
  request.title = "Test artwork";
  request.tag_ids = {"7ec5b000-0000-4000-8000-0000000000aa"};
  tagimg::AddJob job(request);

  tagimg::test::JobContextBuilder context(storage_, services_);
  const auto outcome = run_job(job, context.context());
  ASSERT_TRUE(outcome) << tagimg::to_string(outcome.error());

  const auto &result = std::get<AddResult>(*outcome);
  EXPECT_EQ(result.request.title, "Test artwork");
  ASSERT_EQ(result.scans.size(), 1U);
  EXPECT_EQ(result.scans[0].entity_id, kEntityId);
  EXPECT_TRUE(result.failures.empty());
  EXPECT_EQ(result.artwork_id, kArtworkId);
  ASSERT_EQ(result.image_ids.size(), 1U);
  EXPECT_EQ(result.image_ids[0], kImageId);
  // sunset / girl / rating general，共 3 个标签。
  EXPECT_EQ(result.tag_count, 3U);

  ASSERT_TRUE(written.has_value());
  EXPECT_EQ(written->title, "Test artwork");
  ASSERT_EQ(written->entity_ids.size(), 1U);
  EXPECT_EQ(written->entity_ids[0], kEntityId);
  ASSERT_EQ(written->tag_ids.size(), 1U);
  ASSERT_EQ(written->scanned_tags.size(), 1U);
  EXPECT_EQ(written->scanned_tags[0].size(), 3U);
  ASSERT_EQ(written->embeddings.size(), 1U);
  EXPECT_EQ(written->embeddings[0].size(), 768U);
  ASSERT_EQ(written->metadata.size(), 1U);
  ASSERT_TRUE(written->metadata[0].width.has_value());
  EXPECT_EQ(*written->metadata[0].width, 8);
}

TEST_F(AddJobTest, RejectsMissingTitle) {
  EXPECT_CALL(*writer_, save_artwork(_)).Times(0);

  tagimg::AddRequest request;
  request.entity_ids = {kEntityId};
  tagimg::AddJob job(request);

  tagimg::test::JobContextBuilder context(storage_, services_);
  const auto outcome = run_job(job, context.context());
  ASSERT_FALSE(outcome);
  EXPECT_EQ(outcome.error(), JobError::InvalidArgument);
}

TEST_F(AddJobTest, RejectsEmptyEntities) {
  tagimg::AddRequest request;
  request.title = "Test artwork";
  tagimg::AddJob job(request);

  tagimg::test::JobContextBuilder context(storage_, services_);
  const auto outcome = run_job(job, context.context());
  ASSERT_FALSE(outcome);
  EXPECT_EQ(outcome.error(), JobError::InvalidArgument);
}

TEST_F(AddJobTest, SkipsWriteOnScanFailure) {
  // 不准备下载脚本：open() 返回 ConnectFailed。
  EXPECT_CALL(*writer_, save_artwork(_)).Times(0);

  tagimg::AddRequest request;
  request.entity_ids = {kEntityId};
  request.title = "Test artwork";
  tagimg::AddJob job(request);

  tagimg::test::JobContextBuilder context(storage_, services_);
  const auto outcome = run_job(job, context.context());
  ASSERT_TRUE(outcome) << tagimg::to_string(outcome.error());

  const auto &result = std::get<AddResult>(*outcome);
  ASSERT_EQ(result.failures.size(), 1U);
  EXPECT_EQ(result.failures[0].entity_id, kEntityId);
  EXPECT_EQ(result.failures[0].error, JobError::DownloadFailed);
  EXPECT_TRUE(result.artwork_id.empty());
}

TEST_F(AddJobTest, AbortsOnDuplicateEntity) {
  EXPECT_CALL(*lookup_, image_exists_by_entity_id(kEntityId))
      .WillOnce(Return(ExistsResult(true)));
  EXPECT_CALL(*writer_, save_artwork(_)).Times(0);

  tagimg::AddRequest request;
  request.entity_ids = {kEntityId};
  request.title = "Test artwork";
  tagimg::AddJob job(request);

  tagimg::test::JobContextBuilder context(storage_, services_);
  const auto outcome = run_job(job, context.context());
  ASSERT_FALSE(outcome);
  EXPECT_EQ(outcome.error(), JobError::DuplicateImage);
  EXPECT_TRUE(downloader_->opened().empty());
}

TEST_F(AddJobTest, MapsWriteFailure) {
  script_image();
  EXPECT_CALL(*lookup_, image_exists_by_entity_id(kEntityId))
      .WillOnce(Return(ExistsResult(false)));
  EXPECT_CALL(*writer_, save_artwork(_))
      .WillOnce(Return(SavedResult(tagimg::TagimgRepositoryError::UnknownTag)));

  tagimg::AddRequest request;
  request.entity_ids = {kEntityId};
  request.title = "Test artwork";
  tagimg::AddJob job(request);

  tagimg::test::JobContextBuilder context(storage_, services_);
  const auto outcome = run_job(job, context.context());
  ASSERT_FALSE(outcome);
  EXPECT_EQ(outcome.error(), JobError::UnknownTag);
}

TEST_F(AddJobTest, AddsImageWithoutRescan) {
  // rescan=false 不需要访问存储或 AI，直接写库。
  EXPECT_CALL(*lookup_, find_image_entity_id(_)).Times(0);
  EXPECT_CALL(*health_, check()).Times(0);
  EXPECT_CALL(*writer_, save_artwork_from_images(_))
      .WillOnce([&](const tagimg::ImageArtworkInput &input) {
        EXPECT_EQ(input.title, "Test artwork");
        EXPECT_EQ(input.image_ids.size(), 1U);
        EXPECT_FALSE(input.rescan);
        EXPECT_TRUE(input.scanned_tags.empty());
        EXPECT_TRUE(input.embeddings.empty());
        return SavedResult(tagimg::SavedArtwork{kArtworkId, {kImageId}});
      });

  tagimg::ImageAddRequest request;
  request.image_ids = {kImageId};
  request.title = "Test artwork";
  tagimg::AddJob job(request);

  tagimg::test::JobContextBuilder context(storage_, services_);
  const auto outcome = run_job(job, context.context());
  ASSERT_TRUE(outcome) << tagimg::to_string(outcome.error());

  const auto &result = std::get<AddResult>(*outcome);
  EXPECT_EQ(result.artwork_id, kArtworkId);
  ASSERT_TRUE(result.image_request.has_value());
  EXPECT_EQ(result.image_request->title, "Test artwork");
  EXPECT_TRUE(result.scans.empty());
  EXPECT_TRUE(result.failures.empty());
  EXPECT_EQ(result.tag_count, 0U);
  EXPECT_TRUE(downloader_->opened().empty());
}

TEST_F(AddJobTest, RescansImagesWhenRequested) {
  script_image();
  EXPECT_CALL(*lookup_, find_image_entity_id(kImageId))
      .WillOnce(Return(LookupResult(std::string(kEntityId))));
  EXPECT_CALL(*writer_, save_artwork_from_images(_))
      .WillOnce([&](const tagimg::ImageArtworkInput &input) {
        EXPECT_TRUE(input.rescan);
        EXPECT_EQ(input.image_ids.size(), 1U);
        EXPECT_EQ(input.embeddings.size(), 1U);
        EXPECT_EQ(input.metadata.size(), 1U);
        EXPECT_EQ(input.scanned_tags.size(), 1U);
        return SavedResult(tagimg::SavedArtwork{kArtworkId, {kImageId}});
      });

  tagimg::ImageAddRequest request;
  request.image_ids = {kImageId};
  request.title = "Test artwork";
  request.rescan = true;
  tagimg::AddJob job(request);

  tagimg::test::JobContextBuilder context(storage_, services_);
  const auto outcome = run_job(job, context.context());
  ASSERT_TRUE(outcome) << tagimg::to_string(outcome.error());

  const auto &result = std::get<AddResult>(*outcome);
  EXPECT_EQ(result.artwork_id, kArtworkId);
  ASSERT_EQ(result.scans.size(), 1U);
  EXPECT_EQ(result.scans[0].entity_id, kEntityId);
  EXPECT_EQ(downloader_->opened().size(), 1U);
}

TEST_F(AddJobTest, RecordsMissingImageWhenRescanning) {
  EXPECT_CALL(*lookup_, find_image_entity_id(kImageId))
      .WillOnce(Return(LookupResult(std::nullopt)));
  EXPECT_CALL(*writer_, save_artwork_from_images(_)).Times(0);

  tagimg::ImageAddRequest request;
  request.image_ids = {kImageId};
  request.title = "Test artwork";
  request.rescan = true;
  tagimg::AddJob job(request);

  tagimg::test::JobContextBuilder context(storage_, services_);
  const auto outcome = run_job(job, context.context());
  ASSERT_TRUE(outcome) << tagimg::to_string(outcome.error());

  const auto &result = std::get<AddResult>(*outcome);
  ASSERT_EQ(result.failures.size(), 1U);
  EXPECT_EQ(result.failures[0].error, JobError::EntityNotFound);
  EXPECT_EQ(result.failures[0].image_id, kImageId);
  EXPECT_TRUE(result.artwork_id.empty());
}

} // namespace