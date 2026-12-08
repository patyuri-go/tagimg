// 批量删除图片的数据库测试（迁移自 tools/delete_images_smoke.cpp）。
//
// 只碰自建的临时数据（固定 UUID），跑完全部删除，不影响现有数据。覆盖：
//   1. 删除作品内图片和游离图片，作品保留；
//   2. 作品失去图片后 updated_at 刷新，未受影响的作品不变；
//   3. image_tags 和 CLIP 向量随图片级联删除；
//   4. 不存在的图片 ID 忽略，并按请求顺序返回；
//   5. 空数组返回 InvalidArgument；
//   6. 混入非法 UUID 时整单失败，合法图片保持不变；
//   7. 重复 ID 去重；共用图片从所有作品移除；
//   8. 作品失去最后一张图片后变空，但作品行保留。
#include <cstddef>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "support/db_fixture.hpp"

namespace {

// 用 std::string 而不是 const char*：soci 的 use() 不接受 const char*。
const std::string kArtworkA = "7ec5b000-0000-4000-8000-000000000101";
const std::string kArtworkB = "7ec5b000-0000-4000-8000-000000000102";
const std::string kArtworkC = "7ec5b000-0000-4000-8000-000000000103";

const std::string kImageA1 = "7ec5b000-0000-4000-8000-000000000111";
const std::string kImageA2 = "7ec5b000-0000-4000-8000-000000000112";
const std::string kImageShared = "7ec5b000-0000-4000-8000-000000000113";
const std::string kImageB1 = "7ec5b000-0000-4000-8000-000000000114";
const std::string kImageC1 = "7ec5b000-0000-4000-8000-000000000115";
const std::string kImageOrphan = "7ec5b000-0000-4000-8000-000000000116";

const std::string kTag = "7ec5b000-0000-4000-8000-0000000001e1";
const std::string kMissingImage1 = "7ec5b000-0000-4000-8000-0000000001f1";
const std::string kMissingImage2 = "7ec5b000-0000-4000-8000-0000000001f2";
const std::string kOldTimestamp = "2000-01-01T00:00:00Z";

std::string uuid_array_literal(const std::vector<std::string> &ids) {
  std::string literal = "{";
  for (std::size_t index = 0; index < ids.size(); ++index) {
    if (index != 0) {
      literal.push_back(',');
    }
    literal += ids[index];
  }
  literal.push_back('}');
  return literal;
}

// 删除本轮造出来的全部临时数据；关联表由外键级联清理。
void cleanup(soci::session &sql) {
  const std::string artworks =
      uuid_array_literal({kArtworkA, kArtworkB, kArtworkC});
  sql << "DELETE FROM artworks WHERE id = ANY(CAST(:ids AS uuid[]))",
      soci::use(artworks);
  const std::string images = uuid_array_literal(
      {kImageA1, kImageA2, kImageShared, kImageB1, kImageC1, kImageOrphan});
  sql << "DELETE FROM images WHERE id = ANY(CAST(:ids AS uuid[]))",
      soci::use(images);
  const std::string tags = uuid_array_literal({kTag});
  sql << "DELETE FROM tags WHERE id = ANY(CAST(:ids AS uuid[]))",
      soci::use(tags);
}

void insert_artwork(soci::session &sql, const std::string &artwork_id,
                    const std::string &title) {
  sql << "INSERT INTO artworks (id, title) VALUES (CAST(:id AS uuid), :title)",
      soci::use(artwork_id), soci::use(title);
}

void insert_image(soci::session &sql, const std::string &image_id) {
  sql << "INSERT INTO images (id) VALUES (CAST(:id AS uuid))",
      soci::use(image_id);
}

void attach(soci::session &sql, const std::string &artwork_id,
            const std::string &image_id, int position) {
  sql << "INSERT INTO artwork_images (artwork_id, image_id, position) "
         "VALUES (CAST(:artwork AS uuid), CAST(:image AS uuid), :position)",
      soci::use(artwork_id), soci::use(image_id), soci::use(position);
}

void insert_tag(soci::session &sql, const std::string &tag_id) {
  sql << "INSERT INTO tags (id) VALUES (CAST(:id AS uuid))", soci::use(tag_id);
}

void tag_image(soci::session &sql, const std::string &image_id,
               const std::string &tag_id) {
  sql << "INSERT INTO image_tags (image_id, tag_id) "
         "VALUES (CAST(:image AS uuid), CAST(:tag AS uuid))",
      soci::use(image_id), soci::use(tag_id);
}

std::string zero_embedding() {
  std::string embedding = "[";
  for (int index = 0; index < 768; ++index) {
    if (index != 0) {
      embedding.push_back(',');
    }
    embedding.push_back('0');
  }
  embedding.push_back(']');
  return embedding;
}

void insert_clip(soci::session &sql, const std::string &image_id) {
  const std::string embedding = zero_embedding();
  sql << "INSERT INTO chinese_clip_vit_large_patch14 (image_id, embedding) "
         "VALUES (CAST(:image AS uuid), CAST(:embedding AS vector))",
      soci::use(image_id), soci::use(embedding);
}

long long count_scalar(soci::session &sql, const std::string &statement,
                       const std::string &id) {
  long long value = 0;
  soci::statement st =
      (sql.prepare << statement, soci::into(value), soci::use(id));
  st.execute(true);
  return value;
}

long long artwork_count(soci::session &sql, const std::string &artwork_id) {
  return count_scalar(
      sql, "SELECT count(*) FROM artworks WHERE id = CAST(:id AS uuid)",
      artwork_id);
}

long long image_count(soci::session &sql, const std::string &image_id) {
  return count_scalar(
      sql, "SELECT count(*) FROM images WHERE id = CAST(:id AS uuid)",
      image_id);
}

long long attach_count(soci::session &sql, const std::string &image_id) {
  return count_scalar(sql,
                      "SELECT count(*) FROM artwork_images "
                      "WHERE image_id = CAST(:id AS uuid)",
                      image_id);
}

bool attach_exists(soci::session &sql, const std::string &artwork_id,
                   const std::string &image_id) {
  long long value = 0;
  soci::statement st =
      (sql.prepare << "SELECT count(*) FROM artwork_images "
                      "WHERE artwork_id = CAST(:artwork AS uuid) "
                      "  AND image_id = CAST(:image AS uuid)",
       soci::into(value), soci::use(artwork_id), soci::use(image_id));
  st.execute(true);
  return value == 1;
}

long long image_tag_count(soci::session &sql, const std::string &image_id) {
  return count_scalar(
      sql, "SELECT count(*) FROM image_tags WHERE image_id = CAST(:id AS uuid)",
      image_id);
}

long long clip_count(soci::session &sql, const std::string &image_id) {
  return count_scalar(sql,
                      "SELECT count(*) FROM chinese_clip_vit_large_patch14 "
                      "WHERE image_id = CAST(:id AS uuid)",
                      image_id);
}

void set_old_timestamp(soci::session &sql, const std::string &artwork_id) {
  sql << "UPDATE artworks SET updated_at = CAST(:baseline AS timestamptz) "
         "WHERE id = CAST(:id AS uuid)",
      soci::use(kOldTimestamp), soci::use(artwork_id);
}

bool updated_after_baseline(soci::session &sql, const std::string &artwork_id) {
  long long value = 0;
  soci::statement st =
      (sql.prepare << "SELECT count(*) FROM artworks "
                      "WHERE id = CAST(:id AS uuid) "
                      "  AND updated_at > CAST(:baseline AS timestamptz)",
       soci::into(value), soci::use(artwork_id), soci::use(kOldTimestamp));
  st.execute(true);
  return value == 1;
}

// 清掉上一轮残留后造数：A 有 A1/A2/shared；B 有 shared/B1；
// C 只有 C1；orphan 不属于作品。
void seed(soci::session &sql) {
  cleanup(sql);
  insert_artwork(sql, kArtworkA, "smoke image delete A");
  insert_artwork(sql, kArtworkB, "smoke image delete B");
  insert_artwork(sql, kArtworkC, "smoke image delete C");
  insert_image(sql, kImageA1);
  insert_image(sql, kImageA2);
  insert_image(sql, kImageShared);
  insert_image(sql, kImageB1);
  insert_image(sql, kImageC1);
  insert_image(sql, kImageOrphan);
  attach(sql, kArtworkA, kImageA1, 0);
  attach(sql, kArtworkA, kImageA2, 1);
  attach(sql, kArtworkA, kImageShared, 2);
  attach(sql, kArtworkB, kImageShared, 0);
  attach(sql, kArtworkB, kImageB1, 1);
  attach(sql, kArtworkC, kImageC1, 0);

  insert_tag(sql, kTag);
  for (const std::string &image_id :
       {kImageA1, kImageA2, kImageShared, kImageOrphan}) {
    tag_image(sql, image_id, kTag);
    insert_clip(sql, image_id);
  }

  set_old_timestamp(sql, kArtworkA);
  set_old_timestamp(sql, kArtworkB);
  set_old_timestamp(sql, kArtworkC);
}

} // namespace

