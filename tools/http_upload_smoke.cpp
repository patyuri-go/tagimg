// 流式 HTTP 上传 smoke：在本机起一个极简 HTTP 服务端，验证
// IHttpUploader 的分块上传、响应透传与各类错误映射。不依赖外部网络。
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "io/byte_io.hpp"
#include "io/http_upload.hpp"

namespace {

using tagimg::io::ByteIoError;
using tagimg::io::HttpUploadError;
using tagimg::io::HttpUploadOptions;
using tagimg::io::HttpUploadResult;
using tagimg::io::IByteReader;
using tagimg::io::IHttpUploader;

int g_failures = 0;

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      std::cerr << "FAIL " << __FILE__ << ':' << __LINE__ << ": "              \
                << #condition << '\n';                                         \
      ++g_failures;                                                            \
      return false;                                                            \
    }                                                                          \
  } while (false)

// 固定内容的内存读流；也可以配置成中途返回 Io。
class MemoryReader final : public IByteReader {
public:
  explicit MemoryReader(std::string data, bool fail_after = false)
      : data_(std::move(data)), fail_after_(fail_after) {
  }

  [[nodiscard]] tagimg::Result<std::size_t, ByteIoError>
  read(std::span<std::byte> buffer) override {
    if (fail_after_ && consumed_ > 0) {
      return ByteIoError::Io;
    }
    if (buffer.empty()) {
      return 0;
    }
    const std::size_t take = std::min(buffer.size(), data_.size() - consumed_);
    std::memcpy(buffer.data(), data_.data() + consumed_, take);
    consumed_ += take;
    return take;
  }

private:
  std::string data_;
  std::size_t consumed_ = 0;
  bool fail_after_ = false;
};

struct ReceivedRequest {
  std::string method;
  std::string target;
  std::string body;
  std::string content_type;
  bool chunked = false;
};

// 极简回环 HTTP 服务端：每次连接只处理一个请求。
class LoopServer {
public:
  LoopServer(int status, std::string response_body,
             std::string response_content_type, std::size_t max_connections = 8)
      : status_(status), response_body_(std::move(response_body)),
        response_content_type_(std::move(response_content_type)),
        max_connections_(max_connections) {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
      return;
    }
    int reuse = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (::bind(listen_fd_, reinterpret_cast<sockaddr *>(&address),
               sizeof(address)) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return;
    }
    if (::listen(listen_fd_, 8) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return;
    }
    socklen_t length = sizeof(address);
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr *>(&address),
                      &length) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return;
    }
    port_ = ntohs(address.sin_port);
    thread_ = std::thread([this] { serve(); });
  }

  ~LoopServer() {
    stop();
  }

  LoopServer(const LoopServer &) = delete;
  LoopServer &operator=(const LoopServer &) = delete;

  [[nodiscard]] bool ok() const noexcept {
    return listen_fd_ >= 0;
  }

  [[nodiscard]] std::string url(std::string_view path) const {
    return "http://127.0.0.1:" + std::to_string(port_) + std::string(path);
  }

  [[nodiscard]] std::vector<ReceivedRequest> requests() {
    std::lock_guard lock(mutex_);
    return requests_;
  }

  void stop() {
    if (listen_fd_ >= 0) {
      ::shutdown(listen_fd_, SHUT_RDWR);
      ::close(listen_fd_);
      listen_fd_ = -1;
    }
    if (thread_.joinable()) {
      thread_.join();
    }
  }

