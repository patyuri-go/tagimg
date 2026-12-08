#include "ai/tagger.hpp"
#include "ai/ai_limits.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

namespace tagimg {
namespace {

std::string normalize_endpoint(std::string endpoint) {
  while (!endpoint.empty() && endpoint.back() == '/') {
    endpoint.pop_back();
  }
  if (endpoint.rfind("http://", 0) != 0 && endpoint.rfind("https://", 0) != 0) {
    throw std::invalid_argument(
        "tagger endpoint must start with http:// or https://");
  }

  const auto scheme_end = endpoint.find("://");
  if (endpoint.find('/', scheme_end + 3) != std::string::npos) {
    throw std::invalid_argument("tagger endpoint must not contain a path");
  }
  return endpoint;
}

bool parse_tags(const nlohmann::json &root, const char *key,
                std::vector<TagScore> &output) {
  const auto tags = root.find(key);
  if (tags == root.end() || !tags->is_array()) {
    return false;
  }

  std::vector<TagScore> parsed;
  parsed.reserve(tags->size());
  for (const auto &tag : *tags) {
    if (!tag.is_object()) {
      return false;
    }
    const auto name = tag.find("name");
    const auto score = tag.find("score");
    if (name == tag.end() || score == tag.end() || !name->is_string() ||
        !score->is_number()) {
      return false;
    }
    parsed.push_back({name->get<std::string>(), score->get<float>()});
  }
  output = std::move(parsed);
  return true;
}

// 把 sidecar 的 HTTP 响应解析成 TaggingResult；与 tag_bytes 共用。
TaggerResult parse_tag_response(int status, std::string_view body) {
  if (status == 400) {
    return TaggerResult::err(TaggerError::InvalidImage);
  }
  if (status == 413) {
    return TaggerResult::err(TaggerError::ImageTooLarge);
  }
  if (status == 503) {
    return TaggerResult::err(TaggerError::SidecarUnavailable);
  }
  if (status < 200 || status >= 300) {
    return TaggerResult::err(TaggerError::HttpError);
  }

  TaggingResult result;
  try {
    const nlohmann::json root = nlohmann::json::parse(body.begin(), body.end());
    if (!root.is_object() || !parse_tags(root, "general", result.general) ||
        !parse_tags(root, "character", result.character) ||
        !parse_tags(root, "rating", result.rating)) {
      return TaggerResult::err(TaggerError::InvalidResponse);
    }
  } catch (const nlohmann::json::exception &) {
    return TaggerResult::err(TaggerError::InvalidResponse);
  }
  return TaggerResult::ok(std::move(result));
}

// 上传错误映射到现有的 tagger 错误，保持调用方行为不变。
std::optional<TaggerError> map_upload_error(io::HttpUploadError error) {
  switch (error) {
  case io::HttpUploadError::InvalidArgument:
    return TaggerError::InvalidImage;
  case io::HttpUploadError::ConnectFailed:
    return TaggerError::SidecarUnavailable;
  case io::HttpUploadError::Timeout:
    return TaggerError::Timeout;
  case io::HttpUploadError::HttpError:
    return TaggerError::HttpError;
  case io::HttpUploadError::ReadFailed:
    return TaggerError::FileReadError;
  case io::HttpUploadError::ResponseFailed:
    return TaggerError::InvalidResponse;
  }
  return TaggerError::InvalidResponse;
}

} // namespace

std::string_view to_string(TaggerError error) noexcept {
  switch (error) {
  case TaggerError::SidecarUnavailable:
    return "SidecarUnavailable";
  case TaggerError::Timeout:
    return "Timeout";
  case TaggerError::InvalidImage:
    return "InvalidImage";
  case TaggerError::ImageTooLarge:
    return "ImageTooLarge";
  case TaggerError::HttpError:
    return "HttpError";
  case TaggerError::InvalidResponse:
    return "InvalidResponse";
  case TaggerError::FileReadError:
    return "FileReadError";
  }
  return "Unknown";
}

WdTagger::WdTagger(std::string endpoint, float threshold,
                   std::chrono::milliseconds timeout)
    : endpoint_(normalize_endpoint(std::move(endpoint))), threshold_(threshold),
      timeout_(timeout), loop_thread_("tagimg-ai-client") {
  if (timeout_.count() <= 0) {
    throw std::invalid_argument("tagger timeout must be positive");
  }
  if (!(threshold_ >= 0.0F && threshold_ <= 1.0F)) {
    throw std::invalid_argument("tagger threshold must be in [0, 1]");
  }

  loop_thread_.run();
  client_ =
      drogon::HttpClient::newHttpClient(endpoint_, loop_thread_.getLoop());
  if (!client_) {
    throw std::runtime_error("failed to create tagger HTTP client");
  }
}

TaggerResult WdTagger::tag_file(const std::filesystem::path &path) const {
  std::error_code error;
  const auto size = std::filesystem::file_size(path, error);
  if (error) {
    return TaggerResult::err(TaggerError::FileReadError);
  }
  if (size > kMaxAiImageBytes) {
    return TaggerResult::err(TaggerError::ImageTooLarge);
  }
  if (size == 0) {
    return TaggerResult::err(TaggerError::InvalidImage);
  }

  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return TaggerResult::err(TaggerError::FileReadError);
  }

