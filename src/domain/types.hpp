#pragma once

#include <chrono>
#include <compare>
#include <string>

namespace tagimg::domain {

// 领域层统一使用强类型 ID，避免把不同实体的 ID 混用。
// 值本身是 UUID 字符串；UUID 格式校验放在持久化边界完成。
struct ArtworkId {
  std::string value;

  auto operator<=>(const ArtworkId &) const = default;
};

struct ImageId {
  std::string value;

  auto operator<=>(const ImageId &) const = default;
};

struct TagId {
  std::string value;

  auto operator<=>(const TagId &) const = default;
};

struct ArtistId {
  std::string value;

  auto operator<=>(const ArtistId &) const = default;
};

struct ArtworkSourceId {
  std::string value;

  auto operator<=>(const ArtworkSourceId &) const = default;
};

// 外部实体库 ID。图片上传到后端存储后，由存储服务返回该 ID。
struct EntityId {
  std::string value;

  auto operator<=>(const EntityId &) const = default;
};

// 时间语义与数据库列保持一致：
// - Timestamp 对应 TIMESTAMPTZ，表示 UTC 瞬间；
// - LocalDateTime 对应 TIMESTAMP，表示相机记录的本地墙上时间，不做时区换算。
using Timestamp = std::chrono::sys_seconds;
using LocalDateTime = std::chrono::local_seconds;

// 单帧图片尺寸。不变量：width > 0 且 height > 0。
// 领域类型不抛异常，创建入口负责校验该不变量。
struct ImageDimensions {
  int width;
  int height;

  auto operator<=>(const ImageDimensions &) const = default;
};

} // namespace tagimg::domain