TEST(DeleteImages, DeletesArtworkImagesAndOrphanImage) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  soci::session &sql = *env.sql;
  tagimg::TagimgRepository &repository = *env.repository;

  // 断言失败会提前 return，用析构守卫保证临时数据总被清掉。
  struct Cleanup {
    soci::session &sql;
    ~Cleanup() {
      cleanup(sql);
    }
  } guard{sql};

  seed(sql);

  // 1. 删除作品内图片和游离图片：作品 A 保留并仍有 A2/shared。
  const auto result = repository.delete_images({kImageA1, kImageOrphan});
  EXPECT_TRUE(result) << "删除图片成功";
  if (result) {
    EXPECT_EQ(result->deleted_count, std::size_t{2}) << "deleted_count=2";
    EXPECT_TRUE(result->missing_ids.empty()) << "missing_ids 为空";
  }

  EXPECT_EQ(image_count(sql, kImageA1), 0) << "A1 行已删除";
  EXPECT_EQ(image_count(sql, kImageOrphan), 0) << "游离图片行已删除";
  EXPECT_EQ(image_count(sql, kImageA2), 1) << "A2 行保留";
  EXPECT_EQ(image_count(sql, kImageShared), 1) << "共用图片行保留";
  EXPECT_EQ(artwork_count(sql, kArtworkA), 1) << "作品 A 保留";
  EXPECT_TRUE(attach_exists(sql, kArtworkA, kImageA2)) << "A2 仍关联 A";
  EXPECT_TRUE(attach_exists(sql, kArtworkA, kImageShared))
      << "共用图片仍关联 A";
  EXPECT_EQ(attach_count(sql, kImageA1), 0) << "A1 关联已清理";

  EXPECT_EQ(image_tag_count(sql, kImageA1), 0) << "A1 标签级联删除";
  EXPECT_EQ(image_tag_count(sql, kImageOrphan), 0) << "游离图片标签级联删除";
  EXPECT_EQ(image_tag_count(sql, kImageA2), 1) << "A2 标签保留";
  EXPECT_EQ(clip_count(sql, kImageA1), 0) << "A1 向量级联删除";
  EXPECT_EQ(clip_count(sql, kImageOrphan), 0) << "游离图片向量级联删除";
  EXPECT_EQ(clip_count(sql, kImageA2), 1) << "A2 向量保留";

  EXPECT_TRUE(updated_after_baseline(sql, kArtworkA))
      << "作品 A 刷新 updated_at";
  EXPECT_FALSE(updated_after_baseline(sql, kArtworkB)) << "作品 B 未刷新";
  EXPECT_FALSE(updated_after_baseline(sql, kArtworkC)) << "作品 C 未刷新";
}

