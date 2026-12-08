#pragma once

#include <cstddef>
#include <cstring>
#include <vector>

#include <vips/vips.h>

namespace tagimg::test {

// 用 libvips 生成一张纯黑 PNG 的字节。
//
// 扫描流程会先用 probe_supported_image / read_image_metadata 解析真实
// 编码，因此 job 测试不能伪造文件头，必须提供可解码的图片。
[[nodiscard]] inline std::vector<std::byte> make_png(int width = 8,
                                                     int height = 8) {
  VipsImage *image = nullptr;
  if (vips_black(&image, width, height, nullptr) != 0) {
    return {};
  }
  void *buffer = nullptr;
  std::size_t size = 0;
  if (vips_image_write_to_buffer(image, ".png", &buffer, &size, nullptr) != 0) {
    g_object_unref(image);
    return {};
  }
  g_object_unref(image);

  std::vector<std::byte> bytes(size);
  std::memcpy(bytes.data(), buffer, size);
  g_free(buffer);
  return bytes;
}

} // namespace tagimg::test