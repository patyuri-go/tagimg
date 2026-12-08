#pragma once

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace tagimg::test {

struct RecordedRequest {
  std::string method;
  std::string target;
  std::string body;
  std::string content_type;
  bool chunked = false;
};

// 回环 HTTP 服务端预设的一条响应。
//
// 每次连接按入队顺序取一条；队列空时返回 200 空正文。headers 追加到
// Content-Length 之后；delay_before_body 用于制造「响应头已到、正文未到」
// 的窗口，验证下载读流在传输中途 abort 的行为。
struct ScriptedResponse {
  int status = 200;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;
  bool chunked = false;
  std::chrono::milliseconds delay_before_body{0};
  bool close_immediately = false;
};

// 极简回环 HTTP 服务端：每次连接只处理一个请求。
class HttpTestServer {
public:
  explicit HttpTestServer(std::size_t max_connections = 8)
      : max_connections_(max_connections) {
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
    if (::listen(listen_fd_, 16) != 0) {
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

  ~HttpTestServer() {
    stop();
  }

  HttpTestServer(const HttpTestServer &) = delete;
  HttpTestServer &operator=(const HttpTestServer &) = delete;

  [[nodiscard]] bool ok() const noexcept {
    return listen_fd_ >= 0;
  }

  [[nodiscard]] std::string url(std::string_view path) const {
    return "http://127.0.0.1:" + std::to_string(port_) + std::string(path);
  }

  [[nodiscard]] std::string base_url() const {
    return "http://127.0.0.1:" + std::to_string(port_);
  }

  void enqueue(ScriptedResponse response) {
    std::lock_guard lock(mutex_);
    responses_.push_back(std::move(response));
  }

  [[nodiscard]] std::vector<RecordedRequest> requests() {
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
  ScriptedResponse next_response() {
    std::lock_guard lock(mutex_);
    if (responses_.empty()) {
      return ScriptedResponse{};
    }
    ScriptedResponse response = std::move(responses_.front());
    responses_.erase(responses_.begin());
    return response;
  }

  void serve() {
    for (std::size_t served = 0; served < max_connections_; ++served) {
      const int client = ::accept(listen_fd_, nullptr, nullptr);
      if (client < 0) {
        return;
      }
      RecordedRequest request;
      if (read_request(client, request)) {
        std::lock_guard lock(mutex_);
        requests_.push_back(std::move(request));
      }
      respond(client, next_response());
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

  static bool read_request(int fd, RecordedRequest &request) {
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

  static std::string_view reason(int status) {
    switch (status) {
    case 200:
      return "OK";
    case 201:
      return "Created";
    case 204:
      return "No Content";
    case 400:
      return "Bad Request";
    case 404:
      return "Not Found";
    case 413:
      return "Payload Too Large";
    case 500:
      return "Internal Server Error";
    case 503:
      return "Service Unavailable";
    default:
      return "Error";
    }
  }

  static void send_all(int fd, std::string_view data) {
    std::size_t sent = 0;
    while (sent < data.size()) {
      const ssize_t written =
          ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
      if (written <= 0) {
        return;
      }
      sent += static_cast<std::size_t>(written);
    }
  }

  static void respond(int fd, const ScriptedResponse &response) {
    if (response.close_immediately) {
      return;
    }
    std::string headers = "HTTP/1.1 " + std::to_string(response.status) + " " +
                          std::string(reason(response.status)) + "\r\n";
    for (const auto &[name, value] : response.headers) {
      headers += name + ": " + value + "\r\n";
    }
    if (response.chunked) {
      headers += "Transfer-Encoding: chunked\r\n";
    } else {
      headers +=
          "Content-Length: " + std::to_string(response.body.size()) + "\r\n";
    }
    headers += "Connection: close\r\n\r\n";
    send_all(fd, headers);

    if (response.delay_before_body.count() > 0) {
      std::this_thread::sleep_for(response.delay_before_body);
    }

    if (response.chunked) {
      std::string encoded;
      {
        char size_text[32];
        const auto result = std::to_chars(
            size_text, size_text + sizeof(size_text), response.body.size(), 16);
        encoded.append(size_text, result.ptr);
      }
      encoded += "\r\n";
      encoded += response.body;
      encoded += "\r\n0\r\n\r\n";
      send_all(fd, encoded);
      return;
    }
    send_all(fd, response.body);
  }

  int listen_fd_ = -1;
  std::uint16_t port_ = 0;
  std::size_t max_connections_ = 8;
  std::mutex mutex_;
  std::vector<ScriptedResponse> responses_;
  std::vector<RecordedRequest> requests_;
  std::thread thread_;
};

} // namespace tagimg::test