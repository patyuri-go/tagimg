#pragma once

#include "common/result.hpp"
#include "job/job_services.hpp"
#include "job/job_types.hpp"

namespace tagimg {

// 一次可执行的工作。
//
// job 只保存业务参数，依赖由 worker 通过 JobContext 注入。step() 在
// worker 线程里执行；需要等待其他 job 时可以返回 Pending，worker 会
// 保存现场并在 wake() 后再次调度。AddJob 选择同步扫描，因此会占用
// 当前 worker 直到整批图片处理完。
class Job {
public:
  virtual ~Job() = default;

  Job(const Job &) = delete;
  Job &operator=(const Job &) = delete;

  [[nodiscard]] virtual StepResult step(JobContext &context,
                                        const JobRun &run) = 0;

  // 返回 Done 之后调用一次，取走最终结果。
  [[nodiscard]] virtual Result<JobOutcome, JobError> take_outcome() = 0;

protected:
  Job() = default;
};

} // namespace tagimg
