// Chinese-CLIP 向量的数据库测试（迁移自 tools/clip_db_smoke.cpp）。
//
// 只碰自建的临时数据（固定 UUID 的游离图片），跑完全部删除，不影响现有图片。
// 覆盖：
//   1. 列出缺少向量的图片，确认查询可用；
//   2. 对缺向量的图片写入 768 维向量，再读回比对维度与余弦；
//   3. 写入后该图片不再出现在缺向量列表里；
//   4. 维度不符的写入被拒绝。
#include <cmath>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "support/db_fixture.hpp"

namespace {

constexpr std::size_t kDim = 768;
// 一次取回库里全部缺向量图片，保证自建的图片一定落在结果里。
constexpr std::size_t kListLimit = 100'000;

// 用 std::string 而不是 const char*：soci 的 use() 不接受 const char*。
const std::string kImageA = "7ec5a100-0000-4000-8000-000000000001";
const std::string kImageB = "7ec5a100-0000-4000-8000-000000000002";

// 造一个确定性的单位向量，便于重复核对写入和读回是否一致。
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

double cosine(const std::vector<float> &left, const std::vector<float> &right) {
  double dot = 0.0;
  for (std::size_t index = 0; index < left.size() && index < right.size();
       ++index) {
    dot += static_cast<double>(left[index]) * static_cast<double>(right[index]);
  }
  return dot;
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

// 删除本轮造出来的全部临时数据；向量行由外键级联清理。
void cleanup(soci::session &sql) {
  const std::string images = uuid_array_literal({kImageA, kImageB});
  sql << "DELETE FROM images WHERE id = ANY(CAST(:ids AS uuid[]))",
      soci::use(images);
}

void insert_image(soci::session &sql, const std::string &image_id) {
  sql << "INSERT INTO images (id) VALUES (CAST(:id AS uuid))",
      soci::use(image_id);
}

const tagimg::ImageEmbeddingRow *
find_row(const std::vector<tagimg::ImageEmbeddingRow> &rows,
         const std::string &image_id) {
  for (const tagimg::ImageEmbeddingRow &row : rows) {
    if (row.image_id == image_id) {
      return &row;
    }
  }
  return nullptr;
}

} // namespace

TEST(Embeddings, ClipEmbeddingRoundTrip) {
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

  cleanup(sql);
  insert_image(sql, kImageA);
  insert_image(sql, kImageB);

  // 1. 列出缺少向量的图片，确认查询可用。
  const auto missing = repository.list_images_missing_embedding(kListLimit, 0);
  ASSERT_TRUE(missing) << "列出缺少向量的图片";
  const tagimg::ImageEmbeddingRow *row_a = find_row(*missing, kImageA);
  ASSERT_NE(row_a, nullptr) << "缺向量列表包含刚造的图片 A";
  EXPECT_FALSE(row_a->entity_id.has_value()) << "刚造的图片没有 entity_id";
  EXPECT_NE(find_row(*missing, kImageB), nullptr)
      << "缺向量列表包含刚造的图片 B";

  // 2. 对缺向量的图片写入，再读回比对。
  const std::vector<float> values = make_vector(7);
  const auto written = repository.save_clip_embeddings({{kImageA, values}});
  ASSERT_TRUE(written) << "写入向量";
  EXPECT_EQ(*written, std::size_t{1}) << "写入一条向量";

  const auto found = repository.find_clip_embedding(kImageA);
  ASSERT_TRUE(found) << "读回向量";
  ASSERT_TRUE(found->has_value()) << "读回已写入的向量";
  EXPECT_EQ((*found)->size(), kDim) << "向量维度为 768";
  EXPECT_NEAR(cosine(values, **found), 1.0, 1e-3) << "读回向量与写入一致";

  // 3. 再列出缺向量，刚写入的那张不应再出现。
  const auto after = repository.list_images_missing_embedding(kListLimit, 0);
  ASSERT_TRUE(after) << "再次列出缺少向量的图片";
  EXPECT_EQ(find_row(*after, kImageA), nullptr) << "写入后不再缺向量";
  EXPECT_NE(find_row(*after, kImageB), nullptr) << "未写入的图片仍然缺向量";

  // 4. 维度不符必须被拒绝。
  const auto bad = repository.save_clip_embeddings({{kImageA, {1.0F, 2.0F}}});
  EXPECT_FALSE(bad) << "维度不符被拒绝";
  if (!bad) {
    EXPECT_EQ(bad.error(), tagimg::TagimgRepositoryError::InvalidArgument)
        << "维度不符返回 InvalidArgument";
  }
}