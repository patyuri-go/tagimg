// upload_tag_path helper 的数据库测试。
//
// 全部用例只操作固定前缀的自建标签树，前后都做递归清理；数据库不可用时
// GTEST_SKIP。路径解析/创建逻辑在 src/graphql/upload_tag_path.cpp。
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "graphql/upload_tag_path.hpp"
#include "support/db_fixture.hpp"

namespace {

using tagimg::graphql_upload::UploadTagInputValue;
using tagimg::graphql_upload::UploadTagResolveError;
using tagimg::graphql_upload::UploadTagResolveResult;

const std::string kRootReuse = "__tagimg_utp_reuse__";
const std::string kRootMissing = "__tagimg_utp_missing__";
const std::string kRootCreate = "__tagimg_utp_create__";
const std::string kRootDeep = "__tagimg_utp_deep__";
const std::string kRootDup = "__tagimg_utp_dup__";
const std::string kRootMix = "__tagimg_utp_mix__";
const std::string kRootAmbiguous = "__tagimg_utp_ambiguous__";

UploadTagInputValue path_tag(std::string path, bool allow_create) {
  UploadTagInputValue value;
  value.path = std::move(path);
  value.allow_create = allow_create;
  return value;
}

UploadTagInputValue id_tag(std::string id, bool allow_create = false) {
  UploadTagInputValue value;
  value.id = std::move(id);
  value.allow_create = allow_create;
  return value;
}

// 删除以 root_name 为根标签的整棵子树，避免污染真实数据。
void remove_subtree(soci::session &sql, const std::string &root_name) {
  const std::string statement = R"sql(
WITH RECURSIVE subtree AS (
  SELECT t.id
  FROM tags t
  JOIN tag_name n ON n.tag_id = t.id
  WHERE n.type = 'standard'
    AND t.parent_id IS NULL
    AND n.name = :root
  UNION ALL
  SELECT child.id
  FROM tags child
  JOIN subtree parent ON child.parent_id = parent.id
)
DELETE FROM tags WHERE id IN (SELECT id FROM subtree)
)sql";
  sql << statement, soci::use(root_name);
}

struct SubtreeGuard {
  soci::session &sql;
  std::string root;

  ~SubtreeGuard() {
    remove_subtree(sql, root);
  }
};

long long count_standard_name(soci::session &sql, const std::string &name) {
  long long count = 0;
  sql << "SELECT count(*) FROM tag_name "
         "WHERE type = 'standard' AND name = :name",
      soci::into(count), soci::use(name);
  return count;
}

long long count_subtree_tags(soci::session &sql, const std::string &root_name) {
  long long count = 0;
  const std::string statement = R"sql(
WITH RECURSIVE subtree AS (
  SELECT t.id
  FROM tags t
  JOIN tag_name n ON n.tag_id = t.id
  WHERE n.type = 'standard'
    AND t.parent_id IS NULL
    AND n.name = :root
  UNION ALL
  SELECT child.id
  FROM tags child
  JOIN subtree parent ON child.parent_id = parent.id
)
SELECT count(*) FROM subtree
)sql";
  sql << statement, soci::into(count), soci::use(root_name);
  return count;
}

std::optional<std::string> parent_id_of(soci::session &sql,
                                        const std::string &tag_id) {
  std::string parent;
  soci::indicator indicator = soci::i_null;
  sql << "SELECT parent_id::text FROM tags WHERE id = CAST(:id AS uuid)",
      soci::into(parent, indicator), soci::use(tag_id);
  if (indicator == soci::i_null) {
    return std::nullopt;
  }
  return parent;
}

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

UploadTagResolveResult resolve(tagimg::TagimgRepository &repository,
                               std::vector<UploadTagInputValue> tags) {
  return tagimg::graphql_upload::resolve_upload_tags(repository, tags);
}

bool expect_invalid(const UploadTagResolveResult &result) {
  if (!result.error.has_value()) {
    ADD_FAILURE() << "expected an InvalidArgument error";
    return false;
  }
  EXPECT_EQ(result.error->code, UploadTagResolveError::InvalidArgument)
      << result.error->message;
  return true;
}

std::string make_segments(std::size_t count) {
  std::string path;
  for (std::size_t index = 0; index < count; ++index) {
    if (!path.empty()) {
      path += "::";
    }
    path += "seg" + std::to_string(index);
  }
  return path;
}

} // namespace

