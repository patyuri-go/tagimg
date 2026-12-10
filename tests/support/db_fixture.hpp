#pragma once

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>

#include <gtest/gtest.h>
#include <soci/postgresql/soci-postgresql.h>
#include <soci/soci.h>

#include "common/config.hpp"
#include "db/postgres_util.hpp"
#include "db/tagimg_repository.hpp"

namespace tagimg::test {

// 数据库集成测试的共享环境。
//
// 只连接一次；连不上（配置缺失 / 服务不可用）时 available=false，
// 用例通过 TAGIMG_SKIP_IF_NO_DB() 跳过，ctest 仍然全绿。
struct DbEnv {
  bool available = false;
  std::string reason;
  tagimg::TagimgDbConfig db;
  std::unique_ptr<tagimg::TagimgRepository> repository;
  std::unique_ptr<soci::session> sql;
};

inline DbEnv &db_env() {
  static DbEnv env = [] {
    DbEnv result;
    const char *configured = std::getenv("TAGIMG_TEST_CONFIG");
    const std::filesystem::path config_path =
        configured == nullptr || *configured == '\0' ? "config.json"
                                                     : configured;
    const auto config = tagimg::load_config(config_path);
    if (!config) {
      result.reason = "config not available: " + config_path.string();
      return result;
    }

    result.db.host = config->database.host;
    result.db.port = config->database.port;
    result.db.user = config->database.user;
    result.db.password = config->database.password;
    result.db.dbname = config->database.image_dbname;

    auto repository = tagimg::TagimgRepository::connect(result.db);
    if (!repository) {
      result.reason = "database not available: " +
                      std::string(tagimg::to_string(repository.error()));
      return result;
    }
    result.repository = std::move(*repository);

    try {
      result.sql = std::make_unique<soci::session>(
          soci::postgresql,
          tagimg::db_detail::make_conninfo(result.db.host, result.db.port,
                                           result.db.dbname, result.db.user,
                                           result.db.password));
    } catch (const std::exception &error) {
      result.reason = std::string("database not available: ") + error.what();
      result.repository.reset();
      return result;
    }

    result.available = true;
    return result;
  }();
  return env;
}

} // namespace tagimg::test

// 数据库不可用时跳过当前用例。
#define TAGIMG_SKIP_IF_NO_DB()                                                 \
  do {                                                                         \
    if (!tagimg::test::db_env().available) {                                   \
      GTEST_SKIP() << tagimg::test::db_env().reason;                           \
    }                                                                          \
  } while (false)