private:
  void serve() {
    for (std::size_t served = 0; served < max_connections_; ++served) {
      const int client = ::accept(listen_fd_, nullptr, nullptr);
      if (client < 0) {
        return;
      }
      ReceivedRequest request;
      if (read_request(client, request)) {
        std::lock_guard lock(mutex_);
        requests_.push_back(std::move(request));
      }
      respond(client);
      ::close(client);
    }
  }

  static bool read_exact(int fd, char *buffer, std::size_t length) {
    std::size_t got = 0;
    while (got < length) {
      const ssize_t read = ::recv(fd, buffer + got, length - got, 0);
      if (read <= 0) {
        return false;
      }
      got += static_cast<std::size_t>(read);
    }
    return true;
  }

  static bool read_request(int fd, ReceivedRequest &request) {
    std::string buffer;
    char chunk[4096];
    std::size_t header_end = std::string::npos;
    while (header_end == std::string::npos) {
      const ssize_t read = ::recv(fd, chunk, sizeof(chunk), 0);
      if (read <= 0) {
        return false;
      }
      buffer.append(chunk, static_cast<std::size_t>(read));
      header_end = buffer.find("\r\n\r\n");
      if (buffer.size() > 64 * 1024) {
        return false;
      }
    }

    const std::string headers = buffer.substr(0, header_end);
    std::string body = buffer.substr(header_end + 4);

    const std::size_t first_space = headers.find(' ');
    const std::size_t second_space = headers.find(
        ' ', first_space == std::string::npos ? first_space : first_space + 1);
    if (first_space == std::string::npos || second_space == std::string::npos) {
      return false;
    }
    request.method = headers.substr(0, first_space);
    request.target =
        headers.substr(first_space + 1, second_space - first_space - 1);

    std::size_t content_length = 0;
    {
      std::string lower(headers);
      for (char &ch : lower) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
      }
      const auto type = lower.find("content-type:");
      if (type != std::string::npos) {
        const std::size_t start = type + std::strlen("content-type:");
        const std::size_t end = lower.find("\r\n", start);
        request.content_type = headers.substr(
            start, (end == std::string::npos ? headers.size() : end) - start);
        while (!request.content_type.empty() &&
               (request.content_type.front() == ' ' ||
                request.content_type.front() == '\t')) {
          request.content_type.erase(request.content_type.begin());
        }
      }
      request.chunked =
          lower.find("transfer-encoding: chunked") != std::string::npos;
      const auto length = lower.find("content-length:");
      if (length != std::string::npos) {
        content_length = static_cast<std::size_t>(std::stoull(
            headers.substr(length + std::strlen("content-length:"))));
      }
    }

    if (request.chunked) {
      // 解码 chunked 正文，直到 0 长度块。
      for (;;) {
        std::size_t line_end = body.find("\r\n");
        while (line_end == std::string::npos) {
          const ssize_t read = ::recv(fd, chunk, sizeof(chunk), 0);
          if (read <= 0) {
            return false;
          }
          body.append(chunk, static_cast<std::size_t>(read));
          line_end = body.find("\r\n");
        }
        const std::size_t size = static_cast<std::size_t>(
            std::stoull(body.substr(0, line_end), nullptr, 16));
        body.erase(0, line_end + 2);
        if (size == 0) {
          // 丢弃 trailer 与结尾 CRLF。
          while (body.find("\r\n") == std::string::npos) {
            const ssize_t read = ::recv(fd, chunk, sizeof(chunk), 0);
            if (read <= 0) {
              break;
            }
            body.append(chunk, static_cast<std::size_t>(read));
          }
          request.body += body.substr(0, 0);
          break;
        }
        while (body.size() < size + 2) {
          const ssize_t read = ::recv(fd, chunk, sizeof(chunk), 0);
          if (read <= 0) {
            return false;
          }
          body.append(chunk, static_cast<std::size_t>(read));
        }
        request.body.append(body.data(), size);
        body.erase(0, size + 2);
      }
      return true;
    }

    while (body.size() < content_length) {
      const ssize_t read = ::recv(fd, chunk, sizeof(chunk), 0);
      if (read <= 0) {
        return false;
      }
      body.append(chunk, static_cast<std::size_t>(read));
    }
    request.body = body.substr(0, content_length);
    return true;
  }

  void respond(int fd) {
    const std::string reason = status_ == 200   ? "OK"
                               : status_ == 500 ? "Internal Server Error"
                                                : "Error";
    std::string response =
        "HTTP/1.1 " + std::to_string(status_) + " " + reason + "\r\n";
    if (!response_content_type_.empty()) {
      response += "Content-Type: " + response_content_type_ + "\r\n";
    }
    response += "Content-Length: " + std::to_string(response_body_.size()) +
                "\r\nConnection: close\r\n\r\n";
    response += response_body_;
    std::size_t sent = 0;
    while (sent < response.size()) {
      const ssize_t written =
          ::send(fd, response.data() + sent, response.size() - sent, 0);
      if (written <= 0) {
        return;
      }
      sent += static_cast<std::size_t>(written);
    }
  }

  int listen_fd_ = -1;
  std::uint16_t port_ = 0;
  int status_ = 200;
  std::string response_body_;
  std::string response_content_type_;
  std::size_t max_connections_ = 8;
  std::mutex mutex_;
  std::vector<ReceivedRequest> requests_;
  std::thread thread_;
};

