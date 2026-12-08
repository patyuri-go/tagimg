#include "db/uploaded_artwork_writer.hpp"

#include <chrono>
#include <cstddef>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <soci/soci.h>

#include "common/uuid.hpp"
#include "db/tagimg_types.hpp"
#include "domain/artwork.hpp"
#include "domain/image.hpp"
#include "domain/types.hpp"
#include "support/db_fixture.hpp"

namespace {

using tagimg::TagimgRepositoryError;

const std::string kEntityA = "aaaaaaaa-0000-4000-8000-000000000011";
const std::string kEntityB = "aaaaaaaa-0000-4000-8000-000000000012";
const std::string kTagId = "aaaaaaaa-0000-4000-8000-000000000021";
const std::string kCategoryName = "tagimg_upload_test_category";
const std::string kExistingName = "tagimg_upload_test_existing";
const std::string kScannedName = "tagimg_upload_test_scanned";
const std::string kMissingCategory = "tagimg_upload_missing_category";

std::vector<float> unit_embedding() {
  std::vector<float> embedding(768, 0.0F);
  embedding[0] = 1.0F;
  return embedding;
}

tagimg::domain::NewImage make_image(std::string_view entity_id) {
  tagimg::domain::NewImage image;
  image.entity_id = tagimg::domain::EntityId{std::string(entity_id)};
  image.dimensions = tagimg::domain::ImageDimensions{640, 480};
  image.frame_count = 1;
  image.mime_type = "image/webp";
  image.taken_at =
      tagimg::domain::LocalDateTime{std::chrono::seconds{1'700'000'000}};
  image.scan_at =
      tagimg::domain::Timestamp{std::chrono::seconds{1'700'000'500}};
  image.embedding = unit_embedding();
  return image;
}

tagimg::domain::NewArtwork make_artwork(std::optional<std::string> title) {
  tagimg::domain::NewArtwork artwork;
  artwork.title = std::move(title);
  artwork.description = "uploaded";
  artwork.published_at =
      tagimg::domain::Timestamp{std::chrono::seconds{1'700'001'000}};
  return artwork;
}

long long count_scalar(soci::session &sql, const std::string &statement,
                       const std::string &value) {
  long long result = 0;
  soci::statement st =
      (sql.prepare << statement, soci::into(result), soci::use(value));
  st.execute(true);
  return result;
}

template <typename Container>
std::string uuid_array_literal(const Container &ids) {
  std::string result = "{";
  bool first = true;
  for (const auto &id : ids) {
    if (!first) {
      result.push_back(',');
    }
    first = false;
    result += std::string(id);
  }
  result.push_back('}');
  return result;
}

void cleanup(soci::session &sql, const std::string &artwork_id) {
  if (!artwork_id.empty()) {
    sql << "DELETE FROM artworks WHERE id = CAST(:id AS uuid)",
        soci::use(artwork_id);
  }
  const std::string entity_ids =
      uuid_array_literal<std::initializer_list<std::string_view>>(
          {kEntityA, kEntityB});
  sql << "DELETE FROM images WHERE entity_id = ANY(CAST(:ids AS uuid[]))",
      soci::use(entity_ids);
  sql << "DELETE FROM tags WHERE id IN "
         "(SELECT tag_id FROM tag_name "
         " WHERE name IN (:category, :existing, :scanned))",
      soci::use(kCategoryName), soci::use(kExistingName),
      soci::use(kScannedName);
  sql << "DELETE FROM tag_name WHERE name IN (:category, :existing, :scanned)",
      soci::use(kCategoryName), soci::use(kExistingName),
      soci::use(kScannedName);
  sql << "DELETE FROM tags WHERE id = CAST(:id AS uuid)",
      soci::use(kTagId);
}

struct ScopedCleanup {
  soci::session &sql;
  std::string artwork_id;

  ~ScopedCleanup() {
    cleanup(sql, artwork_id);
  }
};

std::string find_root_tag(soci::session &sql) {
  std::string id;
  soci::indicator indicator = soci::i_null;
  sql << "SELECT t.id::text FROM tags t "
         "JOIN tag_name n ON n.tag_id = t.id "
         "WHERE t.parent_id IS NULL AND n.type = 'standard' "
         "  AND n.name = 'wd14scan' LIMIT 1",
      soci::into(id, indicator);
  if (indicator == soci::i_null) {
    return {};
  }
  return id;
}

std::string create_category(soci::session &sql, const std::string &root_id) {
  std::string category_id;
  sql << "INSERT INTO tags (parent_id) VALUES (CAST(:parent AS uuid)) "
         "RETURNING id::text",
      soci::into(category_id), soci::use(root_id);
  sql << "INSERT INTO tag_name (tag_id, type, name) "
         "VALUES (CAST(:id AS uuid), 'standard'::tag_name_type, :name)",
      soci::use(category_id), soci::use(kCategoryName);
  return category_id;
}

void create_existing_tag(soci::session &sql, const std::string &category_id) {
  sql << "INSERT INTO tags (id, parent_id) "
         "VALUES (CAST(:id AS uuid), CAST(:parent AS uuid))",
      soci::use(kTagId), soci::use(category_id);
  sql << "INSERT INTO tag_name (tag_id, type, name) "
         "VALUES (CAST(:id AS uuid), 'standard'::tag_name_type, :name)",
      soci::use(kTagId), soci::use(kExistingName);
}

} // namespace

TEST(UploadedArtworkWriter, WritesArtworkImagesEmbeddingsAndTags) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  soci::session &sql = *env.sql;
  tagimg::TagimgRepository &repository = *env.repository;
  ScopedCleanup guard{sql};
  cleanup(sql, guard.artwork_id);

  const std::string root_id = find_root_tag(sql);
  if (root_id.empty()) {
    GTEST_SKIP() << "root tag wd14scan not found";
  }
  ASSERT_FALSE(root_id.empty());

  const std::string category_id = create_category(sql, root_id);
  create_existing_tag(sql, category_id);

  tagimg::UploadedArtworkInput input;
  input.artwork = make_artwork(std::nullopt);

  tagimg::domain::NewImage first = make_image(kEntityA);
  first.tags.push_back(
      {tagimg::domain::TagId{kTagId}, "", ""});
  // 重复的已有标签必须去重。
  first.tags.push_back(
      {tagimg::domain::TagId{kTagId}, "", ""});
  first.tags.push_back(
      {std::nullopt, kScannedName, kCategoryName});
  input.images.push_back(std::move(first));

  tagimg::domain::NewImage second = make_image(kEntityB);
  second.tags.push_back(
      {tagimg::domain::TagId{kTagId}, "", ""});
  input.images.push_back(std::move(second));

  const auto saved = repository.save_uploaded_artwork(input);
  ASSERT_TRUE(saved);
  ASSERT_EQ(saved->image_ids.size(), 2U);
  guard.artwork_id = saved->artwork_id;

  // 标题缺失写成 SQL NULL。
  {
    soci::indicator indicator = soci::i_ok;
    std::string title;
    sql << "SELECT title FROM artworks WHERE id = CAST(:id AS uuid)",
        soci::into(title, indicator), soci::use(saved->artwork_id);
    EXPECT_EQ(indicator, soci::i_null) << "标题缺失写 NULL";
  }

  EXPECT_EQ(count_scalar(sql,
                         "SELECT count(*) FROM images "
                         "WHERE entity_id = ANY(CAST(:ids AS uuid[]))",
                         uuid_array_literal<std::initializer_list<std::string_view>>(
                             {kEntityA, kEntityB})),
            2)
      << "两张图片已入库";

  EXPECT_EQ(count_scalar(sql,
                         "SELECT count(*) FROM artwork_images "
                         "WHERE artwork_id = CAST(:id AS uuid)",
                         saved->artwork_id),
            2)
      << "作品挂两张图片";

  long long position_zero = -1;
  sql << "SELECT position FROM artwork_images "
         "WHERE artwork_id = CAST(:artwork AS uuid) "
         "  AND image_id = CAST(:image AS uuid)",
      soci::into(position_zero), soci::use(saved->artwork_id),
      soci::use(saved->image_ids[0]);
  EXPECT_EQ(position_zero, 0);

  long long position_one = -1;
  sql << "SELECT position FROM artwork_images "
         "WHERE artwork_id = CAST(:artwork AS uuid) "
         "  AND image_id = CAST(:image AS uuid)",
      soci::into(position_one), soci::use(saved->artwork_id),
      soci::use(saved->image_ids[1]);
  EXPECT_EQ(position_one, 1);

  EXPECT_EQ(count_scalar(sql,
                         "SELECT count(*) FROM chinese_clip_vit_large_patch14 "
                         "WHERE image_id = ANY(CAST(:ids AS uuid[])) "
                         "  AND vector_dims(embedding) = 768",
                         uuid_array_literal(saved->image_ids)),
            2)
      << "两张图片都有 768 维向量";

  EXPECT_EQ(count_scalar(sql,
                         "SELECT count(*) FROM image_tags "
                         "WHERE image_id = CAST(:id AS uuid)",
                         saved->image_ids[0]),
            2)
      << "第一张图有已有标签和新扫描标签（重复引用已去重）";
  EXPECT_EQ(count_scalar(sql,
                         "SELECT count(*) FROM image_tags "
                         "WHERE image_id = CAST(:id AS uuid)",
                         saved->image_ids[1]),
            1)
      << "第二张图只有已有标签";

  // 新扫描标签创建在分类下。
  {
    long long count = 0;
    soci::statement st =
        (sql.prepare << "SELECT count(*) FROM image_tags it "
                        "JOIN tags t ON t.id = it.tag_id "
                        "JOIN tag_name n ON n.tag_id = t.id "
                        "WHERE it.image_id = CAST(:image AS uuid) "
                        "  AND t.parent_id = CAST(:category AS uuid) "
                        "  AND n.name = :name",
         soci::into(count), soci::use(saved->image_ids[0]),
         soci::use(category_id), soci::use(kScannedName));
    st.execute(true);
    EXPECT_EQ(count, 1) << "新标签挂在分类下";
  }

  // scan_at 被尊重，taken_at 按本地墙上时间写入。
  {
    std::string scan_at;
    sql << "SELECT to_char(scan_at AT TIME ZONE 'UTC', "
           "'YYYY-MM-DD\"T\"HH24:MI:SS\"Z\"') FROM images "
           "WHERE entity_id = CAST(:id AS uuid)",
        soci::into(scan_at), soci::use(kEntityA);
    EXPECT_EQ(scan_at, "2023-11-14T22:21:40Z");
  }
  {
    std::string taken_at;
    sql << "SELECT to_char(taken_at, 'YYYY-MM-DD HH24:MI:SS') FROM images "
           "WHERE entity_id = CAST(:id AS uuid)",
        soci::into(taken_at), soci::use(kEntityA);
    EXPECT_EQ(taken_at, "2023-11-14 22:13:20");
  }
  {
    int width = 0;
    int height = 0;
    sql << "SELECT width, height FROM images "
           "WHERE entity_id = CAST(:id AS uuid)",
        soci::into(width), soci::into(height), soci::use(kEntityA);
    EXPECT_EQ(width, 640);
    EXPECT_EQ(height, 480);
  }
}

TEST(UploadedArtworkWriter, RejectsEmptyImages) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  tagimg::TagimgRepository &repository = *env.repository;

  tagimg::UploadedArtworkInput input;
  input.artwork = make_artwork("empty");
  const auto saved = repository.save_uploaded_artwork(input);
  ASSERT_FALSE(saved);
  EXPECT_EQ(saved.error(), TagimgRepositoryError::InvalidArgument);
}

TEST(UploadedArtworkWriter, RejectsMissingEntityIdAndBadEmbedding) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  tagimg::TagimgRepository &repository = *env.repository;

  {
    tagimg::UploadedArtworkInput input;
    input.artwork = make_artwork("missing entity");
    tagimg::domain::NewImage image = make_image(kEntityA);
    image.entity_id.reset();
    input.images.push_back(std::move(image));
    const auto saved = repository.save_uploaded_artwork(input);
    ASSERT_FALSE(saved);
    EXPECT_EQ(saved.error(), TagimgRepositoryError::InvalidArgument);
  }

  {
    tagimg::UploadedArtworkInput input;
    input.artwork = make_artwork("missing embedding");
    tagimg::domain::NewImage image = make_image(kEntityA);
    image.embedding.reset();
    input.images.push_back(std::move(image));
    const auto saved = repository.save_uploaded_artwork(input);
    ASSERT_FALSE(saved);
    EXPECT_EQ(saved.error(), TagimgRepositoryError::InvalidArgument);
  }

  {
    tagimg::UploadedArtworkInput input;
    input.artwork = make_artwork("bad embedding");
    tagimg::domain::NewImage image = make_image(kEntityA);
    image.embedding = std::vector<float>(3, 0.0F);
    input.images.push_back(std::move(image));
    const auto saved = repository.save_uploaded_artwork(input);
    ASSERT_FALSE(saved);
    EXPECT_EQ(saved.error(), TagimgRepositoryError::InvalidArgument);
  }
}

TEST(UploadedArtworkWriter, RejectsDuplicateEntityInInput) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  tagimg::TagimgRepository &repository = *env.repository;

  tagimg::UploadedArtworkInput input;
  input.artwork = make_artwork("duplicate in input");
  input.images.push_back(make_image(kEntityA));
  input.images.push_back(make_image(kEntityA));

  const auto saved = repository.save_uploaded_artwork(input);
  ASSERT_FALSE(saved);
  EXPECT_EQ(saved.error(), TagimgRepositoryError::DuplicateImage);
}

TEST(UploadedArtworkWriter, RejectsDuplicateEntityInDatabase) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  soci::session &sql = *env.sql;
  tagimg::TagimgRepository &repository = *env.repository;
  ScopedCleanup guard{sql};
  cleanup(sql, guard.artwork_id);

  sql << "INSERT INTO images (entity_id) VALUES (CAST(:id AS uuid))",
      soci::use(kEntityA);

  tagimg::UploadedArtworkInput input;
  input.artwork = make_artwork("duplicate in database");
  input.images.push_back(make_image(kEntityA));

  const auto saved = repository.save_uploaded_artwork(input);
  ASSERT_FALSE(saved);
  EXPECT_EQ(saved.error(), TagimgRepositoryError::DuplicateImage);
}

TEST(UploadedArtworkWriter, RejectsUnknownExistingTag) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  soci::session &sql = *env.sql;
  tagimg::TagimgRepository &repository = *env.repository;
  ScopedCleanup guard{sql};
  cleanup(sql, guard.artwork_id);

