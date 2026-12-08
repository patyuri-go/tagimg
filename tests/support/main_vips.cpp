#include <gtest/gtest.h>

#include "image/image_processor.hpp"

// 需要 libvips 的测试套件的入口。
//
// GTest::gtest_main 不带 vips 初始化，这里显式初始化再跑全部用例。
int main(int argc, char **argv) {
  ::testing::InitGoogleTest(&argc, argv);
  if (!tagimg::initialize_image_processing()) {
    return 1;
  }
  return RUN_ALL_TESTS();
}