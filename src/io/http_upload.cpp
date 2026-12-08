#include "io/http_upload.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <curl/curl.h>

namespace tagimg::io {
namespace {

std::once_flag g_curl_init_once;
CURLcode g_curl_init_result = CURLE_FAILED_INIT;

void ensure_curl_initialized() {
  std::call_once(g_curl_init_once, [] {
    g_curl_init_result = curl_global_init(CURL_GLOBAL_DEFAULT);
  });
}

bool is_http_url(std::string_view url) {
  return url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0;
}

HttpUploadError map_curl_error(CURLcode code) {
  switch (code) {
  case CURLE_OK:
    return HttpUploadError::InvalidArgument;
  case CURLE_COULDNT_CONNECT:
  case CURLE_COULDNT_RESOLVE_HOST:
  case CURLE_COULDNT_RESOLVE_PROXY:
  case CURLE_SSL_CONNECT_ERROR:
  case CURLE_SSL_CACERT_BADFILE:
  case CURLE_SSL_CERTPROBLEM:
  case CURLE_SSL_CIPHER:
  case CURLE_PEER_FAILED_VERIFICATION:
    return HttpUploadError::ConnectFailed;
  case CURLE_OPERATION_TIMEDOUT:
    return HttpUploadError::Timeout;
  case CURLE_HTTP_RETURNED_ERROR:
    return HttpUploadError::HttpError;
  case CURLE_ABORTED_BY_CALLBACK:
  case CURLE_WRITE_ERROR:
    return HttpUploadError::ReadFailed;
  default:
    return HttpUploadError::ConnectFailed;
  }
}

// 每个请求的上下文，由 curl 回调读取。
struct UploadContext {
  IByteReader *reader = nullptr;
  std::size_t total_bytes = 0;
  std::uint64_t uploaded = 0;
  std::string body;
  std::string content_type;
  std::size_t max_response_bytes = 0;
  bool read_failed = false;
  bool response_failed = false;
  bool too_large = false;
};

std::size_t read_callback(char *buffer, std::size_t size, std::size_t nmemb,
                          void *user_data) {
  auto *context = static_cast<UploadContext *>(user_data);
  const std::size_t capacity = size * nmemb;
  if (capacity == 0) {
    return 0;
  }
  auto read = context->reader->read(
      std::span<std::byte>(reinterpret_cast<std::byte *>(buffer), capacity));
  if (!read) {
    context->read_failed = true;
    return CURL_READFUNC_ABORT;
  }
  // 已知总长度时不允许超过它，避免服务端按 Content-Length 截断。
  if (context->total_bytes != 0 &&
      context->uploaded + *read > context->total_bytes) {
    const std::size_t allowed =
        static_cast<std::size_t>(context->total_bytes - context->uploaded);
    context->uploaded = context->total_bytes;
    return allowed;
  }
  context->uploaded += *read;
  return *read;
}

std::size_t write_callback(char *data, std::size_t size, std::size_t nmemb,
                           void *user_data) {
  auto *context = static_cast<UploadContext *>(user_data);
  const std::size_t length = size * nmemb;
  if (context->body.size() + length > context->max_response_bytes) {
    context->too_large = true;
    return 0;
  }
  context->body.append(data, length);
  return length;
}

std::size_t header_callback(char *data, std::size_t size, std::size_t nmemb,
                            void *user_data) {
  auto *context = static_cast<UploadContext *>(user_data);
  const std::size_t length = size * nmemb;
  const std::string_view line(data, length);
  constexpr std::string_view prefix = "content-type:";
  if (line.size() > prefix.size()) {
    std::string lower;
    lower.reserve(prefix.size());
    for (std::size_t i = 0; i < prefix.size(); ++i) {
      lower.push_back(
          static_cast<char>(std::tolower(static_cast<unsigned char>(line[i]))));
    }
    if (lower == prefix) {
      std::string_view value = line.substr(prefix.size());
      while (!value.empty() &&
             (value.front() == ' ' || value.front() == '\t')) {
        value.remove_prefix(1);
      }
      while (!value.empty() && (value.back() == '\r' || value.back() == '\n' ||
                                value.back() == ' ')) {
        value.remove_suffix(1);
      }
      context->content_type = std::string(value);
    }
  }
  (void)context;
  return length;
}

class CurlHttpUploader final : public IHttpUploader {
public:
  [[nodiscard]] Result<HttpUploadResult, HttpUploadError>
  request(HttpMethod method, std::string_view url,
          std::span<const std::string> headers, IByteReader &reader,
          std::size_t total_bytes,
          const HttpUploadOptions &options) override {
    if (!is_http_url(url) || false) {
      return HttpUploadError::InvalidArgument;
    }
    ensure_curl_initialized();
    if (g_curl_init_result != CURLE_OK) {
      return HttpUploadError::ConnectFailed;
    }

    CURL *handle = curl_easy_init();
    if (handle == nullptr) {
      return HttpUploadError::ConnectFailed;
    }

    UploadContext context;
    context.reader = &reader;
    context.total_bytes = total_bytes;
    context.max_response_bytes = options.max_response_bytes;

    UploadContext *context_ptr = &context;
    curl_slist *header_list = nullptr;
    for (const auto &header : headers) {
      header_list = curl_slist_append(header_list, header.c_str());
    }

    const std::string url_copy(url);
    bool configured =
        curl_easy_setopt(handle, CURLOPT_URL, url_copy.c_str()) == CURLE_OK &&
        curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L) == CURLE_OK &&
        curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT,
                         static_cast<long>(options.connect_timeout_seconds)) ==
            CURLE_OK &&
        curl_easy_setopt(handle, CURLOPT_TIMEOUT,
                         static_cast<long>(options.total_timeout_seconds)) ==
            CURLE_OK &&
        curl_easy_setopt(handle, CURLOPT_READFUNCTION, &read_callback) ==
            CURLE_OK &&
        curl_easy_setopt(handle, CURLOPT_READDATA, context_ptr) == CURLE_OK &&
        curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, &write_callback) ==
            CURLE_OK &&
        curl_easy_setopt(handle, CURLOPT_WRITEDATA, context_ptr) == CURLE_OK &&
        curl_easy_setopt(handle, CURLOPT_HEADERFUNCTION, &header_callback) ==
            CURLE_OK &&
        curl_easy_setopt(handle, CURLOPT_HEADERDATA, context_ptr) == CURLE_OK &&
        curl_easy_setopt(handle, CURLOPT_USERAGENT, "tagimg/0.1") == CURLE_OK;

