#pragma once

#include <optional>
#include <string>
#include <vector>

#include "domain/types.hpp"

namespace tagimg::domain {

// 作品来源。来源记录属于作品，不作为独立聚合根。
// 新建来源时 id 为空；从数据库读取时 id 有值。
struct ArtworkSource {
  std::optional<ArtworkSourceId> id;
  std::string source_name;
  std::optional<std::string> source_url;
  Timestamp created_at;
};

// 已持久化的作品聚合。
//
// image_ids 的顺序就是作品内图片顺序，持久化边界把它映射到
// artwork_images.position；position 为 NULL 的记录排在最后。
// 标签和艺术家只保存 ID，名称等展开数据由读取 DTO 提供。
struct Artwork {
  ArtworkId id;
  std::optional<std::string> title;
  std::optional<std::string> description;
  std::optional<Timestamp> published_at;
  Timestamp created_at;
  Timestamp updated_at;
  std::vector<ImageId> image_ids;
  std::vector<TagId> tag_ids;
  std::vector<ArtistId> artist_ids;
  std::vector<ArtworkSource> sources;
};

// 上传流程中的作品草稿。只包含创建任务时已知的字段；
// 作品级标签、艺术家和来源不参与本迭代的上传流程。
struct NewArtwork {
  std::optional<std::string> title;
  std::optional<std::string> description;
  std::optional<Timestamp> published_at;
};

} // namespace tagimg::domain
