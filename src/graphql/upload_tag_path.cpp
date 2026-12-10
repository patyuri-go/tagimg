#include "graphql/upload_tag_path.hpp"

#include <cstddef>
#include <map>
#include <set>
#include <string_view>
#include <utility>

#include "common/uuid.hpp"
#include "common/validation.hpp"
#include "db/tagimg_types.hpp"

namespace tagimg::graphql_upload {
namespace {

constexpr std::size_t kMaxUploadTagPathSegments = 64;

bool is_ascii_space(unsigned char value) {
  return value == ' ' || value == '\t' || value == '\n' || value == '\r' ||
         value == '\f' || value == '\v';
}

std::string trim_ascii(std::string_view text) {
  while (!text.empty() &&
         is_ascii_space(static_cast<unsigned char>(text.front()))) {
    text.remove_prefix(1);
  }
  while (!text.empty() &&
         is_ascii_space(static_cast<unsigned char>(text.back()))) {
    text.remove_suffix(1);
  }
  return std::string(text);
}

bool has_control_char(std::string_view text) {
  for (std::size_t index = 0; index < text.size(); ++index) {
    const unsigned char byte = static_cast<unsigned char>(text[index]);
    if (byte < 0x20 || byte == 0x7F) {
      return true;
    }
    // UTF-8 编码的 C1 控制字符：C2 80..9F。
    if (byte == 0xC2 && index + 1 < text.size()) {
      const unsigned char next = static_cast<unsigned char>(text[index + 1]);
      if (next >= 0x80 && next <= 0x9F) {
        return true;
      }
    }
  }
  return false;
}

// 规范化并校验一段标签路径；失败时把可读原因写进 message。
bool normalize_tag_path(std::string_view path,
                        std::vector<std::string> &segments,
                        std::string &message) {
  segments.clear();
  if (path.empty()) {
    message = "tag path must not be empty";
    return false;
  }

  std::size_t start = 0;
  for (;;) {
    const std::size_t end = path.find("::", start);
    std::string segment = trim_ascii(path.substr(
        start,
        end == std::string_view::npos ? std::string_view::npos : end - start));
    if (segment.empty()) {
      message = "tag path must not be empty";
      return false;
    }
    if (utf8_length(segment) > kMaxTagNameLength) {
      message = "tag path segment must be at most " +
                std::to_string(kMaxTagNameLength) + " characters";
      return false;
    }
    if (has_control_char(segment)) {
      message = "tag path must not contain control characters";
      return false;
    }
    segments.push_back(std::move(segment));
    if (end == std::string_view::npos) {
      break;
    }
    start = end + 2;
  }

  if (segments.size() > kMaxUploadTagPathSegments) {
    message = "tag path must contain at most " +
              std::to_string(kMaxUploadTagPathSegments) + " segments";
    return false;
  }
  return true;
}

UploadTagResolveResult invalid(std::string message) {
  UploadTagResolveResult result;
  result.error = UploadTagResolveErrorInfo{
      UploadTagResolveError::InvalidArgument, std::move(message)};
  return result;
}

UploadTagResolveResult repository_failed() {
  UploadTagResolveResult result;
  result.error = UploadTagResolveErrorInfo{
      UploadTagResolveError::RepositoryFailed, "database query failed"};
  return result;
}

std::string join_path(const std::string &prefix, const std::string &segment) {
  if (prefix.empty()) {
    return segment;
  }
  return prefix + "::" + segment;
}

// 逐段解析一条唯一路径。解析成功的每个前缀都写入 resolved_prefixes，
// 后续路径可以直接复用同一父级下的标签 id。
bool resolve_path(const TagimgRepository &repository,
                  const std::vector<std::string> &segments, bool allow_create,
                  std::map<std::string, std::string> &resolved_prefixes,
                  std::string &resolved_id, std::string &message) {
  std::optional<std::string> parent_id;
  std::string prefix;
  for (const std::string &segment : segments) {
    prefix = join_path(prefix, segment);

    const auto cached = resolved_prefixes.find(prefix);
    if (cached != resolved_prefixes.end()) {
      parent_id = cached->second;
      continue;
    }

    const auto found = repository.find_tag_by_path(prefix);
    if (found.has_error()) {
      return false;
    }
    const TagPathLookupResult &lookup = found.value();
    if (lookup.status == TagPathLookupStatus::Ambiguous) {
      message = "tag path is ambiguous: " + prefix;
      return false;
    }

    std::string tag_id;
    if (lookup.status == TagPathLookupStatus::Found) {
      tag_id = lookup.tag_id;
    } else {
      if (!allow_create) {
        message = "tag path not found: " + prefix;
        return false;
      }

      TagCreateInput create;
      create.name = segment;
      create.parent_id = parent_id;
      const auto created = repository.create_tag(create);
      if (created.has_value()) {
        tag_id = created.value().id;
      } else if (created.error() == TagimgRepositoryError::TagNameConflict) {
        // 并发创建冲突：按同一路径重查并复用。
        const auto again = repository.find_tag_by_path(prefix);
        if (again.has_error()) {
          return false;
        }
        const TagPathLookupResult &retry = again.value();
        if (retry.status == TagPathLookupStatus::Ambiguous) {
          message = "tag path is ambiguous: " + prefix;
          return false;
        }
        if (retry.status != TagPathLookupStatus::Found) {
          message = "failed to create tag at path " + prefix;
          return false;
        }
        tag_id = retry.tag_id;
      } else if (created.error() == TagimgRepositoryError::ConnectionFailed ||
                 created.error() == TagimgRepositoryError::QueryFailed) {
        return false;
      } else {
        message = "failed to create tag at path " + prefix;
        return false;
      }
    }

    resolved_prefixes.emplace(prefix, tag_id);
    parent_id = std::move(tag_id);
  }

  resolved_id = std::move(*parent_id);
  return true;
}

} // namespace

UploadTagResolveResult
resolve_upload_tags(const TagimgRepository &repository,
                    const std::vector<UploadTagInputValue> &tags) {
  struct ParsedTag {
    std::optional<std::string> id;
    std::optional<std::string> normalized_path;
    bool allow_create = false;
  };

  std::vector<ParsedTag> parsed;
  parsed.reserve(tags.size());

  // 第一遍：只做语法校验与规范化，不碰数据库。
  std::map<std::string, bool> path_allow_create;
  std::vector<std::string> path_order;
  std::set<std::string> known_ids;

  for (const UploadTagInputValue &tag : tags) {
    const bool has_id = tag.id.has_value();
    const bool has_path = tag.path.has_value();
    if (has_id == has_path) {
      return invalid("tag must have exactly one of id or path");
    }

    ParsedTag item;
    if (has_id) {
      if (tag.allow_create) {
        return invalid("tag with id must not set allowCreate");
      }
      if (!is_uuid(*tag.id)) {
        return invalid("tag id must be a valid uuid");
      }
      item.id = *tag.id;
      known_ids.insert(*tag.id);
    } else {
      std::vector<std::string> segments;
      std::string message;
      if (!normalize_tag_path(*tag.path, segments, message)) {
        return invalid(std::move(message));
      }
      item.normalized_path = segments.front();
      for (std::size_t index = 1; index < segments.size(); ++index) {
        item.normalized_path->append("::");
        item.normalized_path->append(segments[index]);
      }
      item.allow_create = tag.allow_create;

      const auto [iterator, inserted] = path_allow_create.try_emplace(
          *item.normalized_path, item.allow_create);
      if (inserted) {
        path_order.push_back(*item.normalized_path);
      } else {
        iterator->second = iterator->second && item.allow_create;
      }
    }
    parsed.push_back(std::move(item));
  }

  // 第二遍：校验 id 存在性。
  for (const std::string &tag_id : known_ids) {
    const auto exists = repository.tag_exists(tag_id);
    if (exists.has_error()) {
      switch (exists.error()) {
      case TagimgRepositoryError::InvalidArgument:
        return invalid("tag id must be a valid uuid");
      case TagimgRepositoryError::ConnectionFailed:
      case TagimgRepositoryError::QueryFailed:
        return repository_failed();
      default:
        return invalid("failed to query tag id: " + tag_id);
      }
    }
    if (!exists.value()) {
      return invalid("tag id does not exist: " + tag_id);
    }
  }

  // 第三遍：按首次出现顺序解析路径；同一路径只解析/创建一次。
  std::map<std::string, std::string> resolved_paths;
  std::map<std::string, std::string> resolved_prefixes;
  for (const std::string &path : path_order) {
    const bool allow_create = path_allow_create.at(path);

    std::vector<std::string> segments;
    std::string message;
    if (!normalize_tag_path(path, segments, message)) {
      return invalid(std::move(message));
    }

    std::string tag_id;
    if (!resolve_path(repository, segments, allow_create, resolved_prefixes,
                      tag_id, message)) {
      if (!message.empty()) {
        return invalid(std::move(message));
      }
      return repository_failed();
    }
    resolved_paths.emplace(path, std::move(tag_id));
  }

  // 第四遍：按输入原顺序映射回 tag id。
  UploadTagResolveResult result;
  result.tags.reserve(parsed.size());
  for (const ParsedTag &item : parsed) {
    std::string tag_id;
    if (item.id) {
      tag_id = *item.id;
    } else {
      const auto found = resolved_paths.find(*item.normalized_path);
      if (found == resolved_paths.end()) {
        return invalid("tag path not found: " + *item.normalized_path);
      }
      tag_id = found->second;
    }
    result.tags.push_back(
        domain::TagRef{domain::TagId{std::move(tag_id)}, "", ""});
  }
  return result;
}

} // namespace tagimg::graphql_upload