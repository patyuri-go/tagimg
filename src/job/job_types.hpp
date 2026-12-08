#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <variant>
#include <vector>

#include "ai/tagger_interface.hpp"
#include "image/image_metadata.hpp"

namespace tagimg {

namespace cache {
class ICacheObject;
} // namespace cache

enum class JobError {
  InvalidArgument,
  InvalidEntityId,
  EntityNotFound,
  NotImage,
  RepositoryFailed,
  DownloadFailed,
  FileError,
  ImageTooLarge,
  // AI 服务不可达，或 tagger / CLIP 模型尚未就绪。
  AiUnavailable,
  TaggingFailed,
  // 生成 Chinese-CLIP 向量失败；向量是入库前置条件。
  EmbeddingFailed,
  DuplicateImage,
  UnknownTag,
  UnknownArtist,
  TagHierarchyMissing,
  WriteFailed,
  // Job 的 step() 抛出异常，或返回了类型不符的结果。
  InternalError,
  // 结果还没生成，或已经被取走。
  JobNotFinished,
};

[[nodiscard]] std::string_view to_string(JobError error) noexcept;

// 单个实体的扫描结果。
struct ScanResult {
  std::string entity_id;
  std::uint64_t bytes = 0;
  TaggingResult tags;
  // Chinese-CLIP 图像向量（768 维，已 L2 归一化）。
  std::vector<float> embedding;
  // 从图片本身读出的尺寸、帧数、真实格式与拍摄时间。
  ImageMetadata metadata;
  // 重扫时下载的源文件缓存写对象；事务成功后由调用方 commit。
  // 初次扫描没有 image_id，因此为空。
  std::shared_ptr<cache::ICacheObject> source_cache;
};

// AddJob 的完整输入；entity_ids 与 title 必填。
//
// description / published_at 为 std::nullopt 时写 SQL NULL。
// tag_ids / artist_ids 是已经存在的标签、艺术家 UUID。
struct AddRequest {
  std::vector<std::string> entity_ids;
  std::string title;
  std::optional<std::string> description;
  std::optional<std::string> published_at;
  std::vector<std::string> tag_ids;
  std::vector<std::string> artist_ids;
};

// 用已有图片新建一个作品的输入；image_ids 与 title 必填。
//
// 与 AddRequest 的区别是把实体 ID 换成图片 ID：图片行已经存在，
// 只新建 artwork_images 关联，不会重新插入 images。
// rescan 为 true 时重新扫描每张图片，并把扫描标签加入新作品；
// 为 false 时新作品的标签只有 tag_ids。
struct ImageAddRequest {
  std::vector<std::string> image_ids;
  std::string title;
  std::optional<std::string> description;
  std::optional<std::string> published_at;
  std::vector<std::string> tag_ids;
  std::vector<std::string> artist_ids;
  bool rescan = false;
};

struct ScanFailure {
  std::string entity_id;
  JobError error = JobError::TaggingFailed;
  // 图片模式下失败的图片 ID；实体模式为空。
  std::string image_id;
};

// 重新扫描一个作品内全部图片的输入。
//
// 语义：先逐张重新扫描，全部成功后才写库；任一图片失败则整单不写，
// 作品的旧向量与旧标签保持原样。
struct RescanArtworkRequest {
  std::string artwork_id;
};

struct AddResult {
  // 实体模式下的原始请求。
  AddRequest request;
  // 图片模式下的原始请求；实体模式为空。
  std::optional<ImageAddRequest> image_request;
  std::vector<ScanResult> scans;
  std::vector<ScanFailure> failures;
  // 扫描失败或写库失败时为空。
  std::string artwork_id;
  std::vector<std::string> image_ids;
  // 实际写入作品的扫描标签数量，不含调用方传入的 tag_ids。
  std::size_t tag_count = 0;
};

using JobOutcome = std::variant<ScanResult, AddResult>;

// job 在 worker 里的索引。
using JobId = std::uint64_t;

// job 完成时在 worker 线程里回调；回调里可以 take_result()。
using JobDoneCallback = std::function<void(JobId)>;

// step() 的返回值：Pending 表示让出线程、保存现场，等 worker 再次唤醒。
enum class StepResult { Pending, Done };

class JobWorker;

// 一次 step 需要的运行期信息。
struct JobRun {
  JobId id = 0;
  // 拥有当前 job 的 worker，job 可以用它唤醒自己。
  JobWorker &worker;
};

} // namespace tagimg
