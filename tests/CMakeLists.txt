include(GoogleTest)

# 让测试源文件以 "support/xxx.hpp" 的形式引用共享 fixture。
include_directories(${CMAKE_CURRENT_SOURCE_DIR})

# 测试代码统一使用 gmock（`MOCK_METHOD` 需要 gmock 头），
# 入口用 GTest::gtest_main；需要 libvips 初始化的套件改用 GTest::gtest
# 加 support/main_vips.cpp。

add_executable(tagimg_cache_test
    cache_store_test.cpp
)
target_link_libraries(tagimg_cache_test PRIVATE
    tagimg_cache
    tagimg_config
    GTest::gtest_main
)
gtest_discover_tests(tagimg_cache_test)

add_executable(tagimg_config_test
    common/config_test.cpp
)
target_link_libraries(tagimg_config_test PRIVATE
    tagimg_config
    GTest::gtest_main
)
gtest_discover_tests(tagimg_config_test)

add_executable(tagimg_drogon_io_test
    drogon_io_test.cpp
)
target_link_libraries(tagimg_drogon_io_test PRIVATE
    tagimg_drogon_io
    GTest::gtest_main
)
gtest_discover_tests(tagimg_drogon_io_test)

add_executable(tagimg_http_test
    http/upload_service_test.cpp
)
target_link_libraries(tagimg_http_test PRIVATE
    tagimg_http
    GTest::gmock
    GTest::gtest_main
)
gtest_discover_tests(tagimg_http_test)

add_executable(tagimg_io_test
    io/http_upload_test.cpp
    io/download_reader_test.cpp
)
target_link_libraries(tagimg_io_test PRIVATE
    tagimg_io
    GTest::gmock
    GTest::gtest_main
)
gtest_discover_tests(tagimg_io_test)

add_executable(tagimg_image_test
    image/image_processor_test.cpp
    support/main_vips.cpp
)
target_link_libraries(tagimg_image_test PRIVATE
    tagimg_image
    GTest::gmock
    GTest::gtest
)
gtest_discover_tests(tagimg_image_test)

add_executable(tagimg_ai_test
    ai/tagger_test.cpp
    ai/embedder_test.cpp
    ai/health_test.cpp
)
target_link_libraries(tagimg_ai_test PRIVATE
    tagimg_ai
    GTest::gmock
    GTest::gtest_main
)
gtest_discover_tests(tagimg_ai_test)

add_executable(tagimg_storage_test
    storage/storage_writer_test.cpp
)
target_link_libraries(tagimg_storage_test PRIVATE
    tagimg_storage
    GTest::gmock
    GTest::gtest_main
)
gtest_discover_tests(tagimg_storage_test)

add_executable(tagimg_db_test
    db/embeddings_test.cpp
    db/rescan_test.cpp
    db/delete_artworks_test.cpp
    db/delete_images_test.cpp
    db/uploaded_artwork_writer_test.cpp
    db/tag_exists_test.cpp
)
target_link_libraries(tagimg_db_test PRIVATE
    tagimg_config
    tagimg_db
    GTest::gmock
    GTest::gtest_main
)
# DB 测试要读仓库根目录的 config.json（或 TAGIMG_TEST_CONFIG）。
# 不要把 WORKING_DIRECTORY 指向源码根目录：gtest_discover_tests 会把
# cmake_test_discovery_*.json 写到工作目录，污染源码树。这里保持默认的
# 构建目录，只把配置路径注入测试环境。
if(DEFINED ENV{TAGIMG_TEST_CONFIG} AND
   NOT "$ENV{TAGIMG_TEST_CONFIG}" STREQUAL "")
    get_filename_component(TAGIMG_DB_TEST_CONFIG
        "$ENV{TAGIMG_TEST_CONFIG}" ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")
else()
    set(TAGIMG_DB_TEST_CONFIG "${CMAKE_SOURCE_DIR}/config.json")
endif()

gtest_discover_tests(tagimg_db_test
    PROPERTIES
        ENVIRONMENT "TAGIMG_TEST_CONFIG=${TAGIMG_DB_TEST_CONFIG}"
)

add_executable(tagimg_graphql_test
    graphql/upload_tag_path_test.cpp
    graphql/schema_upload_tag_input_test.cpp
)
target_link_libraries(tagimg_graphql_test PRIVATE
    tagimg_config
    tagimg_db
    tagimg_graphql
    GTest::gmock
    GTest::gtest_main
)
gtest_discover_tests(tagimg_graphql_test
    PROPERTIES
        ENVIRONMENT "TAGIMG_TEST_CONFIG=${TAGIMG_DB_TEST_CONFIG}"
)

add_executable(tagimg_job_test
    job/scan_job_test.cpp
    job/add_job_test.cpp
    job/rescan_artwork_job_test.cpp
    support/main_vips.cpp
)
target_link_libraries(tagimg_job_test PRIVATE
    tagimg_config
    tagimg_job
    GTest::gmock
    GTest::gtest
)
gtest_discover_tests(tagimg_job_test)

add_executable(tagimg_upload_test
    upload/upload_task_test.cpp
    support/main_vips.cpp
)
target_link_libraries(tagimg_upload_test PRIVATE
    tagimg_upload
    GTest::gmock
    GTest::gtest
)
gtest_discover_tests(tagimg_upload_test)
