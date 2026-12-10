// 手工同步的 TagimgSchema 与 GraphQL 输入定义一致性检查。
//
// 这里不连数据库，只构建 schema 并读取 UploadTagInput 的字段，防止
// schema.graphql 与 TagimgSchema.cpp 的注册代码再次漂移。
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "graphql/TagimgSchema.h"
#include "graphqlservice/internal/Schema.h"

TEST(UploadTagInputSchema, FieldsMatchDecisions) {
  const auto schema = graphql::tagimg::GetSchema();
  ASSERT_TRUE(schema);

  const auto type =
      std::dynamic_pointer_cast<const graphql::schema::InputObjectType>(
          schema->LookupType("UploadTagInput"));
  ASSERT_TRUE(type);

  std::vector<std::string> names;
  const graphql::schema::InputValue *allow_create = nullptr;
  for (const auto &field : type->inputFields()) {
    ASSERT_TRUE(field);
    names.push_back(std::string(field->name()));
    if (field->name() == "allowCreate") {
      allow_create = field.get();
    }
  }

  ASSERT_EQ(names.size(), 3U);
  EXPECT_EQ(names[0], "id");
  EXPECT_EQ(names[1], "path");
  EXPECT_EQ(names[2], "allowCreate");
  ASSERT_NE(allow_create, nullptr);
  EXPECT_EQ(allow_create->defaultValue(), "false");
}