  if (find_root_tag(sql).empty()) {
    GTEST_SKIP() << "root tag wd14scan not found";
  }

  tagimg::UploadedArtworkInput input;
  input.artwork = make_artwork("unknown tag");
  tagimg::domain::NewImage image = make_image(kEntityA);
  image.tags.push_back({tagimg::domain::TagId{
                            "ffffffff-ffff-4fff-8fff-ffffffffffff"},
                        "", ""});
  input.images.push_back(std::move(image));

  const auto saved = repository.save_uploaded_artwork(input);
  ASSERT_FALSE(saved);
  EXPECT_EQ(saved.error(), TagimgRepositoryError::UnknownTag);

  EXPECT_EQ(count_scalar(sql,
                         "SELECT count(*) FROM artworks WHERE title = :title",
                         "unknown tag"),
            0)
      << "失败事务已回滚";
}

TEST(UploadedArtworkWriter, RejectsMissingTagCategory) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  soci::session &sql = *env.sql;
  tagimg::TagimgRepository &repository = *env.repository;
  ScopedCleanup guard{sql};
  cleanup(sql, guard.artwork_id);

  if (find_root_tag(sql).empty()) {
    GTEST_SKIP() << "root tag wd14scan not found";
  }

  tagimg::UploadedArtworkInput input;
  input.artwork = make_artwork("missing category");
  tagimg::domain::NewImage image = make_image(kEntityA);
  image.tags.push_back({std::nullopt, kScannedName,
                        kMissingCategory});
  input.images.push_back(std::move(image));

  const auto saved = repository.save_uploaded_artwork(input);
  ASSERT_FALSE(saved);
  EXPECT_EQ(saved.error(), TagimgRepositoryError::TagHierarchyMissing);
}
