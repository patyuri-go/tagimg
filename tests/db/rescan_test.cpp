// 作品写入事务对象的数据库测试（迁移自 tools/rescan_db_smoke.cpp）。
//
// 只碰自建的临时数据（固定 UUID + smoke_ 前缀的标签名），跑完全部删除，
// 不影响现有作品。覆盖：
//   1. 事务对象能一次写入标题、向量、扫描标签与 scan_at；
//   2. 扫描标签只增不删，重复添加不会重复挂载，手动标签不受影响；
//   3. 不 commit 直接析构时整单回滚，旧向量保持原样；
//   4. 维度不符 / 作品不存在等失败路径；
//   5. 向量按 image_id 替换而不是新增。
#include <cmath>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "support/db_fixture.hpp"

namespace {

constexpr std::size_t kDim = 768;

// 用 std::string 而不是 const char*：soci 的 use() 不接受 const char*。
const std::string kArtworkId = "7ec5a000-0000-4000-8000-000000000001";
const std::string kMissingArtworkId = "7ec5a000-0000-4000-8000-0000000000ff";
const std::string kImageA = "7ec5a000-0000-4000-8000-000000000011";
const std::string kImageB = "7ec5a000-0000-4000-8000-000000000012";
const std::string kCategoryName = "smokecat";
const std::string kTagAlpha = "smoke_tag_alpha";
const std::string kTagBeta = "smoke_tag_beta";
const std::string kTagManual = "smoke_tag_manual";
const std::string kInitialTitle = "smoke rescan";
const std::string kCommittedTitle = "smoke rescanned";

// 造一个确定性的单位向量，便于核对写入和读回是否一致。
std::vector<float> make_vector(std::size_t seed) {
  std::vector<float> values(kDim, 0.0F);
  for (std::size_t index = 0; index < kDim; ++index) {
    values[index] = static_cast<float>((index * 31 + seed * 17) % 200 - 100);
  }
  double squared = 0.0;
  for (float value : values) {
    squared += static_cast<double>(value) * static_cast<double>(value);
  }
  const double length = squared > 0.0 ? std::sqrt(squared) : 1.0;
  for (float &value : values) {
    value = static_cast<float>(static_cast<double>(value) / length);
  }
  return values;
}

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

// 删除本轮造出来的全部临时数据；顺序按外键依赖。
void cleanup(soci::session &sql) {
  sql << "DELETE FROM artworks WHERE id = CAST(:id AS uuid)",
      soci::use(kArtworkId);
  const std::string images = uuid_array_literal({kImageA, kImageB});
  sql << "DELETE FROM images WHERE id = ANY(CAST(:ids AS uuid[]))",
      soci::use(images);
  sql << "DELETE FROM tags WHERE id IN ("
         "  SELECT tag_id FROM tag_name WHERE name IN (:a, :b, :c, :d))",
      soci::use(kTagAlpha), soci::use(kTagBeta), soci::use(kTagManual),
      soci::use(kCategoryName);
}

std::optional<std::string> find_root_tag(soci::session &sql) {
  soci::rowset<soci::row> rows =
      (sql.prepare << "SELECT t.id::text FROM tags t "
                      "JOIN tag_name n ON n.tag_id = t.id "
                      "WHERE n.type = 'standard' AND n.name = 'wd14scan' "
                      "  AND t.parent_id IS NULL LIMIT 1");
  const auto row = rows.begin();
  if (row == rows.end()) {
    return std::nullopt;
  }
  return row->get<std::string>(0);
}

std::string find_or_create_category(soci::session &sql,
                                    const std::string &root_id) {
  soci::rowset<soci::row> rows =
      (sql.prepare << "SELECT t.id::text FROM tags t "
                      "JOIN tag_name n ON n.tag_id = t.id "
                      "WHERE n.type = 'standard' AND n.name = :name "
                      "  AND t.parent_id = CAST(:parent AS uuid) LIMIT 1",
       soci::use(kCategoryName), soci::use(root_id));
  const auto row = rows.begin();
  if (row != rows.end()) {
    return row->get<std::string>(0);
  }
  std::string created;
  sql << "INSERT INTO tags (parent_id) VALUES (CAST(:parent AS uuid)) "
         "RETURNING id::text",
      soci::into(created), soci::use(root_id);
  sql << "INSERT INTO tag_name (tag_id, type, name) "
         "VALUES (CAST(:id AS uuid), 'standard'::tag_name_type, :name)",
      soci::use(created), soci::use(kCategoryName);
  return created;
}

// 只带一个参数的作品级计数。
long long count_scalar(soci::session &sql, const std::string &statement,
                       const std::string &id) {
  long long value = 0;
  soci::statement st =
      (sql.prepare << statement, soci::into(value), soci::use(id));
  st.execute(true);
  return value;
}

long long count_scalar2(soci::session &sql, const std::string &statement,
                        const std::string &first, const std::string &second) {
  long long value = 0;
  soci::statement st = (sql.prepare << statement, soci::into(value),
                        soci::use(first), soci::use(second));
  st.execute(true);
  return value;
}

std::string embedding_text(soci::session &sql, const std::string &image_id) {
  std::string text;
  soci::indicator indicator = soci::i_null;
  sql << "SELECT embedding::text FROM chinese_clip_vit_large_patch14 "
         "WHERE image_id = CAST(:id AS uuid)",
      soci::into(text, indicator), soci::use(image_id);
  return indicator == soci::i_ok ? text : std::string();
}

// 清掉上一轮残留后造数：临时作品 + 两张没有 entity_id 的图片，
// 模拟作品内的图片。
void seed_artwork(soci::session &sql) {
  cleanup(sql);
  sql << "INSERT INTO artworks (id, title) "
         "VALUES (CAST(:id AS uuid), :title)",
      soci::use(kArtworkId), soci::use(kInitialTitle);
  const std::string images = uuid_array_literal({kImageA, kImageB});
  sql << "INSERT INTO images (id) "
         "SELECT unnest(CAST(:ids AS uuid[]))",
      soci::use(images);
  sql << "INSERT INTO artwork_images (artwork_id, image_id, position) "
         "SELECT CAST(:artwork AS uuid), t.id, (row_number() OVER ()) - 1 "
         "FROM (SELECT unnest(CAST(:ids AS uuid[])) AS id) t",
      soci::use(kArtworkId), soci::use(images);
}

// 跑 smoke 第 1 段：一次事务写入标题与两条向量后提交，作为后续用例的基线。
// root_id 有值时同时挂上两条扫描标签并刷新 scan_at。
bool seed_committed_artwork(soci::session &sql,
                            tagimg::TagimgRepository &repository,
                            const std::optional<std::string> &root_id) {
  auto opened = repository.begin_artwork_update(kArtworkId);
  if (!opened || !opened->has_value()) {
    return false;
  }

  tagimg::ArtworkUpdateTransaction &txn = **opened;
  const auto embeddings = txn.replace_embeddings(
      {{kImageA, make_vector(1)}, {kImageB, make_vector(2)}});
  bool ok = embeddings && *embeddings == 2;

  if (root_id) {
    (void)find_or_create_category(sql, *root_id);
    const auto tags = txn.add_scanned_tags(
        {{kImageA, {{kTagAlpha, kCategoryName}, {kTagBeta, kCategoryName}}},
         {kImageB, {{kTagAlpha, kCategoryName}, {kTagBeta, kCategoryName}}}});
    ok = ok && tags && *tags == 2;
    const auto scans = txn.touch_image_scans({kImageA, kImageB});
    ok = ok && scans && *scans == 2;
  }

  const auto title = txn.set_title(kCommittedTitle);
  ok = ok && title.has_value();
  const auto committed = txn.commit();
  ok = ok && committed.has_value();
  return ok;
}

} // namespace

