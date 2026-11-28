# 固定 FFmpeg 后端

后端基于 [FFmpeg 9.0.2 官方源码包](https://ffmpeg.org/releases/ffmpeg-9.0.2.tar.xz)，SHA-256 为 `8c3850283eb25fa026482078a04051e0be17347b09ef81a0849bec15a96e002e`。本目录保存对该版本的补丁和私有 C 接口；完整源码由构建入口从调用方提供的本地归档解包。

`eac3-observer.patch` 复用 AC-3/E-AC-3 已有语法解析，在 skip/aux 边界交付精确位范围。`ooa_eac3.h` 定义同步借用的回调、packet 坐标与错误处理。调用方在整个解码事务成功后提交数据，并在失败时丢弃候选。

## 构建

需要 Python 3.12+、C 编译器、make 和 patch。构建入口校验归档，使用独立输出目录，保存补丁、原始来源、完整配置和实际许可证信息。

```sh
python3 tools/build_ffmpeg_backend.py \
  --archive /path/to/ffmpeg-9.0.2.tar.xz \
  --output /tmp/ooa-ffmpeg --jobs 8
cmake -S . -B /tmp/ooa-with-ffmpeg \
  -DCMAKE_BUILD_TYPE=Release -DOOA_FFMPEG_PREFIX=/tmp/ooa-ffmpeg
cmake --build /tmp/ooa-with-ffmpeg --parallel
ctest --test-dir /tmp/ooa-with-ffmpeg --output-on-failure
```

构建入口只启用所需 codec/parser，当前采用 scalar 配置用于数值验证。可通过 `CFLAGS`、`LDFLAGS` 启用 sanitizer；主库和测试需使用相应构建配置。CMake 核对构建记录中的补丁与私有头版本。

## 许可与来源

FFmpeg 保留原项目身份与版权。本目录的 FFmpeg 修改和私有后端头按 LGPL-2.1-or-later 提供；OOA 的 Apache-2.0 许可用于其原创核心和适配代码。当前最小构建报告为 LGPL-2.1-or-later。实际组合以构建记录及依赖闭包为准。[FFmpeg 许可说明](https://ffmpeg.org/legal.html)

每个输出目录保留对应的 FFmpeg 源码、补丁、`COPYING.LGPLv2.1`、configure 命令和 `ooa-backend.json`。正式二进制分发另行完成对应源码、许可和链接方式的发布验收。
