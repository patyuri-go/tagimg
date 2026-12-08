#pragma once

#include "io/download_reader.hpp"

namespace tagimg::io {

// 创建基于 libcurl 的下载器工厂；具体实现完全隐藏在 .cpp 中。
[[nodiscard]] std::unique_ptr<IDownloadReaderFactory>
make_http_download_reader_factory();

} // namespace tagimg::io
