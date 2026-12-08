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

// 上传流程中的图片草稿。
// tag_ids 是调用方指定的已有标签；AI 扫描标签在提交阶段产生。
struct NewImage {
  std::vector<TagId> tag_ids;
  std::optional<ImageDimensions> dimensions;
};

} // namespace tagimg::domain
