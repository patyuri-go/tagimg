#include "job/service_runtime.hpp"

#include <mutex>
#include <stdexcept>
#include <utility>

#include "cache/image_cache_store.hpp"
#include "job/add_job.hpp"
#include "job/job.hpp"
#include "job/rescan_artwork_job.hpp"

namespace tagimg {

struct ServiceRuntime::Impl {
  Impl(StorageConfig storage_config, JobServices services_ref,
       ImageProcessingConfig image_processing_ref)
      : storage(std::move(storage_config)), services(std::move(services_ref)),
        image_processing(image_processing_ref) {
    JobContext context{storage,
                       std::cref(*services.image_lookup),
                       std::cref(*services.artwork_writer),
                       std::cref(*services.artwork_reader),
                       std::cref(*services.artwork_rescan),
                       std::cref(*services.tagger),
                       std::cref(*services.embedder),
                       std::cref(*services.ai_health),
                       std::cref(*services.downloader),
                       services.image_cache,
                       image_processing};
    worker = std::make_unique<JobWorker>(context);
  }

  // 依赖必须比 worker 活得久，声明顺序已保证析构时先停 worker。
  StorageConfig storage;
  JobServices services;
  ImageProcessingConfig image_processing;
  std::unique_ptr<JobWorker> worker;

  mutable std::mutex mutex;
  bool stopping = false;
};

ServiceRuntime::ServiceRuntime(StorageConfig storage, JobServices services,
                               ImageProcessingConfig image_processing) {
  if (!services.image_lookup || !services.artwork_writer ||
      !services.artwork_reader || !services.artwork_rescan ||
      !services.tagger || !services.embedder || !services.ai_health ||
      !services.downloader || !services.image_cache) {
    throw std::invalid_argument("ServiceRuntime dependencies must not be null");
  }
  impl_ = std::make_shared<Impl>(std::move(storage), std::move(services),
                                 image_processing);
}

ServiceRuntime::~ServiceRuntime() {
  shutdown();
}

bool ServiceRuntime::submit_job(
    std::unique_ptr<Job> job,
    std::function<void(const Result<JobOutcome, JobError> &)> on_done) {
  auto impl = impl_;
  {
    std::lock_guard lock(impl->mutex);
    if (impl->stopping) {
      return false;
    }
  }

  const JobId id =
      impl->worker->submit(std::move(job), false,
                           [weak = std::weak_ptr<Impl>(impl),
                            on_done = std::move(on_done)](JobId job_id) {
                             auto locked = weak.lock();
                             if (!locked) {
                               return;
                             }
                             // 结果取走的同时删除记录；终态不会留在 worker
                             // 里。
                             const auto result =
                                 locked->worker->take_result(job_id);
                             if (on_done) {
                               on_done(result);
                             }
                           });
  return id != 0;
}

bool ServiceRuntime::submit(
    AddRequest request,
    std::function<void(const Result<JobOutcome, JobError> &)> on_done) {
  return submit_job(std::make_unique<AddJob>(std::move(request)),
                    std::move(on_done));
}

bool ServiceRuntime::submit(
    ImageAddRequest request,
    std::function<void(const Result<JobOutcome, JobError> &)> on_done) {
  return submit_job(std::make_unique<AddJob>(std::move(request)),
                    std::move(on_done));
}

bool ServiceRuntime::submit(
    RescanArtworkRequest request,
    std::function<void(const Result<JobOutcome, JobError> &)> on_done) {
  return submit_job(std::make_unique<RescanArtworkJob>(std::move(request)),
                    std::move(on_done));
}

void ServiceRuntime::shutdown() {
  if (!impl_) {
    return;
  }
  auto impl = impl_;
  {
    std::lock_guard lock(impl->mutex);
    if (impl->stopping) {
      return;
    }
    impl->stopping = true;
  }
  if (impl->worker) {
    impl->worker->shutdown();
  }
}

} // namespace tagimg
