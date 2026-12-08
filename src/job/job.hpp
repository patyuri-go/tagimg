#pragma once

#include <cstddef>
#include <memory>
#include <optional>

#include "job/job_interface.hpp"
#include "job/job_services.hpp"
#include "job/job_types.hpp"

namespace tagimg {

enum class JobState { Unknown, Queued, Running, Waiting, Finished };

struct JobSnapshot {
  JobState state = JobState::Unknown;
  // 只在 Finished 且失败时有值。
  std::optional<JobError> error;
};

// 异步执行 job 的 worker。
//
// 每个 worker 持有自己的线程池（默认 1 个线程，按提交顺序执行）和一张
// job 索引表。step() 返回 Pending 的 job 会挂起，不占用线程；依赖完成
// 后调用 wake() 把它放回 ready 队列。
//
// 生命周期：submit() 之后 job 归 worker 所有；Done 后结果留在记录里，
// 由 take_result() 取走并删除记录。want_result 为 false 且没有回调时，
// job 完成即删除。
class JobWorker {
public:
  explicit JobWorker(JobContext context, std::size_t thread_count = 1);

  ~JobWorker();

  JobWorker(const JobWorker &) = delete;
  JobWorker &operator=(const JobWorker &) = delete;
  JobWorker(JobWorker &&) = delete;
  JobWorker &operator=(JobWorker &&) = delete;

  // 提交 job，返回索引。worker 已停止时返回 0。
  [[nodiscard]] JobId submit(std::unique_ptr<Job> job, bool want_result = false,
                             JobDoneCallback on_done = {});

  // 把挂起（Waiting）的 job 放回 ready 队列；其他状态忽略。
  void wake(JobId id);

  // 非阻塞查看状态。
  [[nodiscard]] JobSnapshot peek(JobId id) const;

  // 取走已完成 job 的结果，并删除记录。未完成时返回 JobNotFinished。
  [[nodiscard]] Result<JobOutcome, JobError> take_result(JobId id);

  // 阻塞等待完成。只给命令行/测试使用；HTTP 层应使用 on_done 回调。
  [[nodiscard]] Result<JobOutcome, JobError> wait(JobId id);

  // 停止接收新 job，等待正在执行的 job 结束；未完成的 job 会被丢弃。
  void shutdown();

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace tagimg
