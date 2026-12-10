#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/result.hpp"
#include "db/tagimg_repository_interface.hpp"
#include "db/tagimg_types.hpp"
#include "db/uploaded_artwork_writer.hpp"
#include "image/image_metadata.hpp"

namespace tagimg {

// 作品写入事务。
//
// begin_artwork_update() 打开事务并锁定作品行，之后所有写入都在同一个
// 连接、同一个事务里执行；直到 commit() 才提交，析构时未提交则自动回滚。
// 事务对象持有连接池租约，生命周期必须短：不要跨扫描、下载等耗时操作，
// 否则会占住池里的连接。
class ArtworkUpdateTransaction : public IRescanTransaction {
public:
  ~ArtworkUpdateTransaction() override;

  ArtworkUpdateTransaction(ArtworkUpdateTransaction &&) noexcept;
  ArtworkUpdateTransaction &operator=(ArtworkUpdateTransaction &&) = delete;
  ArtworkUpdateTransaction(const ArtworkUpdateTransaction &) = delete;
  ArtworkUpdateTransaction &
  operator=(const ArtworkUpdateTransaction &) = delete;

  // 设置标题，1 到 500 个字符。
  [[nodiscard]] Result<void, TagimgRepositoryError>
  set_title(std::string title);

  // 设置发布时间（RFC3339）；与 clear_published_at() 互斥。
  [[nodiscard]] Result<void, TagimgRepositoryError>
  set_published_at(std::string published_at);

  // 清空发布时间；与 set_published_at() 互斥。
  [[nodiscard]] Result<void, TagimgRepositoryError> clear_published_at();

  // 增量挂上/摘掉标签；标签必须已存在，否则返回 UnknownTag。
  [[nodiscard]] Result<void, TagimgRepositoryError>
  add_tag_ids(const std::vector<std::string> &tag_ids);
  [[nodiscard]] Result<void, TagimgRepositoryError>
  remove_tag_ids(const std::vector<std::string> &tag_ids);

  // 作品图片的完整顺序；集合必须与作品当前图片完全一致。
  [[nodiscard]] Result<void, TagimgRepositoryError>
  reorder_images(const std::vector<std::string> &image_ids);

  // 把逐图扫描标签按 (category, name) 解析成标签并写入 image_tags，
  // 只增不删。每个条目的 image_id 必须属于当前作品。
  // 缺失的标签会新建；分类标签必须已存在，否则返回 TagHierarchyMissing。
  // 返回这次涉及的标签数量（已按 tag_id 去重）。
  [[nodiscard]] Result<std::size_t, TagimgRepositoryError>
  add_scanned_tags(const std::vector<ImageScannedTags> &tags) override;

  // 按 image_id 替换向量；维度不是 768 时返回 InvalidArgument。
  [[nodiscard]] Result<std::size_t, TagimgRepositoryError>
  replace_embeddings(const std::vector<ImageEmbeddingInput> &items) override;

  // 把图片的 scan_at 更新为当前时间。
  [[nodiscard]] Result<std::size_t, TagimgRepositoryError>
  touch_image_scans(const std::vector<std::string> &image_ids);

  // 更新图片元数据并把 scan_at 更新为当前时间。
  // 每个条目的 image_id 必须属于当前作品。
  [[nodiscard]] Result<std::size_t, TagimgRepositoryError>
  update_image_metadata(const std::vector<ImageMetadataInput> &items) override;

  // 提交事务。没有做过任何修改时返回 InvalidArgument。
  [[nodiscard]] Result<void, TagimgRepositoryError> commit() override;

private:
  struct Impl;