TEST(DeleteImages, MissingImagesReportedInRequestOrder) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  soci::session &sql = *env.sql;
  tagimg::TagimgRepository &repository = *env.repository;

  struct Cleanup {
    soci::session &sql;
    ~Cleanup() {
      cleanup(sql);
    }
  } guard{sql};

  seed(sql);

  // 2. 不存在的图片：成功返回，missing_ids 按请求顺序返回。
  const auto result =
      repository.delete_images({kMissingImage1, kMissingImage2});
  EXPECT_TRUE(result) << "缺失图片不报错";
  if (result) {
    EXPECT_EQ(result->deleted_count, std::size_t{0})
        << "缺失图片 deleted_count=0";
    EXPECT_EQ(result->missing_ids,
              (std::vector<std::string>{kMissingImage1, kMissingImage2}))
        << "missing_ids 按请求顺序";
  }
  EXPECT_EQ(artwork_count(sql, kArtworkA), 1) << "作品 A 未受影响";
  EXPECT_EQ(image_count(sql, kImageA2), 1) << "A2 未受影响";
}

TEST(DeleteImages, EmptyArrayIsInvalidArgument) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  soci::session &sql = *env.sql;
  tagimg::TagimgRepository &repository = *env.repository;

  struct Cleanup {
    soci::session &sql;
    ~Cleanup() {
      cleanup(sql);
    }
  } guard{sql};

  seed(sql);

  // 3. 空数组为非法参数。
  const auto result = repository.delete_images({});
  EXPECT_TRUE(!result &&
              result.error() == tagimg::TagimgRepositoryError::InvalidArgument)
      << "空数组返回 InvalidArgument";
}