    if (method == HttpMethod::Post) {
      configured =
          configured &&
          curl_easy_setopt(handle, CURLOPT_POST, 1L) == CURLE_OK;
    } else {
      configured =
          configured &&
          curl_easy_setopt(handle, CURLOPT_UPLOAD, 1L) == CURLE_OK;
    }

    if (total_bytes > 0) {
      if (method == HttpMethod::Post) {
        configured =
            configured &&
            curl_easy_setopt(handle, CURLOPT_POSTFIELDSIZE_LARGE,
                             static_cast<curl_off_t>(total_bytes)) == CURLE_OK;
      } else {
        configured =
            configured &&
            curl_easy_setopt(handle, CURLOPT_INFILESIZE_LARGE,
                             static_cast<curl_off_t>(total_bytes)) == CURLE_OK;
      }
    }
    if (header_list != nullptr) {
      configured = configured && curl_easy_setopt(handle, CURLOPT_HTTPHEADER,
                                                  header_list) == CURLE_OK;
    }
    if (!configured) {
      curl_slist_free_all(header_list);
      curl_easy_cleanup(handle);
      return HttpUploadError::InvalidArgument;
    }

    const CURLcode result = curl_easy_perform(handle);
    long status = 0;
    curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(header_list);
    curl_easy_cleanup(handle);

    if (context.read_failed) {
      return HttpUploadError::ReadFailed;
    }
    if (context.too_large) {
      return HttpUploadError::ResponseFailed;
    }
    if (result != CURLE_OK) {
      return map_curl_error(result);
    }

    HttpUploadResult output;
    output.http_status = static_cast<int>(status);
    output.content_type = std::move(context.content_type);
    output.body = std::move(context.body);
    return output;
  }
};

} // namespace

std::unique_ptr<IHttpUploader> make_http_uploader() {
  return std::make_unique<CurlHttpUploader>();
}

} // namespace tagimg::io
