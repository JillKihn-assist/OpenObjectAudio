# 固定 FFmpeg 后端

后端基于 [FFmpeg 9.0.2 官方源码包](https://ffmpeg.org/releases/ffmpeg-9.0.2.tar.xz)，SHA-256 为 `8c3850283eb25fa026482078a04051e0be17347b09ef81a0849bec15a96e002e`。本目录保存对该版本的补丁和私有 C 接口；完整源码由构建入口从调用方提供的本地归档解包。

`eac3-observer.patch` 复用 AC-3/E-AC-3 已有语法解析，在 skip/aux 边界交付精确位范围。`ooa_eac3.h` 定义同步借用的回调、packet 坐标与错误处理。调用方在整个解码事务成功后提交数据，并在失败时丢弃候选。

OOA 适配器从完整访问单元选定一个 independent 节目。每个观察器解码上下文只接收该节目的原始同步帧。私有 BSI 接口和观察器解码接受 independent ID 0…7；每组可带一个 ID 为 0 的 dependent，归属由它紧随的 independent 确定。观察事件保留原始子流 ID。普通 FFmpeg 解码入口沿用上游的 ID 0 规则。启用 `cons_noisegen` 时，FFmpeg 使用原始同步帧字节生成噪声种子，子流 ID 与 CRC 也参与计算。

补丁在同一音频组的各个已解码同步帧中读取 FFmpeg 解析出的 `eac3_extension_type_a`。任一 E-AC-3 子流置位时，组输出的 codec profile 为 `AV_PROFILE_EAC3_DDP_ATMOS`。每组独立计算，AC-3 核心帧自身贡献零。此标记描述码流声明。JOC、OAMD 及场景重构由各自的处理结果报告。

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

默认配置启用 E-AC-3 decoder 和 AC-3 parser，采用 scalar 实现进行数值验证。可通过 `CFLAGS`、`LDFLAGS` 启用 sanitizer；主库和测试需使用相应构建配置。CMake 核对构建记录中的补丁与私有头版本。

## 本地文件配置

为新的输出目录指定 `--with-file-io`，即可在同一版本的 FFmpeg 中构建 libavformat。此配置启用 file 协议，AC-3、E-AC-3、MOV/MP4、Matroska 和 WAVE demuxer，以及 float32 little-endian PCM encoder 和 WAVE muxer。网络协议、avdevice 和 FFmpeg 命令行程序均关闭。WAVE demuxer 供测试复读导出结果。

`matroska-padding.patch` 属于本地文件配置。Matroska demuxer 的私有选项 `ooa_export_block_padding` 默认关闭。CLI 启用它后，非零的 Block `DiscardPadding` 以原始带符号纳秒值写入各 lace 的 packet 字典字段 `ooa_discard_padding_ns`。同一 Block 的各 lace 具有相同裁剪值。通用 demuxer 仍通过 `AV_PKT_DATA_SKIP_SAMPLES` 提供 CodecDelay。

`ooa-backend.json` 记录实际配置以及 `matroska-padding.patch`、`libavformat.a` 的 SHA-256。CMake 配置时核对两项散列。安装 CLI 时，`OpenObjectAudio/cli-licenses/ffmpeg.json` 记录其 FFmpeg 输入；核心库的依赖清单只记录实际链接的解码配置。

文件 CLI 使用 [Boost.Program_options](https://www.boost.org/library/1.92.0/program_options/) 解析参数，使用 [Boost.JSON](https://www.boost.org/library/1.92.0/json/) 写入逐行 JSON。两者复用 [libear 依赖记录](../libear/pinned.json) 中固定的 Boost 1.92.0 源码归档和 BSL-1.0 许可。Unix 构建入口调用该归档自带的 Boost.Build，保留实际静态库的哈希、构建参数和许可证。

```sh
python3 tools/build_ffmpeg_backend.py --with-file-io \
  --archive /path/to/ffmpeg-9.0.2.tar.xz --output /tmp/ooa-file-ffmpeg
python3 tools/build_cli_boost.py \
  --archive /path/to/boost-1.92.0-b2-nodocs.tar.xz --output /tmp/ooa-cli-boost
```

在主库构建参数中指定 `OOA_FFMPEG_PREFIX` 和 `OOA_CLI_BOOST_PREFIX` 指向上述目录，目标 `ooa_cli` 生成可执行文件 `ooa`。AddressSanitizer/UndefinedBehaviorSanitizer 使用独立前缀，FFmpeg 通过 `CFLAGS` 和 `LDFLAGS` 配置，Boost 通过 `--sanitizers` 配置。

## 许可与来源

FFmpeg 保留原项目身份与版权。本目录的 FFmpeg 修改和私有后端头按 LGPL-2.1-or-later 提供；OOA 的 Apache-2.0 许可用于其原创核心和适配代码。当前最小构建报告为 LGPL-2.1-or-later。实际组合以构建记录及依赖闭包为准。[FFmpeg 许可说明](https://ffmpeg.org/legal.html)

每个输出目录保留对应的 FFmpeg 源码、补丁、`COPYING.LGPLv2.1`、configure 命令和 `ooa-backend.json`。正式二进制分发另行完成对应源码、许可和链接方式的发布验收。