TEST(DeleteImages, InvalidUuidAbortsWholeTransaction) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  soci::session &sql = *env.sql;
  tagimg::TagimgRepository &repository = *env.repository;

  struct Cleanup {
    soci::session &sql;
    ~Cleanup() {
      cleanup(sql);
    }
  } guard{sql};

  seed(sql);

  // 4. 混入非法 UUID：整单失败，合法图片 A2 保持原样。
  const auto result = repository.delete_images({kImageA2, "not-a-uuid"});
  EXPECT_TRUE(!result &&
              result.error() == tagimg::TagimgRepositoryError::InvalidArgument)
      << "非法 UUID 返回 InvalidArgument";
  EXPECT_EQ(image_count(sql, kImageA2), 1) << "非法 UUID 不删除 A2";
  EXPECT_TRUE(attach_exists(sql, kArtworkA, kImageA2))
      << "非法 UUID 不破坏 A2 关联";
  EXPECT_EQ(image_tag_count(sql, kImageA2), 1) << "非法 UUID 不删除 A2 标签";
  EXPECT_EQ(clip_count(sql, kImageA2), 1) << "非法 UUID 不删除 A2 向量";
}

TEST(DeleteImages, DuplicateIdsDeduplicated) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  soci::session &sql = *env.sql;
  tagimg::TagimgRepository &repository = *env.repository;

  struct Cleanup {
    soci::session &sql;
    ~Cleanup() {
      cleanup(sql);
    }
  } guard{sql};

  seed(sql);

  // 5. 重复 ID 去重；共用图片从 A、B 两个作品中移除。
  const auto result = repository.delete_images({kImageShared, kImageShared});
  EXPECT_TRUE(result) << "重复 ID 删除成功";
  if (result) {
    EXPECT_EQ(result->deleted_count, std::size_t{1})
        << "重复 ID deleted_count=1";
    EXPECT_TRUE(result->missing_ids.empty()) << "重复 ID missing_ids 为空";
  }
  EXPECT_EQ(image_count(sql, kImageShared), 0) << "共用图片行已删除";
  EXPECT_EQ(attach_count(sql, kImageShared), 0) << "共用图片关联已清理";
  EXPECT_TRUE(attach_exists(sql, kArtworkA, kImageA2)) << "A2 仍关联 A";
  EXPECT_TRUE(attach_exists(sql, kArtworkB, kImageB1)) << "B1 仍关联 B";
  EXPECT_TRUE(updated_after_baseline(sql, kArtworkA)) << "作品 A 再次刷新";
  EXPECT_TRUE(updated_after_baseline(sql, kArtworkB))
      << "作品 B 刷新 updated_at";
  EXPECT_FALSE(updated_after_baseline(sql, kArtworkC)) << "作品 C 仍未刷新";
  EXPECT_EQ(image_tag_count(sql, kImageShared), 0) << "共用图片标签级联删除";
  EXPECT_EQ(clip_count(sql, kImageShared), 0) << "共用图片向量级联删除";
}

TEST(DeleteImages, DeletingLastImageKeepsArtworkRow) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  soci::session &sql = *env.sql;
  tagimg::TagimgRepository &repository = *env.repository;

  struct Cleanup {
    soci::session &sql;
    ~Cleanup() {
      cleanup(sql);
    }
  } guard{sql};

  seed(sql);

  // 6. 删除 B、C 的最后一张图片：作品行保留但图片列表变空。
  const auto result = repository.delete_images({kImageB1, kImageC1});
  EXPECT_TRUE(result) << "删除最后图片成功";
  if (result) {
    EXPECT_EQ(result->deleted_count, std::size_t{2})
        << "最后图片 deleted_count=2";
    EXPECT_TRUE(result->missing_ids.empty()) << "最后图片 missing_ids 为空";
  }
  EXPECT_EQ(artwork_count(sql, kArtworkB), 1) << "作品 B 保留";
  EXPECT_EQ(artwork_count(sql, kArtworkC), 1) << "作品 C 保留";
  EXPECT_EQ(attach_count(sql, kImageB1), 0) << "B1 关联已清理";
  EXPECT_EQ(attach_count(sql, kImageC1), 0) << "C1 关联已清理";
  EXPECT_EQ(image_count(sql, kImageB1), 0) << "B1 行已删除";
  EXPECT_EQ(image_count(sql, kImageC1), 0) << "C1 行已删除";
  EXPECT_TRUE(updated_after_baseline(sql, kArtworkB))
      << "作品 B 刷新 updated_at";
  EXPECT_TRUE(updated_after_baseline(sql, kArtworkC))
      << "作品 C 刷新 updated_at";
  EXPECT_TRUE(attach_exists(sql, kArtworkA, kImageA2)) << "作品 A 仍保留 A2";
}