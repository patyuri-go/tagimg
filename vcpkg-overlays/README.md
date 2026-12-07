# vcpkg overlay ports

这里存放为本项目打的本地依赖补丁，不改动 vcpkg 安装目录。当前包含三个 port：

- `libvips`：本项目需要的 vips 构建选项（见 portfile）。
- `trantor` 1.5.29#1：给 `TcpConnection` 增加 `pauseReading()` / `resumeReading()`，只停止该连接的 socket 读取，不阻塞 IO 线程。
- `drogon` 1.9.14#1：给 `RequestStream` 增加 `pause()` / `resume()`，暂停时保留已读数据、停读连接，恢复后继续解析；body 完成时自动恢复连接。

## 默认行为

补丁不改变现有路由行为。只有业务代码显式调用 `RequestStream::pause()/resume()` 时才会生效。项目侧的拉取适配器在 `src/drogon-patch/`，不在本目录。

## 相关文件

- `vcpkg-configuration.json`（仓库根）：把 `./vcpkg-overlays` 注册为 overlay ports。
- `drogon/patches/0006-request-stream-pause.patch`
- `trantor/patches/0001-tcp-pause-reading.patch`

上游跟踪：drogon issue #2148 "Request streams can't be interrupted"。

## 升级 baseline 时

`vcpkg.json` 的 `builtin-baseline` 升级后，本目录两个 port 的 `portfile.cmake` /
`vcpkg.json` / 既有 patch 需要重新从新版 vcpkg 同步，再叠加 `patches/` 里的补丁；
否则 overlay 会用旧源码构建。同步后记得把 `port-version` 加一，强制 vcpkg 重编。

## 移除方法

删除仓库根的 `vcpkg-configuration.json`（或其中的 `overlay-ports` 条目）并重新 configure 即可回到上游依赖；确认业务代码不再调用新 API 后，可连同本目录一起删除。
