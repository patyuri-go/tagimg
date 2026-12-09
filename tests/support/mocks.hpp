#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <gmock/gmock.h>

#include "ai/clip_embedder_interface.hpp"
#include "ai/health_interface.hpp"
#include "ai/tagger_interface.hpp"
#include "db/tagimg_repository_interface.hpp"
#include "db/uploaded_artwork_writer.hpp"

namespace tagimg::test {

// 任务层四个仓库接口 + 重扫事务的 gmock 替身。
//
// 接口方法都是 [[nodiscard]]，mock 不额外加 nodiscard 以免 EXPECT_CALL
// 产生告警；返回值类型用 using 别名避免宏参数里的逗号。
using LookupResult = Result<std::optional<std::string>, TagimgRepositoryError>;
using ExistsResult = Result<bool, TagimgRepositoryError>;
using SavedResult = Result<SavedArtwork, TagimgRepositoryError>;
using UploadedSavedResult = Result<SavedArtwork, TagimgRepositoryError>;
using ArtworkResult =
    Result<std::optional<ArtworkSummary>, TagimgRepositoryError>;
using CountResult = Result<std::size_t, TagimgRepositoryError>;
using VoidResult = Result<void, TagimgRepositoryError>;
using RescanOpenResult =
    Result<std::optional<std::unique_ptr<IRescanTransaction>>,
           TagimgRepositoryError>;

class MockImageLookup : public IImageLookup {
public:
  MOCK_METHOD(LookupResult, find_image_entity_id, (const std::string &image_id),
              (const, override));
  MOCK_METHOD(ExistsResult, image_exists_by_entity_id,
              (const std::string &entity_id), (const, override));
};

class MockArtworkWriter : public IArtworkWriter {
public:
  MOCK_METHOD(SavedResult, save_artwork, (const ArtworkInput &input),
              (const, override));
  MOCK_METHOD(SavedResult, save_artwork_from_images,
              (const ImageArtworkInput &input), (const, override));
};

class MockArtworkReader : public IArtworkReader {
public:
  MOCK_METHOD(ArtworkResult, find_artwork, (const std::string &artwork_id),
              (const, override));
};

class MockUploadedArtworkWriter : public IUploadedArtworkWriter {
public:
  MOCK_METHOD(UploadedSavedResult, save_uploaded_artwork,
              (const UploadedArtworkInput &input), (const, override));
};

class MockRescanTransaction : public IRescanTransaction {
public:
  MOCK_METHOD(CountResult, replace_embeddings,
              (const std::vector<ImageEmbeddingInput> &items), (override));
  MOCK_METHOD(CountResult, add_scanned_tags,
              (const std::vector<ImageScannedTags> &tags), (override));
  MOCK_METHOD(CountResult, update_image_metadata,
              (const std::vector<ImageMetadataInput> &items), (override));
  MOCK_METHOD(VoidResult, commit, (), (override));
};

class MockArtworkRescanSession : public IArtworkRescanSession {
public:
  MOCK_METHOD(RescanOpenResult, begin_rescan, (const std::string &artwork_id),
              (const, override));
};

class MockTagger : public ITagger {
public:
  MOCK_METHOD(TaggerResult, tag_stream,
              (io::IByteReader & reader, std::size_t total_bytes),
              (const, override));
};

class MockClipEmbedder : public IClipEmbedder {
public:
  MOCK_METHOD(EmbedderResult, embed_stream,
              (io::IByteReader & reader, std::size_t total_bytes),
              (const, override));
};

class MockAiHealth : public IAiHealth {
public:
  MOCK_METHOD(AiHealthResult, check, (), (const, override));
};

} // namespace tagimg::test