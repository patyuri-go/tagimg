#pragma once

#include <vector>

#include "common/result.hpp"
#include "db/tagimg_types.hpp"
#include "domain/artwork.hpp"
#include "domain/image.hpp"

namespace tagimg {

// 一次上传完成后的作品入库输入。
//
// images 的顺序就是作品内图片顺序。每张 NewImage 的 entity_id 必须已由
// 存储层回填；元数据和 embedding 由扫描阶段回填。数据库层生成图片 ID 和
// 时间戳，并在同一事务内解析 tags 中的新标签。
struct UploadedArtworkInput {
  domain::NewArtwork artwork;
  std::vector<domain::NewImage> images;
};

// 上传流程专用的作品写入能力。
//
// 与 IArtworkWriter 分开，是因为上传输入需要携带每张图片的存储 entity_id、
// 扫描元数据、embedding 和统一标签引用，并且必须在一个事务内完成。
class IUploadedArtworkWriter {
public:
  virtual ~IUploadedArtworkWriter() = default;

  IUploadedArtworkWriter(const IUploadedArtworkWriter &) = delete;
  IUploadedArtworkWriter &operator=(const IUploadedArtworkWriter &) = delete;
  IUploadedArtworkWriter(IUploadedArtworkWriter &&) = delete;
  IUploadedArtworkWriter &operator=(IUploadedArtworkWriter &&) = delete;

  [[nodiscard]] virtual Result<SavedArtwork, TagimgRepositoryError>
  save_uploaded_artwork(const UploadedArtworkInput &input) const = 0;

protected:
  IUploadedArtworkWriter() = default;
};

} // namespace tagimg
