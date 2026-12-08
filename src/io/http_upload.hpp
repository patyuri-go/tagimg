#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "common/result.hpp"
#include "io/byte_io.hpp"

namespace tagimg::io {

enum class HttpUploadError {
  // URL 非法、方法为空等调用方错误。
  InvalidArgument,
  // 连接失败、连接中断、TLS 握手失败等。
  ConnectFailed,
  // 超时（连接或整体）。
  Timeout,
  // 服务端返回非 2xx。
  HttpError,
  // 读取源流失败。
  ReadFailed,
  // 响应体读取失败或超出上限。
  ResponseFailed,
};

[[nodiscard]] inline constexpr std::string_view
to_string(HttpUploadError error) noexcept {
  switch (error) {
  case HttpUploadError::InvalidArgument:
    return "InvalidArgument";
  case HttpUploadError::ConnectFailed:
    return "ConnectFailed";
  case HttpUploadError::Timeout:
    return "Timeout";
  case HttpUploadError::HttpError:
    return "HttpError";
  case HttpUploadError::ReadFailed:
    return "ReadFailed";
  case HttpUploadError::ResponseFailed:
    return "ResponseFailed";
  }
  return "Unknown";
}

struct HttpUploadOptions {
  // 建立连接的超时。
  std::uint32_t connect_timeout_seconds = 10;
  // 整个请求（含上传与等待响应）的超时。
  std::uint32_t total_timeout_seconds = 60;
  // 允许读取的响应体上限。
  std::size_t max_response_bytes = 8 * 1024 * 1024;
};

struct HttpUploadResult {
  int http_status = 0;
  std::string content_type;
  std::string body;
};

enum class HttpMethod {
  Post,
  Put,
};

// 流式 HTTP 上传。把 reader 的内容作为请求体发送，再从响应读回结果。
//
// 接口做成虚函数是为了让测试注入假实现；真正的 HTTP 传输由
// http_upload.cpp 里的 libcurl 实现完成。
class IHttpUploader {
public:
  virtual ~IHttpUploader() = default;

  IHttpUploader(const IHttpUploader &) = delete;
  IHttpUploader &operator=(const IHttpUploader &) = delete;
  IHttpUploader(IHttpUploader &&) = delete;
  IHttpUploader &operator=(IHttpUploader &&) = delete;

  // url 必须带 http:// 或 https:// 前缀。reader 的读取发生在调用线程，
  // 因此调用方需要自行保证它的线程安全；total_bytes 用于设置
  // Content-Length（0 表示未知，改用 chunked）。
  //
  // request() 对每个 HTTP 状态返回结果；调用方负责把非 2xx 映射成错误。
  [[nodiscard]] virtual Result<HttpUploadResult, HttpUploadError>
  request(HttpMethod method, std::string_view url,
          std::span<const std::string> headers, IByteReader &reader,
          std::size_t total_bytes, const HttpUploadOptions &options) = 0;

  // 兼容现有 AI 上传语义：POST，非 2xx 折叠为 HttpError。
  [[nodiscard]] Result<HttpUploadResult, HttpUploadError>
  upload(std::string_view url, std::span<const std::string> headers,
         IByteReader &reader, std::size_t total_bytes,
         const HttpUploadOptions &options) {
    auto result = request(HttpMethod::Post, url, headers, reader, total_bytes,
                          options);
    if (!result) {
      return result.error();
    }
    if (result->http_status < 200 || result->http_status >= 300) {
      return HttpUploadError::HttpError;
    }
    return result;
  }

protected:
  IHttpUploader() = default;
};

// 创建基于 libcurl 的上传器。创建失败返回空指针。
[[nodiscard]] std::unique_ptr<IHttpUploader> make_http_uploader();

} // namespace tagimg::io