TEST(Rescan, WritesTitleEmbeddingsAndScannedTags) {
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

  seed_artwork(sql);

  // 根标签缺失时 smoke 直接跳过，这里同样跳过。
  const auto root_id = find_root_tag(sql);
  if (!root_id) {
    GTEST_SKIP() << "root tag wd14scan not found";
  }
  (void)find_or_create_category(sql, *root_id);

  const std::string images = uuid_array_literal({kImageA, kImageB});
  const std::vector<float> vector_a = make_vector(1);
  const std::vector<float> vector_b = make_vector(2);

  // 1. 正常路径：一次事务写入标题、向量、扫描标签与 scan_at。
  auto opened = repository.begin_artwork_update(kArtworkId);
  EXPECT_TRUE(opened) << "begin_artwork_update 成功";
  ASSERT_TRUE(opened && opened->has_value()) << "作品存在";

  tagimg::ArtworkUpdateTransaction &txn = **opened;
  const auto embeddings =
      txn.replace_embeddings({{kImageA, vector_a}, {kImageB, vector_b}});
  EXPECT_TRUE(embeddings && *embeddings == 2) << "写入两条向量";
  const auto tags = txn.add_scanned_tags(
      {{kImageA, {{kTagAlpha, kCategoryName}, {kTagBeta, kCategoryName}}},
       {kImageB, {{kTagAlpha, kCategoryName}, {kTagBeta, kCategoryName}}}});
  EXPECT_TRUE(tags && *tags == 2) << "挂载两条扫描标签";
  const auto touched = txn.touch_image_scans({kImageA, kImageB});
  EXPECT_TRUE(touched && *touched == 2) << "更新两张图片的 scan_at";
  EXPECT_TRUE(txn.set_title(kCommittedTitle)) << "设置标题";
  EXPECT_TRUE(txn.commit()) << "提交成功";

  EXPECT_EQ(count_scalar(sql,
                         "SELECT count(*) FROM chinese_clip_vit_large_patch14 "
                         "WHERE image_id = ANY(CAST(:ids AS uuid[]))",
                         images),
            2)
      << "向量表有两条";
  EXPECT_EQ(count_scalar(sql,
                         "SELECT count(*) FROM chinese_clip_vit_large_patch14 "
                         "WHERE image_id = ANY(CAST(:ids AS uuid[])) "
                         "  AND vector_dims(embedding) = 768",
                         images),
            2)
      << "向量维度为 768";
  EXPECT_EQ(count_scalar(sql,
                         "SELECT count(DISTINCT it.tag_id) FROM image_tags it "
                         "JOIN artwork_images ai ON ai.image_id = it.image_id "
                         "WHERE ai.artwork_id = CAST(:id AS uuid)",
                         kArtworkId),
            2)
      << "扫描标签挂到图片上";
  EXPECT_EQ(count_scalar(sql,
                         "SELECT count(*) FROM images "
                         "WHERE id = ANY(CAST(:ids AS uuid[])) "
                         "  AND scan_at IS NOT NULL",
                         images),
            2)
      << "scan_at 已更新";
  {
    std::string title;
    sql << "SELECT title FROM artworks WHERE id = CAST(:id AS uuid)",
        soci::into(title), soci::use(kArtworkId);
    EXPECT_EQ(title, kCommittedTitle) << "标题已改写";
  }
}