TEST(UploadTagPath, ExistingPathReusesTagWithoutCreating) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  soci::session &sql = *env.sql;
  SubtreeGuard guard{sql, kRootReuse};
  remove_subtree(sql, kRootReuse);

  const auto created = resolve(*env.repository, {path_tag(kRootReuse, true)});
  ASSERT_TRUE(created.ok()) << created.error->message;
  ASSERT_EQ(created.tags.size(), 1U);

  const auto reused = resolve(*env.repository, {path_tag(kRootReuse, false)});
  ASSERT_TRUE(reused.ok()) << reused.error->message;
  ASSERT_EQ(reused.tags.size(), 1U);
  ASSERT_EQ(created.tags[0].id->value, reused.tags[0].id->value);
  EXPECT_EQ(count_standard_name(sql, kRootReuse), 1);
}

TEST(UploadTagPath, MissingPathWithoutAllowCreateFailsAndCreatesNothing) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  soci::session &sql = *env.sql;
  SubtreeGuard guard{sql, kRootMissing};
  remove_subtree(sql, kRootMissing);

  const auto result =
      resolve(*env.repository, {path_tag(kRootMissing + "::child", false)});
  ASSERT_TRUE(expect_invalid(result));
  EXPECT_NE(result.error->message.find("tag path not found"),
            std::string::npos);
  EXPECT_EQ(count_standard_name(sql, kRootMissing), 0);
}

TEST(UploadTagPath, MissingPathWithAllowCreateCreatesEverySegment) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  soci::session &sql = *env.sql;
  SubtreeGuard guard{sql, kRootCreate};
  remove_subtree(sql, kRootCreate);

  const std::string path = kRootCreate + "::mid::leaf";
  const auto result = resolve(*env.repository, {path_tag(path, true)});
  ASSERT_TRUE(result.ok()) << result.error->message;
  ASSERT_EQ(result.tags.size(), 1U);

  const auto leaf = env.repository->find_tag_by_path(path);
  ASSERT_TRUE(leaf);
  ASSERT_EQ(leaf->status, tagimg::TagPathLookupStatus::Found);
  EXPECT_EQ(leaf->tag_id, result.tags[0].id->value);

  const auto root = env.repository->find_tag_by_path(kRootCreate);
  const auto mid = env.repository->find_tag_by_path(kRootCreate + "::mid");
  ASSERT_TRUE(root);
  ASSERT_TRUE(mid);
  ASSERT_EQ(root->status, tagimg::TagPathLookupStatus::Found);
  ASSERT_EQ(mid->status, tagimg::TagPathLookupStatus::Found);
  EXPECT_EQ(parent_id_of(sql, result.tags[0].id->value),
            std::optional<std::string>(mid->tag_id));
  EXPECT_EQ(parent_id_of(sql, mid->tag_id),
            std::optional<std::string>(root->tag_id));
  EXPECT_EQ(count_subtree_tags(sql, kRootCreate), 3);
}

TEST(UploadTagPath, SingleSegmentBecomesRootTag) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  soci::session &sql = *env.sql;
  SubtreeGuard guard{sql, kRootCreate};
  remove_subtree(sql, kRootCreate);

  const auto result = resolve(*env.repository, {path_tag(kRootCreate, true)});
  ASSERT_TRUE(result.ok()) << result.error->message;
  ASSERT_EQ(result.tags.size(), 1U);
  EXPECT_EQ(parent_id_of(sql, result.tags[0].id->value), std::nullopt);
}

TEST(UploadTagPath, DeepPathCreatesAllSegments) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  soci::session &sql = *env.sql;
  SubtreeGuard guard{sql, kRootDeep};
  remove_subtree(sql, kRootDeep);

  const std::string path = kRootDeep + "::aaa::bbb::ccc";
  const auto result = resolve(*env.repository, {path_tag(path, true)});
  ASSERT_TRUE(result.ok()) << result.error->message;
  ASSERT_EQ(result.tags.size(), 1U);

  const auto leaf = env.repository->find_tag_by_path(path);
  ASSERT_TRUE(leaf);
  ASSERT_EQ(leaf->status, tagimg::TagPathLookupStatus::Found);
  EXPECT_EQ(leaf->tag_id, result.tags[0].id->value);

  const auto parent =
      env.repository->find_tag_by_path(kRootDeep + "::aaa::bbb");
  ASSERT_TRUE(parent);
  ASSERT_EQ(parent->status, tagimg::TagPathLookupStatus::Found);
  EXPECT_EQ(parent_id_of(sql, result.tags[0].id->value),
            std::optional<std::string>(parent->tag_id));
  EXPECT_EQ(count_subtree_tags(sql, kRootDeep), 4);
}

TEST(UploadTagPath, DuplicatePathIsResolvedOnceAndReused) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  soci::session &sql = *env.sql;
  SubtreeGuard guard{sql, kRootDup};
  remove_subtree(sql, kRootDup);

  const std::string path = kRootDup + "::child";
  const auto result =
      resolve(*env.repository, {path_tag(path, true), path_tag(path, true)});
  ASSERT_TRUE(result.ok()) << result.error->message;
  ASSERT_EQ(result.tags.size(), 2U);
  EXPECT_EQ(result.tags[0].id->value, result.tags[1].id->value);
  EXPECT_EQ(count_subtree_tags(sql, kRootDup), 2);
}

