#pragma once

#include <optional>
#include <string>
#include <vector>

#include "domain/types.hpp"

namespace tagimg::domain {

// 已持久化的图片实体。
//
// entity_id 指向外部实体库；尚未映射到外部实体时为空。
// dimensions 为空表示宽高未知；宽高要么同时存在，要么同时缺失。
// 该实体不反向保存 artwork_ids，避免作品与图片之间形成循环引用；
// 图片所属作品由读取 DTO 提供。
struct Image {
  ImageId id;
  std::optional<EntityId> entity_id;
  std::optional<ImageDimensions> dimensions;
  std::optional<int> frame_count;
  std::optional<std::string> mime_type;
  std::optional<LocalDateTime> taken_at;
  std::optional<Timestamp> scan_at;
  Timestamp created_at;
  std::vector<TagId> tag_ids;
};

// 图片草稿中的一个标签引用。
//
// id 有值表示引用已有标签；id 为空表示新标签，此时 name 和 category
// 必须非空，由数据库写入层在同一事务中解析或创建。
struct TagRef {
  std::optional<TagId> id;
  std::string name;
  std::string category;
};

// 上传流程中的图片草稿。
//
// NewImage 是上传/入库草稿，不包含由数据库生成的 ImageId 和 created_at。
// tags 同时承载调用方指定的标签和 AI 扫描产生的标签，二者不做区分；
// 已有标签用 id，新标签用 name/category。entity_id、元数据和 embedding
// 在扫描/上传阶段回填，创建任务时可为空。
struct NewImage {
  std::vector<TagRef> tags;
  std::optional<ImageDimensions> dimensions;
  // 存储上传完成后回填；上传入库时必须存在。
  std::optional<EntityId> entity_id;
  std::optional<int> frame_count;
  std::optional<std::string> mime_type;
  std::optional<LocalDateTime> taken_at;
  std::optional<Timestamp> scan_at;
  // Chinese-CLIP 图像向量，768 维；上传入库时必须存在。
  std::optional<std::vector<float>> embedding;
};

} // namespace tagimg::domain
