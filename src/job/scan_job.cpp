#include "job/scan_job.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <span>
#include <utility>
#include <vector>

#include "cache/image_cache_keys.hpp"
#include "cache/image_cache_store.hpp"
#include "common/uuid.hpp"
#include "image/image_metadata.hpp"
#include "io/byte_stream.hpp"
#include "io/temp_file.hpp"
#include "job/ai_preflight.hpp"

namespace tagimg {
namespace {

constexpr std::size_t kReadBufferSize = 64 * 1024;

JobError map_stream_error(ByteStreamError error) {
  switch (error) {
  case ByteStreamError::TooLarge:
    return JobError::ImageTooLarge;
  case ByteStreamError::InvalidUrl:
  case ByteStreamError::ConnectFailed:
  case ByteStreamError::Timeout:
  case ByteStreamError::HttpError:
  case ByteStreamError::TransferFailed:
  case ByteStreamError::ReadFailed:
    return JobError::DownloadFailed;
  }
  return JobError::DownloadFailed;
}

JobError map_tagger_error(TaggerError error) {
  switch (error) {
  case TaggerError::SidecarUnavailable:
  case TaggerError::Timeout:
    return JobError::AiUnavailable;
  case TaggerError::ImageTooLarge:
    return JobError::ImageTooLarge;
  case TaggerError::FileReadError:
    return JobError::FileError;
  case TaggerError::InvalidImage:
  case TaggerError::HttpError:
  case TaggerError::InvalidResponse:
    return JobError::TaggingFailed;
  }
  return JobError::TaggingFailed;
}

JobError map_embedder_error(EmbedderError error) {
  switch (error) {
  case EmbedderError::SidecarUnavailable:
  case EmbedderError::Timeout:
    return JobError::AiUnavailable;
  case EmbedderError::ImageTooLarge:
    return JobError::ImageTooLarge;
  case EmbedderError::FileReadError:
    return JobError::FileError;
  case EmbedderError::InvalidImage:
  case EmbedderError::InvalidText:
  case EmbedderError::HttpError:
  case EmbedderError::InvalidResponse:
  case EmbedderError::DimensionMismatch:
    return JobError::EmbeddingFailed;
  }
  return JobError::EmbeddingFailed;
}

JobError map_tagimg_lookup_error(TagimgRepositoryError error) {
  switch (error) {
  case TagimgRepositoryError::InvalidArgument:
    return JobError::InvalidEntityId;
  case TagimgRepositoryError::ConnectionFailed:
  case TagimgRepositoryError::QueryFailed:
    return JobError::RepositoryFailed;
  default:
    return JobError::RepositoryFailed;
  }
}

JobError map_metadata_error(ImageMetadataError error) {
  switch (error) {
  case ImageMetadataError::InitializationFailed:
    return JobError::InternalError;
  case ImageMetadataError::OpenFailed:
    return JobError::NotImage;
  }
  return JobError::InternalError;
}

} // namespace

ScanJob::ScanJob(std::string entity_id) : entity_id_(std::move(entity_id)) {
}

ScanJob::ScanJob(std::string entity_id, std::string image_id)
    : entity_id_(std::move(entity_id)), image_id_(std::move(image_id)) {
}

Result<ScanResult, JobError>
ScanJob::scan_entity(JobContext &context, const std::string &entity_id) {
  AiPreflight ai;
  return scan_entity(context, entity_id, ai);
}

Result<ScanResult, JobError>
ScanJob::scan_entity(JobContext &context, const std::string &entity_id,
                     AiPreflight &ai) {
  ScanJob job(entity_id);
  return job.scan(context, true, ai);
}

Result<ScanResult, JobError>
ScanJob::rescan_entity(JobContext &context, const std::string &entity_id,
                       const std::string &image_id) {
  AiPreflight ai;
  return rescan_entity(context, entity_id, image_id, ai);
}

Result<ScanResult, JobError>
ScanJob::rescan_entity(JobContext &context, const std::string &entity_id,
                       const std::string &image_id, AiPreflight &ai) {
  ScanJob job(entity_id, image_id);
  return job.scan(context, false, ai);
}

StepResult ScanJob::step(JobContext &context, const JobRun &run) {
  (void)run;
  AiPreflight ai;
  result_ = scan(context, true, ai);
  return StepResult::Done;
}

Result<JobOutcome, JobError> ScanJob::take_outcome() {
  if (!result_) {
    return JobError::InternalError;
  }
  if (!*result_) {
    return result_->error();
  }
  return JobOutcome(std::move(**result_));
}

Result<ScanResult, JobError> ScanJob::scan(JobContext &context,
                                           bool check_duplicate,
                                           AiPreflight &ai) {
  if (!is_uuid(entity_id_)) {
    return JobError::InvalidEntityId;
  }

  // 在下载和推理之前判断实体是否已经入库，避免重复扫描。
  if (check_duplicate) {
    auto exists =
        context.tagimg_repository.get().image_exists_by_entity_id(entity_id_);
    if (!exists) {
      return map_tagimg_lookup_error(exists.error());
    }
    if (*exists) {
      return JobError::DuplicateImage;
    }
  }

  // 下载前确认 AI 可用。这里的预检按 job 缓存：批量 add 的多次调用
  // 只会真正请求一次 /health。
  if (!ai.ensure(context)) {
    return JobError::AiUnavailable;
  }

  return scan_content(context);
}

Result<ScanResult, JobError>
ScanJob::scan_content(JobContext &context) {
  const std::string url = entity_content_url(context.storage, entity_id_);

  ByteStreamOptions options;
  options.max_bytes = WdTagger::kMaxImageBytes;

  auto stream = HttpByteStream::open(url, options);
  if (!stream) {
    return map_stream_error(stream.error());
  }

  // 拿到响应头后才能判断长度。
  const auto started = (*stream)->wait_started();
  if (!started) {
    if (started.error() == ByteStreamError::HttpError &&
        (*stream)->http_status() == 404) {
      return JobError::EntityNotFound;
    }
    return map_stream_error(started.error());
  }

  const auto content_length = (*stream)->content_length();
  if (content_length && *content_length > WdTagger::kMaxImageBytes) {
    return JobError::ImageTooLarge;
  }

  // 重扫时优先使用源缓存：先 find，未命中再 create 并把下载内容直接写进去。
  // 初次扫描没有 image_id，仍用临时文件。
  std::shared_ptr<cache::ICacheObject> source_cache;
  std::unique_ptr<io::IByteWriter> source_writer;
  bool cache_hit = false;
  if (image_id_ && context.image_cache && context.image_cache->enabled()) {
    const auto key = make_source_cache_key(*image_id_);
    auto found = context.image_cache->find(key);
    if (!found) {
      std::cerr << "scan job: source cache find failed: "
                << cache::to_string(found.error()) << '\n';
    } else if (*found) {
      source_cache = std::shared_ptr<cache::ICacheObject>(std::move(*found));
      cache_hit = true;
    } else {
      auto created = context.image_cache->create(key);
      if (!created) {
        std::cerr << "scan job: source cache create failed: "
                  << cache::to_string(created.error()) << '\n';
      } else {
        auto opened = (*created)->open_write();
        if (!opened) {
          std::cerr << "scan job: source cache open_write failed: "
                    << cache::to_string(opened.error()) << '\n';
        } else {
          source_cache =
              std::shared_ptr<cache::ICacheObject>(std::move(*created));
          source_writer = std::move(*opened);
        }
      }
    }
  }

  std::optional<TempFile> file;
  if (!source_cache) {
    auto created = TempFile::create(context.work_dir, ".img");
    if (!created) {
      return JobError::FileError;
    }
    file.emplace(std::move(*created));
  }

  // 只缓存前 64KB 用于格式探测；超过后释放，避免整图驻留内存。
  std::vector<std::byte> prefix;
  prefix.reserve(kReadBufferSize);
  bool probed = false;

  std::array<std::byte, kReadBufferSize> buffer{};
  std::uint64_t bytes = 0;

  // 缓存命中时不用再下载：直接按已落盘的内容走三次读流。
  if (!cache_hit) {
    while (true) {
      auto chunk = (*stream)->read(buffer);
      if (!chunk) {
        return map_stream_error(chunk.error());
      }
      if (*chunk == 0) {
        break;
      }
      if (source_writer) {
        auto written = source_writer->write(
            std::span<const std::byte>(buffer.data(), *chunk));
        if (!written) {
          return JobError::FileError;
        }
      } else {
        auto written =
            file->write(std::span<const std::byte>(buffer.data(), *chunk));
        if (!written) {
          return JobError::FileError;
        }
      }
      bytes += *chunk;

      if (!probed) {
        const std::size_t remaining = kReadBufferSize - prefix.size();
        const std::size_t take = std::min(*chunk, remaining);
        prefix.insert(prefix.end(), buffer.begin(), buffer.begin() + take);
        if (prefix.size() >= kReadBufferSize) {
          auto supported = probe_supported_image(prefix);
          if (!supported) {
            return map_metadata_error(supported.error());
          }
          if (!*supported) {
            return JobError::NotImage;
          }
          probed = true;
          prefix.clear();
          prefix.shrink_to_fit();
        }
      }
    }

    if (!probed) {
      auto supported = probe_supported_image(prefix);
      if (!supported) {
        return map_metadata_error(supported.error());
      }
      if (!*supported) {
        return JobError::NotImage;
      }
    }

    // 下载完整：结束写流，让本对象转入只读、可被 open_read() 读取。
    if (source_cache) {
      auto finished = source_writer->finish();
      source_writer.reset();
      if (!finished) {
        return JobError::FileError;
      }
    }
  } else {
    bytes = source_cache->size();
  }

  ScanResult result;
  result.entity_id = entity_id_;
  result.bytes = bytes;

  if (source_cache) {
    // 同一个对象连开三次读流：元数据、Tagger、Embedder，都不重复下载。
    auto meta_stream = source_cache->open_read();
    if (!meta_stream) {
      std::cerr << "scan job: source cache open_read failed: "
                << cache::to_string(meta_stream.error()) << '\n';
      return JobError::FileError;
    }
    auto metadata = read_image_metadata(**meta_stream);
    if (!metadata) {
      return map_metadata_error(metadata.error());
    }
    meta_stream->reset();

    if (metadata->mime_type && !cache_hit) {
      cache::CacheMetadata cache_metadata;
      cache_metadata.content_type = *metadata->mime_type;
      auto applied = source_cache->set_metadata(std::move(cache_metadata));
      if (!applied) {
        std::cerr << "scan job: source cache set_metadata failed: "
                  << cache::to_string(applied.error()) << '\n';
      }
    }

    const auto size = source_cache->size();

    auto tag_stream = source_cache->open_read();
    if (!tag_stream) {
      std::cerr << "scan job: source cache open_read failed: "
                << cache::to_string(tag_stream.error()) << '\n';
      return JobError::FileError;
    }
    auto tags = context.tagger.get().tag_stream(**tag_stream, size);
    if (!tags) {
      return map_tagger_error(tags.error());
    }
    tag_stream->reset();

    auto embed_stream = source_cache->open_read();
    if (!embed_stream) {
      std::cerr << "scan job: source cache open_read failed: "
                << cache::to_string(embed_stream.error()) << '\n';
      return JobError::FileError;
    }
    auto embedding = context.embedder.get().embed_stream(**embed_stream, size);
    if (!embedding) {
      // CLIP 向量是入库前置条件，缺失直接让整单失败。
      return map_embedder_error(embedding.error());
    }
    embed_stream->reset();

    result.tags = std::move(*tags);
    result.metadata = std::move(*metadata);
    // 事务成功后由 finalize_rescan_cache 统一 commit。
    result.source_cache = std::move(source_cache);
    if (embedding) {
      result.embedding = std::move(embedding->values);
    }
    return result;
  }

  auto closed = file->close();
  if (!closed) {
    return JobError::FileError;
  }
  const std::filesystem::path read_path = file->path();

  auto metadata = read_image_metadata(read_path);
  if (!metadata) {
    return map_metadata_error(metadata.error());
  }

  auto tags = context.tagger.get().tag_file(read_path);
  if (!tags) {
    return map_tagger_error(tags.error());
  }

  // 复用同一个文件生成向量，不重复下载。
  auto embedding = context.embedder.get().embed_file(read_path);
  if (!embedding) {
    // CLIP 向量是入库前置条件，缺失直接让整单失败。
    return map_embedder_error(embedding.error());
  }

  result.tags = std::move(*tags);
  result.metadata = std::move(*metadata);
  if (embedding) {
    result.embedding = std::move(embedding->values);
  }
  return result;
}

} // namespace tagimg