  std::vector<std::byte> bytes(static_cast<std::size_t>(size));
  input.read(reinterpret_cast<char *>(bytes.data()),
             static_cast<std::streamsize>(bytes.size()));
  if (input.gcount() != static_cast<std::streamsize>(bytes.size())) {
    return TaggerResult::err(TaggerError::FileReadError);
  }
  return tag_bytes(bytes);
}

TaggerResult WdTagger::tag_bytes(std::span<const std::byte> bytes) const {
  if (bytes.empty()) {
    return TaggerResult::err(TaggerError::InvalidImage);
  }
  if (bytes.size() > kMaxAiImageBytes) {
    return TaggerResult::err(TaggerError::ImageTooLarge);
  }
  if (!client_) {
    return TaggerResult::err(TaggerError::SidecarUnavailable);
  }

  auto request = drogon::HttpRequest::newHttpRequest();
  request->setMethod(drogon::Post);
  request->setPath("/v1/tag/image");
  request->setQueryParameter("threshold", std::to_string(threshold_));
  request->setContentTypeCode(drogon::CT_APPLICATION_OCTET_STREAM);
  request->setBody(
      std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size()));

  const double timeout_seconds =
      std::chrono::duration<double>(timeout_).count();
  const auto [request_result, response] =
      client_->sendRequest(request, timeout_seconds);

  switch (request_result) {
  case drogon::ReqResult::Ok:
    break;
  case drogon::ReqResult::Timeout:
    return TaggerResult::err(TaggerError::Timeout);
  case drogon::ReqResult::BadServerAddress:
  case drogon::ReqResult::NetworkFailure:
    return TaggerResult::err(TaggerError::SidecarUnavailable);
  case drogon::ReqResult::BadResponse:
    return TaggerResult::err(TaggerError::InvalidResponse);
  case drogon::ReqResult::HandshakeError:
  case drogon::ReqResult::InvalidCertificate:
  case drogon::ReqResult::EncryptionFailure:
    return TaggerResult::err(TaggerError::HttpError);
  }

  if (!response) {
    return TaggerResult::err(TaggerError::InvalidResponse);
  }

  const int status = static_cast<int>(response->statusCode());
  return parse_tag_response(status, response->getBody());
}

TaggerResult WdTagger::tag_stream(io::IByteReader &reader,
                                  std::size_t total_bytes) const {
  if (total_bytes > kMaxAiImageBytes) {
    return TaggerResult::err(TaggerError::ImageTooLarge);
  }
  if (!ensure_uploader()) {
    return TaggerResult::err(TaggerError::SidecarUnavailable);
  }

  // sidecar 用 threshold 查询参数控制置信度，没有单独的请求头约定。
  const std::string url =
      endpoint_ + "/v1/tag/image?threshold=" + std::to_string(threshold_);
  const std::array<std::string, 1> headers{
      "Content-Type: application/octet-stream"};

  io::HttpUploadOptions options;
  options.connect_timeout_seconds = 10;
  options.total_timeout_seconds = static_cast<std::uint32_t>(
      std::max<std::int64_t>(1, (timeout_.count() + 999) / 1000));

  auto uploaded = uploader_->upload(url, headers, reader, total_bytes, options);
  if (!uploaded) {
    return TaggerResult::err(map_upload_error(uploaded.error())
                                 .value_or(TaggerError::InvalidResponse));
  }

  return parse_tag_response(uploaded->http_status, uploaded->body);
}

void WdTagger::set_uploader(std::unique_ptr<io::IHttpUploader> uploader) {
  std::lock_guard lock(uploader_mutex_);
  uploader_ = std::move(uploader);
}

bool WdTagger::ensure_uploader() const {
  std::lock_guard lock(uploader_mutex_);
  if (!uploader_) {
    uploader_ = io::make_http_uploader();
  }
  return uploader_ != nullptr;
}

} // namespace tagimg