TEST(UploadTagPath, DuplicatePathAllowCreateUsesAndSemantics) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  soci::session &sql = *env.sql;
  SubtreeGuard guard{sql, kRootMix};
  remove_subtree(sql, kRootMix);

  const std::string path = kRootMix + "::child";
  const auto missing =
      resolve(*env.repository, {path_tag(path, true), path_tag(path, false)});
  ASSERT_TRUE(expect_invalid(missing));
  EXPECT_NE(missing.error->message.find("tag path not found"),
            std::string::npos);
  EXPECT_EQ(count_standard_name(sql, kRootMix), 0);

  const auto created = resolve(*env.repository, {path_tag(path, true)});
  ASSERT_TRUE(created.ok()) << created.error->message;
  ASSERT_EQ(created.tags.size(), 1U);

  const auto existing =
      resolve(*env.repository, {path_tag(path, false), path_tag(path, true)});
  ASSERT_TRUE(existing.ok()) << existing.error->message;
  ASSERT_EQ(existing.tags.size(), 2U);
  EXPECT_EQ(existing.tags[0].id->value, existing.tags[1].id->value);
  EXPECT_EQ(count_subtree_tags(sql, kRootMix), 2);
}

TEST(UploadTagPath, IdAndPathAreMutuallyExclusive) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();

  UploadTagInputValue both;
  both.id = "11111111-2222-4333-8444-555555555555";
  both.path = kRootMissing;
  ASSERT_TRUE(expect_invalid(resolve(*env.repository, {both})));

  UploadTagInputValue neither;
  ASSERT_TRUE(expect_invalid(resolve(*env.repository, {neither})));
}

TEST(UploadTagPath, IdMustNotSetAllowCreate) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();

  const auto result = resolve(
      *env.repository, {id_tag("11111111-2222-4333-8444-555555555555", true)});
  ASSERT_TRUE(expect_invalid(result));
  EXPECT_NE(result.error->message.find("allowCreate"), std::string::npos);
}

TEST(UploadTagPath, InvalidIdFormatFails) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();

  const auto result = resolve(*env.repository, {id_tag("not-a-uuid")});
  ASSERT_TRUE(expect_invalid(result));
  EXPECT_NE(result.error->message.find("valid uuid"), std::string::npos);
}

TEST(UploadTagPath, MissingIdFails) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  const std::string missing = random_missing_uuid(*env.sql);

  const auto result = resolve(*env.repository, {id_tag(missing)});
  ASSERT_TRUE(expect_invalid(result));
  EXPECT_NE(result.error->message.find(missing), std::string::npos);
}

TEST(UploadTagPath, InvalidPathsFailBeforeLookup) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  soci::session &sql = *env.sql;

  const std::string too_long_segment(256, 'a');
  const std::string control_segment = std::string("bad") + '\x01' + "name";

  struct Case {
    std::string path;
    bool allow_create;
  };
  const std::vector<Case> cases = {
      {"", true},
      {"   ", true},
      {"aaa::::bbb", true},
      {"::aaa", true},
      {too_long_segment, false},
      {control_segment, true},
      {make_segments(65), true},
  };

  for (const Case &item : cases) {
    const auto result =
        resolve(*env.repository, {path_tag(item.path, item.allow_create)});
    ASSERT_TRUE(expect_invalid(result))
        << "path should be rejected: " << item.path;
  }

  EXPECT_EQ(count_standard_name(sql, too_long_segment), 0);
}

TEST(UploadTagPath, AmbiguousPathFails) {
  TAGIMG_SKIP_IF_NO_DB();
  auto &env = tagimg::test::db_env();
  soci::session &sql = *env.sql;
  SubtreeGuard guard{sql, kRootAmbiguous};
  remove_subtree(sql, kRootAmbiguous);

  for (int index = 0; index < 2; ++index) {
    std::string tag_id;
    sql << "INSERT INTO tags (parent_id) VALUES (NULL) RETURNING id::text",
        soci::into(tag_id);
    sql << "INSERT INTO tag_name (tag_id, type, name) "
           "VALUES (CAST(:id AS uuid), 'standard'::tag_name_type, :name)",
        soci::use(tag_id), soci::use(kRootAmbiguous);
  }

  const auto result =
      resolve(*env.repository, {path_tag(kRootAmbiguous, true)});
  ASSERT_TRUE(expect_invalid(result));
  EXPECT_NE(result.error->message.find("ambiguous"), std::string::npos);
}