TEST(Rescan, ScannedTagsOnlyGrow) {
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

  seed_artwork(sql);

  const auto root_id = find_root_tag(sql);
  if (!root_id) {
    GTEST_SKIP() << "root tag wd14scan not found";
  }

  ASSERT_TRUE(seed_committed_artwork(sql, repository, root_id))
      << "写入基线向量与扫描标签";

  // 2. 只增不删：手动标签不受影响，重复添加不会重复挂载。
  std::string manual_id;
  {
    sql << "INSERT INTO tags (parent_id) VALUES (CAST(:parent AS uuid)) "
           "RETURNING id::text",
        soci::into(manual_id), soci::use(*root_id);
    sql << "INSERT INTO tag_name (tag_id, type, name) "
           "VALUES (CAST(:id AS uuid), 'standard'::tag_name_type, :name)",
        soci::use(manual_id), soci::use(kTagManual);
    sql << "INSERT INTO image_tags (image_id, tag_id) "
           "SELECT ai.image_id, CAST(:tag AS uuid) "
           "FROM artwork_images ai "
           "WHERE ai.artwork_id = CAST(:artwork AS uuid)",
        soci::use(manual_id), soci::use(kArtworkId);

    auto opened = repository.begin_artwork_update(kArtworkId);
    ASSERT_TRUE(opened && opened->has_value()) << "重新打开作品写入事务";
    tagimg::ArtworkUpdateTransaction &txn = **opened;
    (void)txn.add_scanned_tags(
        {{kImageA, {{kTagAlpha, kCategoryName}, {kTagBeta, kCategoryName}}},
         {kImageB, {{kTagAlpha, kCategoryName}, {kTagBeta, kCategoryName}}}});
    (void)txn.commit();
  }

  EXPECT_EQ(count_scalar(sql,
                         "SELECT count(DISTINCT it.tag_id) FROM image_tags it "
                         "JOIN artwork_images ai ON ai.image_id = it.image_id "
                         "WHERE ai.artwork_id = CAST(:id AS uuid)",
                         kArtworkId),
            3)
      << "重复添加不产生重复行";
  EXPECT_NE(count_scalar2(sql,
                          "SELECT count(*) FROM image_tags it "
                          "JOIN artwork_images ai ON ai.image_id = it.image_id "
                          "WHERE ai.artwork_id = CAST(:artwork AS uuid) "
                          "  AND it.tag_id = CAST(:tag AS uuid)",
                          kArtworkId, manual_id),
            0)
      << "手动标签仍然存在";
}

