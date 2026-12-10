// TagimgRepository::tag_exists 的数据库测试。
//
// 覆盖：已有标签返回 true；随机 UUID 返回 false；非法 UUID 返回
// InvalidArgument。数据库不可用时整组跳过。
#include <string>

#include <gtest/gtest.h>

#include "support/db_fixture.hpp"

namespace {

std::string random_missing_uuid(soci::session &sql) {
  for (;;) {
    std::string id;
    sql << "SELECT gen_random_uuid()::text", soci::into(id);
    long long count = 0;
    sql << "SELECT count(*) FROM tags WHERE id = CAST(:id AS uuid)",
        soci::into(count), soci::use(id);
    if (count == 0) {
      return id;
    }
  }
}

} // namespace

TEST(TagExists, ExistingIdReturnsTrue) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  soci::session &sql = *env.sql;

  std::string tag_id;
  soci::indicator indicator = soci::i_null;
  sql << "SELECT id::text FROM tags LIMIT 1", soci::into(tag_id, indicator);
  if (indicator == soci::i_null) {
    GTEST_SKIP() << "no tags in database";
  }

  const auto result = env.repository->tag_exists(tag_id);
  ASSERT_TRUE(result) << tagimg::to_string(result.error());
  EXPECT_TRUE(result.value());
}

TEST(TagExists, MissingIdReturnsFalse) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  const std::string missing = random_missing_uuid(*env.sql);

  const auto result = env.repository->tag_exists(missing);
  ASSERT_TRUE(result) << tagimg::to_string(result.error());
  EXPECT_FALSE(result.value());
}

TEST(TagExists, InvalidUuidReturnsInvalidArgument) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();

  for (const std::string &value :
       {std::string("not-a-uuid"), std::string(), std::string("1234")}) {
    const auto result = env.repository->tag_exists(value);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), tagimg::TagimgRepositoryError::InvalidArgument);
  }
}