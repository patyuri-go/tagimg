#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string>

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/RequestStream.h>

#include "upload/upload_task.hpp"

namespace tagimg {

// 上传二进制入口：PUT /api/v1/uploads/{taskId}/images/{index}。
//
// 请求体按原始字节流交给 IUploadTask::write_from()。handler 不在 Drogon
// IO 线程上等待或阻塞；202 由 QueuedBodyReader 的 finish 观察者在请求体
// 完整到达后异步发出。
class UploadService {
public:
  UploadService(std::shared_ptr<upload::IUploadTaskManager> manager,
                std::size_t max_image_bytes);

  void handle_put(const drogon::HttpRequestPtr &request,
                  drogon::RequestStreamPtr &&stream,
                  std::function<void(const drogon::HttpResponsePtr &)> &&callback,
                  std::string task_id, std::string index) const;

private:
  std::shared_ptr<upload::IUploadTaskManager> manager_;
  std::size_t max_image_bytes_;
};

} // namespace tagimg