TEST(Rescan, RollsBackUncommittedTransaction) {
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

  seed_artwork(sql);
  ASSERT_TRUE(seed_committed_artwork(sql, repository, std::nullopt))
      << "写入基线向量与标题";

  // 3. 不 commit 就析构：整单回滚，旧向量保持原样。
  const std::string before = embedding_text(sql, kImageA);
  ASSERT_FALSE(before.empty()) << "读回旧向量";
  {
    auto opened = repository.begin_artwork_update(kArtworkId);
    ASSERT_TRUE(opened && opened->has_value()) << "打开作品写入事务";
    tagimg::ArtworkUpdateTransaction txn = std::move(**opened);
    (void)txn.replace_embeddings({{kImageA, make_vector(9)}});
    (void)txn.set_title("should roll back");
  }
  EXPECT_EQ(embedding_text(sql, kImageA), before) << "未提交时向量不变";
  {
    std::string title;
    sql << "SELECT title FROM artworks WHERE id = CAST(:id AS uuid)",
        soci::into(title), soci::use(kArtworkId);
    EXPECT_EQ(title, kCommittedTitle) << "未提交时标题不变";
  }
}

TEST(Rescan, RejectsWrongEmbeddingDimension) {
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

  seed_artwork(sql);
  ASSERT_TRUE(seed_committed_artwork(sql, repository, std::nullopt))
      << "写入基线向量与标题";

  const std::string before = embedding_text(sql, kImageA);
  ASSERT_FALSE(before.empty()) << "读回旧向量";

  // 4. 维度不符被拒绝，事务随后回滚，向量不变。
  {
    auto opened = repository.begin_artwork_update(kArtworkId);
    ASSERT_TRUE(opened && opened->has_value()) << "打开作品写入事务";
    tagimg::ArtworkUpdateTransaction txn = std::move(**opened);
    const auto bad = txn.replace_embeddings({{kImageA, {1.0F, 2.0F, 3.0F}}});
    EXPECT_TRUE(!bad &&
                bad.error() == tagimg::TagimgRepositoryError::InvalidArgument)
        << "维度不符返回错误";
  }
  EXPECT_EQ(embedding_text(sql, kImageA), before) << "失败后向量不变";
}

TEST(Rescan, ReplacesEmbeddingByImageId) {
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

  seed_artwork(sql);
  ASSERT_TRUE(seed_committed_artwork(sql, repository, std::nullopt))
      << "写入基线向量与标题";

  const std::string before = embedding_text(sql, kImageA);
  ASSERT_FALSE(before.empty()) << "读回旧向量";

  // 5. 向量按 image_id 替换，不会新增行。
  {
    auto opened = repository.begin_artwork_update(kArtworkId);
    ASSERT_TRUE(opened && opened->has_value()) << "打开作品写入事务";
    tagimg::ArtworkUpdateTransaction &txn = **opened;
    (void)txn.replace_embeddings({{kImageA, make_vector(5)}});
    (void)txn.commit();
  }
  EXPECT_EQ(count_scalar(sql,
                         "SELECT count(*) FROM chinese_clip_vit_large_patch14 "
                         "WHERE image_id = CAST(:id AS uuid)",
                         kImageA),
            1)
      << "替换后仍只有一条";
  EXPECT_NE(embedding_text(sql, kImageA), before) << "替换后值已变化";
}

TEST(Rescan, MissingArtworkReturnsEmptyOptional) {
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

  cleanup(sql);

  // 6. 作品不存在时 begin 返回空 optional，而不是错误。
  const auto opened = repository.begin_artwork_update(kMissingArtworkId);
  EXPECT_TRUE(opened) << "不存在时查询成功";
  EXPECT_TRUE(opened && !opened->has_value()) << "不存在时返回空";
  const auto bad = repository.begin_artwork_update("not-a-uuid");
  EXPECT_TRUE(!bad &&
              bad.error() == tagimg::TagimgRepositoryError::InvalidArgument)
      << "非 uuid 被拒绝";
}