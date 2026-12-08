// 验证 libvips 的 AVIF 编解码链路：生成一张 PNG，按各预设缩放并写 AVIF，
// 再把结果读回来检查尺寸。不依赖数据库和 AI sidecar。
#include <cstddef>
#include <cstring>
#include <vector>

#include <gtest/gtest.h>
#include <vips/vips.h>

#include "image/image_processor.hpp"
#include "support/test_image.hpp"

namespace {

bool is_avif(const std::vector<std::byte> &bytes) {
  if (bytes.size() < 12) {
    return false;
  }
  const auto *raw = reinterpret_cast<const char *>(bytes.data());
  if (std::memcmp(raw + 4, "ftyp", 4) != 0) {
    return false;
  }
  return std::memcmp(raw + 8, "avif", 4) == 0 ||
         std::memcmp(raw + 8, "avis", 4) == 0;
}

struct PresetCase {
  tagimg::ImageSizePreset preset;
  int max_dimension;
};

} // namespace

TEST(ImageProcessor, EncodesEachPresetAndKeepsAspect) {
  const auto source = tagimg::test::make_png(640, 480);
  ASSERT_FALSE(source.empty());

  const tagimg::ImageProcessingConfig config;
  const PresetCase cases[] = {
      {tagimg::ImageSizePreset::Mini, 48},
      {tagimg::ImageSizePreset::Thumb, 250},
      {tagimg::ImageSizePreset::Small, 540},
      {tagimg::ImageSizePreset::Regular, 1200},
  };

  for (const PresetCase &item : cases) {
    SCOPED_TRACE(tagimg::to_string(item.preset));
    const auto encoded = tagimg::encode_avif(source, item.preset, config);
    ASSERT_TRUE(encoded.has_value()) << tagimg::to_string(encoded.error());
    EXPECT_TRUE(is_avif(encoded->bytes));

    VipsImage *decoded = vips_image_new_from_buffer(
        encoded->bytes.data(), encoded->bytes.size(), "", nullptr);
    ASSERT_NE(decoded, nullptr) << vips_error_buffer();
    const int width = vips_image_get_width(decoded);
    const int height = vips_image_get_height(decoded);
    g_object_unref(decoded);

    EXPECT_GT(width, 0);
    EXPECT_GT(height, 0);
    EXPECT_LE(width, item.max_dimension);
    EXPECT_LE(height, item.max_dimension);
    // 源图只有 640x480，regular 不应放大。
    if (item.preset == tagimg::ImageSizePreset::Regular) {
      EXPECT_EQ(width, 640);
      EXPECT_EQ(height, 480);
    }
  }
}

TEST(ImageProcessor, RejectsOriginalPreset) {
  const auto source = tagimg::test::make_png();
  const auto encoded =
      tagimg::encode_avif(source, tagimg::ImageSizePreset::Original, {});
  ASSERT_FALSE(encoded.has_value());
  EXPECT_EQ(encoded.error(), tagimg::ImageProcessingError::InvalidPreset);
}

TEST(ImageProcessor, RejectsEmptySource) {
  const std::vector<std::byte> empty;
  const auto encoded =
      tagimg::encode_avif(empty, tagimg::ImageSizePreset::Thumb, {});
  ASSERT_FALSE(encoded.has_value());
  EXPECT_EQ(encoded.error(), tagimg::ImageProcessingError::DecodeFailed);
}