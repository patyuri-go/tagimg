#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "common/result.hpp"
#include "db/tagimg_types.hpp"

namespace tagimg {

// 任务层需要的图片查询能力。
class IImageLookup {
public:
  virtual ~IImageLookup() = default;

  IImageLookup(const IImageLookup &) = delete;
  IImageLookup &operator=(const IImageLookup &) = delete;
  IImageLookup(IImageLookup &&) = delete;
  IImageLookup &operator=(IImageLookup &&) = delete;

  [[nodiscard]] virtual Result<std::optional<std::string>,
                               TagimgRepositoryError>
  find_image_entity_id(const std::string &image_id) const = 0;

  [[nodiscard]] virtual Result<bool, TagimgRepositoryError>
  image_exists_by_entity_id(const std::string &entity_id) const = 0;

protected:
  IImageLookup() = default;
};

// 任务层需要的作品写入能力。
class IArtworkWriter {
public:
  virtual ~IArtworkWriter() = default;

  IArtworkWriter(const IArtworkWriter &) = delete;
  IArtworkWriter &operator=(const IArtworkWriter &) = delete;
  IArtworkWriter(IArtworkWriter &&) = delete;
  IArtworkWriter &operator=(IArtworkWriter &&) = delete;

  [[nodiscard]] virtual Result<SavedArtwork, TagimgRepositoryError>
  save_artwork(const ArtworkInput &input) const = 0;

  [[nodiscard]] virtual Result<SavedArtwork, TagimgRepositoryError>
  save_artwork_from_images(const ImageArtworkInput &input) const = 0;

protected:
  IArtworkWriter() = default;
};

// 任务层需要的作品读取能力。
class IArtworkReader {
public:
  virtual ~IArtworkReader() = default;

  IArtworkReader(const IArtworkReader &) = delete;
  IArtworkReader &operator=(const IArtworkReader &) = delete;
  IArtworkReader(IArtworkReader &&) = delete;
  IArtworkReader &operator=(IArtworkReader &&) = delete;

  [[nodiscard]] virtual Result<std::optional<ArtworkSummary>,
                               TagimgRepositoryError>
  find_artwork(const std::string &artwork_id) const = 0;

protected:
  IArtworkReader() = default;
};

// 重扫事务只暴露任务层实际使用的写入步骤。
class IRescanTransaction {
public:
  virtual ~IRescanTransaction() = default;

  IRescanTransaction(const IRescanTransaction &) = delete;
  IRescanTransaction &operator=(const IRescanTransaction &) = delete;
  IRescanTransaction(IRescanTransaction &&) = delete;
  IRescanTransaction &operator=(IRescanTransaction &&) = delete;

  [[nodiscard]] virtual Result<std::size_t, TagimgRepositoryError>
  replace_embeddings(const std::vector<ImageEmbeddingInput> &items) = 0;

  [[nodiscard]] virtual Result<std::size_t, TagimgRepositoryError>
  add_scanned_tags(const std::vector<ImageScannedTags> &tags) = 0;

  [[nodiscard]] virtual Result<std::size_t, TagimgRepositoryError>
  update_image_metadata(const std::vector<ImageMetadataInput> &items) = 0;

  [[nodiscard]] virtual Result<void, TagimgRepositoryError> commit() = 0;

protected:
  IRescanTransaction() = default;
};

// 任务层打开作品重扫事务的入口。
class IArtworkRescanSession {
public:
  virtual ~IArtworkRescanSession() = default;

  IArtworkRescanSession(const IArtworkRescanSession &) = delete;
  IArtworkRescanSession &operator=(const IArtworkRescanSession &) = delete;
  IArtworkRescanSession(IArtworkRescanSession &&) = delete;
  IArtworkRescanSession &operator=(IArtworkRescanSession &&) = delete;

  [[nodiscard]] virtual Result<
      std::optional<std::unique_ptr<IRescanTransaction>>, TagimgRepositoryError>
  begin_rescan(const std::string &artwork_id) const = 0;

protected:
  IArtworkRescanSession() = default;
};

} // namespace tagimg
