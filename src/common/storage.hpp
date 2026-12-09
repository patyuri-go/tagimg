#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace tagimg {

// 外部存储服务的地址。图片原始内容统一从
// {scheme}://{host}:{port}/api/entities/{entityId}/content 读取。
struct StorageConfig {
  std::string scheme = "http";
  std::string host;
  std::uint16_t port = 5666;
  // 可选；为空表示上传功能不可用。
  std::string storage_id;
  std::uint32_t connect_timeout_seconds = 10;
  std::uint32_t total_timeout_seconds = 300;
  std::size_t max_upload_bytes = 32 * 1024 * 1024;
};

// 拼出存储服务根地址 {scheme}://{host}:{port}。
[[nodiscard]] std::string storage_base_url(const StorageConfig &storage);

// 拼出实体内容的绝对 URL。entity_id 必须先通过 UUID 校验。
[[nodiscard]] std::string entity_content_url(const StorageConfig &storage,
                                             std::string_view entity_id);

} // namespace tagimg