bool test_known_length() {
  LoopServer server(200, R"({"ok":true})", "application/json");
  CHECK(server.ok());
  auto uploader = tagimg::io::make_http_uploader();
  CHECK(uploader != nullptr);

  const std::string payload = "the quick brown fox";
  MemoryReader reader(payload);
  const std::array<std::string, 1> headers{
      "Content-Type: application/octet-stream"};
  auto result = uploader->upload(server.url("/v1/tag/image"),
                                 std::span<const std::string>(headers), reader,
                                 payload.size(), HttpUploadOptions{});
  CHECK(result.has_value());
  CHECK(result->http_status == 200);
  CHECK(result->body == R"({"ok":true})");
  CHECK(result->content_type == "application/json");

  const auto requests = server.requests();
  CHECK(requests.size() == 1);
  CHECK(requests[0].method == "POST");
  CHECK(requests[0].target == "/v1/tag/image");
  CHECK(requests[0].body == payload);
  CHECK(!requests[0].chunked);
  CHECK(requests[0].content_type == "application/octet-stream");
  return true;
}

bool test_chunked_when_length_unknown() {
  LoopServer server(200, "{}", "application/json");
  CHECK(server.ok());
  auto uploader = tagimg::io::make_http_uploader();
  CHECK(uploader != nullptr);

  const std::string payload = std::string(70000, 'z');
  MemoryReader reader(payload);
  auto result = uploader->upload(server.url("/v1/embed/image"), {}, reader, 0,
                                 HttpUploadOptions{});
  CHECK(result.has_value());
  CHECK(result->http_status == 200);
  const auto requests = server.requests();
  CHECK(requests.size() == 1);
  CHECK(requests[0].chunked);
  CHECK(requests[0].body == payload);
  return true;
}

bool test_http_error_status() {
  LoopServer server(500, "boom", "text/plain");
  CHECK(server.ok());
  auto uploader = tagimg::io::make_http_uploader();
  CHECK(uploader != nullptr);
  MemoryReader reader("x");
  auto result =
      uploader->upload(server.url("/nope"), {}, reader, 1, HttpUploadOptions{});
  CHECK(!result.has_value());
  CHECK(result.error() == HttpUploadError::HttpError);
  return true;
}

bool test_response_too_large() {
  LoopServer server(200, std::string(4096, 'a'), "application/json");
  CHECK(server.ok());
  auto uploader = tagimg::io::make_http_uploader();
  CHECK(uploader != nullptr);
  MemoryReader reader("x");
  HttpUploadOptions options;
  options.max_response_bytes = 64;
  auto result = uploader->upload(server.url("/big"), {}, reader, 1, options);
  CHECK(!result.has_value());
  CHECK(result.error() == HttpUploadError::ResponseFailed);
  return true;
}

bool test_invalid_url() {
  auto uploader = tagimg::io::make_http_uploader();
  CHECK(uploader != nullptr);
  MemoryReader reader("x");
  auto result = uploader->upload("ftp://example.com/x", {}, reader, 1,
                                 HttpUploadOptions{});
  CHECK(!result.has_value());
  CHECK(result.error() == HttpUploadError::InvalidArgument);
  return true;
}

bool test_reader_failure() {
  LoopServer server(200, "{}", "application/json");
  CHECK(server.ok());
  auto uploader = tagimg::io::make_http_uploader();
  CHECK(uploader != nullptr);
  // 先成功读一次再失败，确保上传过程已经开始。
  MemoryReader reader(std::string(4096, 'q'), true);
  auto result =
      uploader->upload(server.url("/x"), {}, reader, 0, HttpUploadOptions{});
  CHECK(!result.has_value());
  CHECK(result.error() == HttpUploadError::ReadFailed);
  return true;
}

bool test_connect_failed() {
  auto uploader = tagimg::io::make_http_uploader();
  CHECK(uploader != nullptr);
  MemoryReader reader("x");
  HttpUploadOptions options;
  options.connect_timeout_seconds = 2;
  options.total_timeout_seconds = 2;
  // 端口 1 上不会有服务，连接会被拒绝。
  auto result =
      uploader->upload("http://127.0.0.1:1/x", {}, reader, 1, options);
  CHECK(!result.has_value());
  CHECK(result.error() == HttpUploadError::ConnectFailed);
  return true;
}

} // namespace

int main() {
  const bool ok = test_known_length() && test_chunked_when_length_unknown() &&
                  test_http_error_status() && test_response_too_large() &&
                  test_invalid_url() && test_reader_failure() &&
                  test_connect_failed();
  if (!ok || g_failures != 0) {
    std::cerr << "http upload smoke failed: " << g_failures << " failure(s)\n";
    return 1;
  }
  std::cout << "http upload smoke passed\n";
  return 0;
}