  explicit ArtworkUpdateTransaction(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;

  friend class TagimgRepository;
};

// 图片库（tagimg）的写入口。
//
// save_artwork() 在单个事务里写 artworks、images、artwork_images、
// artwork_tags、artwork_artists：要么全部成功，要么全部回滚。
// 实例内部维护小连接池，可被多线程调用。
class TagimgRepository : public IImageLookup,
                         public IArtworkWriter,
                         public IUploadedArtworkWriter,
                         public IArtworkReader,
                         public IArtworkRescanSession {
public:
  static Result<std::unique_ptr<TagimgRepository>, TagimgRepositoryError>
  connect(TagimgDbConfig config, std::size_t pool_size = 4);

  TagimgRepository(const TagimgRepository &) = delete;
  TagimgRepository &operator=(const TagimgRepository &) = delete;
  TagimgRepository(TagimgRepository &&) = delete;
  TagimgRepository &operator=(TagimgRepository &&) = delete;

  ~TagimgRepository();

  // 写入一个作品及其图片、标签、艺术家关联。
  //
  // 扫描标签按 name + category 在 wd14scan 层级下查找标准名称：命中则复用
  // 已有标签，未命中则在对应分类下新建。wd14scan 根标签或分类标签不存在
  // 时返回 TagHierarchyMissing，不写任何数据。
  // 任意 entity_id 已在 images 表存在时返回 DuplicateImage。
  [[nodiscard]] Result<SavedArtwork, TagimgRepositoryError>
  save_artwork(const ArtworkInput &input) const override;

  // 写入上传流程产生的作品、图片、标签、向量和元数据。
  //
  // 标题为空时写 SQL NULL；每张图片必须已有 entity_id 和 768 维 embedding。
  // 所有写入在同一个事务内完成。
  [[nodiscard]] Result<SavedArtwork, TagimgRepositoryError>
  save_uploaded_artwork(const UploadedArtworkInput &input) const override;

  // 用已有图片新建作品。图片不存在或 ID 重复时返回 InvalidArgument。
  [[nodiscard]] Result<SavedArtwork, TagimgRepositoryError>
  save_artwork_from_images(const ImageArtworkInput &input) const override;

  // 查询图片对应的实体 ID；图片不存在或 entity_id 为空时返回 std::nullopt。
  [[nodiscard]] Result<std::optional<std::string>, TagimgRepositoryError>
  find_image_entity_id(const std::string &image_id) const override;

  // 判断实体是否已经作为图片入库。
  [[nodiscard]] Result<bool, TagimgRepositoryError>
  image_exists_by_entity_id(const std::string &entity_id) const override;

  // 按作品 ID 查询；不存在时返回 std::nullopt。
  [[nodiscard]] Result<std::optional<ArtworkSummary>, TagimgRepositoryError>
  find_artwork(const std::string &artwork_id) const override;

  // 分页查询作品。条件之间是 AND，同一数组内部是 OR。
  [[nodiscard]] Result<ArtworkSearchResult, TagimgRepositoryError>
  search_artworks(const ArtworkSearchQuery &query) const;

  // 分页查询图片。条件之间是 AND，同一数组内部是 OR。
  [[nodiscard]] Result<ImageSearchResult, TagimgRepositoryError>
  search_images(const ImageSearchQuery &query) const;

  // 批量更新图片；当前支持添加/移除标签，单事务原子执行。
  // 图片不存在返回 UnknownImage，标签不存在返回 UnknownTag。
  [[nodiscard]] Result<std::size_t, TagimgRepositoryError>
  update_images(const ImageUpdateInput &input) const;

  // 按标准名或别名搜索标签，用于输入联想。
  [[nodiscard]] Result<std::vector<TagMatch>, TagimgRepositoryError>
  search_tags(const TagSearchQuery &query) const;

  // 按完整标准名路径精确查找标签；路径用 :: 连接，区分大小写。
  // 路径不存在返回 NotFound；历史脏数据导致命中多个返回 Ambiguous。
  [[nodiscard]] Result<TagPathLookupResult, TagimgRepositoryError>
  find_tag_by_path(std::string_view path) const;

  // 判断标签 ID 是否存在；非法 UUID 返回 InvalidArgument。
  // 连接或查询失败返回 ConnectionFailed / QueryFailed。
  [[nodiscard]] Result<bool, TagimgRepositoryError>
  tag_exists(std::string_view tag_id) const;

  // 按父标签列出直接子标签；parent_id 为空表示列出所有顶层标签。
  [[nodiscard]] Result<std::vector<ArtworkTagInfo>, TagimgRepositoryError>
  list_tag_children(const std::optional<std::string> &parent_id) const;

  // 搜索标签树；命中节点的 ancestors 是从根到父级的完整链。
  [[nodiscard]] Result<std::vector<TagTreeMatchInfo>, TagimgRepositoryError>
  search_tag_tree(const std::string &text) const;

  // 创建标签。同父下标准名冲突时返回 TagNameConflict，父标签不存在时
  // 返回 TagParentNotFound。
  [[nodiscard]] Result<ArtworkTagInfo, TagimgRepositoryError>
  create_tag(const TagCreateInput &input) const;

  // 更新标签的标准名、别名和父级。标签不存在时返回 UnknownTag；父标签
  // 不存在时返回 TagParentNotFound；移动到自身或后代时返回 TagCycle。
  [[nodiscard]] Result<ArtworkTagInfo, TagimgRepositoryError>
  update_tag(const std::string &tag_id, const TagUpdateInput &input) const;

  // 批量删除作品；关联表级联清理，图片行保留。
  // 所有删除在同一个事务里完成；不存在的作品 ID 忽略，
  // 至少删除一个作品时 deleted=true。空数组返回 InvalidArgument。
  [[nodiscard]] Result<DeleteArtworkResult, TagimgRepositoryError>
  delete_artworks(const std::vector<std::string> &artwork_ids) const;

  // 批量删除图片；图片标签、作品关联和 CLIP 向量级联清理。
  // 所有删除在同一个事务里完成；受影响的作会刷新 updated_at。
  // 不存在的图片 ID 忽略并放入 missing_ids；空数组返回 InvalidArgument。
  [[nodiscard]] Result<DeleteImageResult, TagimgRepositoryError>
  delete_images(const std::vector<std::string> &image_ids) const;

  // 打开作品写入事务；作品不存在时返回 std::nullopt。
  //
  // 事务打开后立即锁定该作品行，同一作品的并发写入因此串行执行。
  [[nodiscard]] Result<std::optional<ArtworkUpdateTransaction>,
                       TagimgRepositoryError>
  begin_artwork_update(const std::string &artwork_id) const;

  // 打开作品重扫事务的接口版本；现有 begin_artwork_update() 保持不变。
  [[nodiscard]] Result<std::optional<std::unique_ptr<IRescanTransaction>>,
                       TagimgRepositoryError>
  begin_rescan(const std::string &artwork_id) const override;

  // 分页列出不属于任何作品的图片，按入库时间倒序。
  [[nodiscard]] Result<OrphanImageResult, TagimgRepositoryError>
  list_orphan_images(const OrphanImageQuery &query) const;

  // 批量写入图片向量（单事务，按 image_id upsert）。
  // 任一向量维度不是 768 时返回 InvalidArgument，不写任何数据。
  [[nodiscard]] Result<std::size_t, TagimgRepositoryError>
  save_clip_embeddings(const std::vector<ImageEmbeddingInput> &items) const;

  // 读取单张图片的向量；图片没有向量或不存在时返回 std::nullopt。
  [[nodiscard]] Result<std::optional<std::vector<float>>, TagimgRepositoryError>
  find_clip_embedding(const std::string &image_id) const;

  // 分页列出还没有向量的图片，按入库时间升序。
  [[nodiscard]] Result<std::vector<ImageEmbeddingRow>, TagimgRepositoryError>
  list_images_missing_embedding(std::size_t limit, std::size_t offset) const;

private:
  struct Impl;
  explicit TagimgRepository(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;
};

} // namespace tagimg
