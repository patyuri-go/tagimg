#pragma once

#include <optional>
#include <string>
#include <vector>

#include "db/tagimg_repository.hpp"
#include "domain/image.hpp"

namespace tagimg::graphql_upload {

// createUploadTask 收到的单个标签输入，已完成 GraphQL ID 到文本的转换。
struct UploadTagInputValue {
  std::optional<std::string> id;
  std::optional<std::string> path;
  bool allow_create = false;
};

enum class UploadTagResolveError {
  // 输入本身不合法：id/path 互斥、UUID 格式、路径语义、路径缺失等。
  InvalidArgument,
  // 仓库连接或查询失败；不是调用方的输入问题。
  RepositoryFailed,
};

struct UploadTagResolveErrorInfo {
  UploadTagResolveError code = UploadTagResolveError::InvalidArgument;
  std::string message;
};

struct UploadTagResolveResult {
  // 成功时按输入顺序返回；重复标签保持重复，由写库层去重。
  std::vector<domain::TagRef> tags;
  // 失败时有效。
  std::optional<UploadTagResolveErrorInfo> error;

  [[nodiscard]] bool ok() const noexcept {
    return !error.has_value();
  }
};

// 把标签输入解析成最终 tag id。
//
// - 每个标签必须恰好提供 id 或 path。
// - id 必须是 UUID、不能同时设置 allowCreate，且必须在库中存在。
// - path 用 :: 分隔；每段先 trim，校验非空、<=255、无控制字符，最多 64 段。
// - 同一请求内按规范化 path 去重；重复 path 的 allowCreate 按 AND 合并。
// - 路径逐段解析；缺失且 allowCreate=false 时失败，allowCreate=true
// 时逐段创建。
//
// 标签创建发生在返回之前，后续失败不会回滚已经创建的标签。
[[nodiscard]] UploadTagResolveResult
resolve_upload_tags(const TagimgRepository &repository,
                    const std::vector<UploadTagInputValue> &tags);

} // namespace tagimg::graphql_upload