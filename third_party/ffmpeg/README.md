# 固定 FFmpeg 后端

[构建工具](../../tools/build_ffmpeg_backend.py)使用原版 [FFmpeg 9.0.2](https://ffmpeg.org/releases/ffmpeg-9.0.2.tar.xz)。本地源码归档的 SHA-256 为 `8c3850283eb25fa026482078a04051e0be17347b09ef81a0849bec15a96e002e`。静态库、macOS 动态库与测试参考编解码器均使用上游源码及其导出列表。

[OOA 的 E-AC-3 适配器](../../src/backends/eac3_decoder.cpp)按节目选择同步帧，从原始帧读取子流身份、声道映射、增益及 [skip/aux 区域](../../src/backends/eac3_regions.cpp)。基础声道 PCM 有两个编译时选项，元数据定位、[JOC 重构与对象绑定](../../docs/formats/eac3-joc.md)由 OOA 处理。

| CMake 配置 | AC-3 / E-AC-3 基础声道 |
| --- | --- |
| 指定 `OOA_FFMPEG_PREFIX`，`OOA_EAC3_NATIVE=OFF` | 每个编码源使用独立的 libavcodec 解码上下文。非零独立 ID、依赖子流和需显式补入隐含字段的帧使用临时 packet。元数据和错误位置对应源帧。 |
| `OOA_EAC3_NATIVE=ON`，指定 `OOA_KISSFFT_PREFIX` | [原生解码器](../../src/backends/native_eac3.cpp)直接读取原始同步帧，使用 KISS FFT 合成。选中此路径后可以省略 FFmpeg，也可继续提供同一前缀供文件解封装、DCA 和 IAMF 的 AAC-LC 等功能使用。 |

两种路径在同一构建中择一。启用解码会话时，`share/OpenObjectAudio/licenses/manifest.json` 的 `EAC3` 字段记录 `ffmpeg` 或 `native`。原生路径的 AHT 矢量量化需要另行提供 `OOA_EAC3_AHT_TABLES_DIR`，表的[来源记录](../etsi/eac3-aht-pinned.json)和[提取工具](../../tools/extract_eac3_aht.py)独立于 FFmpeg。

## 构建

需要 Python 3.12+、C 编译器、sh 和 make。[Windows 构建](../../docs/SDK_BUILD.md#windows-完整配置)使用 MSVC、MSYS2 的 sh 和 make，以及移除静态库 COFF 调试记录的 LLVM `llvm-objcopy`。输出目录应为空或尚未创建。

```sh
python3 tools/build_ffmpeg_backend.py \
  --archive /path/to/ffmpeg-9.0.2.tar.xz \
  --output /tmp/ooa-ffmpeg --jobs 8
cmake -S . -B /tmp/ooa-with-ffmpeg \
  -DCMAKE_BUILD_TYPE=Release -DOOA_FFMPEG_PREFIX=/tmp/ooa-ffmpeg
cmake --build /tmp/ooa-with-ffmpeg --parallel
ctest --test-dir /tmp/ooa-with-ffmpeg --output-on-failure
```

默认启用 E-AC-3、AAC、DCA 解码器和 AC-3 解析器，采用标量实现。DCA 提供 DTS 基础声道，[OOA 高度解码器](../../src/dts/height.cpp)还原固定 7.1.4 呈现的四路附加信号。[libiamf 配方](../iamf/README.md)使用同一前缀中的 AAC 解码器处理 IAMF 的 AAC-LC 子流。

正式构建另从同一归档提取 [MPEG-H FD 所需的 AAC 表](MPEGH.md)，在 `share/ooa` 生成 `ooa_mpegh_aac.hpp` 和 `ooa-mpegh-aac.json`。这部分数据编入 MPEG-H 解码模块，替换 FFmpeg 动态库时保持不变。

`ooa-backend.json` 记录来源、配置、许可、`source_patches: []` 和各项 SHA-256。CMake 要求正式前缀来自固定的原版归档，核对链接文件、许可文本、生成头与表收据。使用旧版私有补丁的前缀或测试专用前缀时，需在新目录重建正式后端。

## 耦合 AC-3 测试素材

`tests/fixtures/ffmpeg/coupled_core.ac3` 含两个 384 字节的 48 kHz、96 kbit/s AC-3 同步帧。左、右声道分别为 557 Hz 和 733 Hz 的正弦波，LFE 输入为数字静音。该素材用于比较带声道耦合的 2.1 核心单独解码及其与 E-AC-3 dependent 组合时的 PCM。测试直接读取素材。以下命令可使用 FFmpeg 9.0.2（Homebrew 9.0.2_1，Apple clang 21.0.0）重建，SHA-256 为 `a64193dae3931255dcf9c246e55b1eee0c5179c6dc6e5ff919bcd5b42b930b14`。

```sh
ffmpeg -hide_banner -loglevel error -f lavfi \
  -i 'aevalsrc=0.2*sin(2*PI*557*t)|0.2*sin(2*PI*733*t)|0:sample_rate=48000:channel_layout=2.1' \
  -frames:a 2 -c:a ac3 -b:a 96k coupled_core.ac3
```

## 44.1 kHz 测试素材

`tests/fixtures/ffmpeg/room_44100.ec3` 使用新编码的 5.0 基础信号和 `tests/c_api_room.ec3` 的 JOC 与 OAMD 数据。采样率会影响听觉阈值和尾数位分配，仅改采样率标志会破坏原信号。基础帧由以下命令生成。

```sh
ffmpeg -v error -f lavfi \
  -i 'aevalsrc=0.125*sin(2*PI*440*t)|0.1*sin(2*PI*550*t)|0|0|0:s=44100:c=5.0(side)' \
  -frames:a 1 -c:a eac3 -b:a 128k -f eac3 room-base.ec3
```

取第一个 556 字节的同步帧，去掉末尾两字节 CRC2，补一个零字节，再附上原 48 kHz 素材最后 47 字节（344 位 auxdata 和 4 字节帧尾）。将 `frmsiz` 更新为 300 并重算 CRC2，得到 602 字节的测试帧。

## 本地文件配置

为新的输出目录指定 `--with-file-io`，即可在同一版本的 FFmpeg 中构建 libavformat。此选项只追加本地 `file` 协议与 AC-3、E-AC-3、MOV/MP4、Matroska、WAVE 解复用器。网络协议、avdevice 和 FFmpeg 命令行程序均关闭。

[TrueHD 解码](../../docs/formats/truehd.md)由 OOA 还原兼容呈现和第四呈现。[WAVE 写入器](../../src/cli/wave.cpp)直接把平面样本交织为小端 float32，按输出大小使用 RIFF 或 RF64。文件配方省去 FFmpeg 的 TrueHD 解码器、`pcm_f32le` 编码器和 WAVE 复用器。

[Matroska 时间处理](../../src/cli/matroska_timing.hpp)从同一输入读取轨道和 Block 的原始纳秒字段，按文件位置核对 FFmpeg 交付的各个 lace。轨道 `CodecDelay` 按所选节目的 PCM 时钟换算，`DiscardPadding` 按整个 Block 裁剪一次。

安装 CLI 时，`OpenObjectAudio/cli-licenses/ffmpeg.json` 记录其 FFmpeg 输入。使用静态后端的核心库在各库的散列中只列出 avcodec 与 avutil，文件组件另列 avformat。

文件 CLI 使用 [Boost.Program_options](https://www.boost.org/library/1.92.0/program_options/) 解析参数，使用 [Boost.JSON](https://www.boost.org/library/1.92.0/json/) 写入逐行 JSON。两者复用 [libear 依赖记录](../libear/pinned.json) 中固定的 Boost 1.92.0 源码归档和 BSL-1.0 许可。Unix 构建入口调用该归档自带的 Boost.Build，保留实际静态库的哈希、构建参数和许可证。

```sh
python3 tools/build_ffmpeg_backend.py --with-file-io \
  --archive /path/to/ffmpeg-9.0.2.tar.xz --output /tmp/ooa-file-ffmpeg
python3 tools/build_cli_boost.py \
  --archive /path/to/boost-1.92.0-b2-nodocs.tar.xz --output /tmp/ooa-cli-boost
```

在主库构建参数中指定 `OOA_FFMPEG_PREFIX` 和 `OOA_CLI_BOOST_PREFIX` 指向上述目录，同时提供 `OOA_KISSFFT_PREFIX` 并启用 `OOA_BUILD_JOC_SIGNAL`。目标 `ooa_cli` 生成可执行文件 `ooa`。完整 JOC 场景另需经校验的 [ETSI 表](../etsi/README.md)。AddressSanitizer/UndefinedBehaviorSanitizer 使用独立前缀，FFmpeg 通过 `CFLAGS` 和 `LDFLAGS` 配置，Boost 通过 `--sanitizers` 配置。

## macOS 动态链接

默认配方构建静态库。`--macos-shared` 适用于 macOS 解码后端，可与 `--with-file-io` 组合。以下示例使用本地归档构建动态库及对应源码包。用 `OOA_FFMPEG_PREFIX` 指向这个前缀，KISS FFT、ETSI 数据表和 CLI 依赖沿用 [SDK 构建配置](../../docs/SDK_BUILD.md)。同时构建 IAMF AAC-LC 时，将其 `FFMPEG_PREFIX` 指向同一前缀。

```sh
export MACOSX_DEPLOYMENT_TARGET=14.0
python3 tools/build_ffmpeg_backend.py --macos-shared --with-file-io \
    --archive "$archive" --output "$prefix"
python3 tools/package_ffmpeg_source.py --archive "$archive" --prefix "$prefix" \
    --output "$kit"
python3 -B tests/ffmpeg_source_kit.py --archive "$archive" --prefix "$prefix"
```

构建收据记录 `linkage`、各库的 ABI 安装名和构建脚本摘要。CMake 校验安装名与链接文件的摘要，以 `@rpath/libav*.N.dylib` 中的文件名安装运行库。libooa 通过 `@loader_path` 在同目录查找依赖。单独安装 `stream-tools` 或含 AAC 的 `OpenObjectAudioIamf` 组件时也会安装相应运行库。

[源码包](../../tools/package_ffmpeg_source.py)包含原始 FFmpeg 归档、构建脚本、表提取工具及其固定记录、许可证和构建收据。解包到空目录后按 `BUILD.txt` 重建。[重建测试](../../tests/ffmpeg_source_kit.py)核对两次打包结果、生成数据的完整性、重建使用的全部上游源文件、配置与 ABI 安装名。不同 SDK 或编译器生成的动态库字节可能不同。

安装启用 JOC 的 SDK 后，可用临时目录中的 C11 宿主验证迁移和换库。有文件 CLI 时同时渲染 5.1。安装了传输运行库时，另通过 `ooa streams decode mpegh-fd` 以 7.1.4 自写码流核对频域解码样本。测试从 dyld 读取实际加载路径，检查每个进程只使用一份本地后端。可选的 `--replacement` 指向修改后重建的 FFmpeg 前缀，要求 ABI 安装名保持一致且至少 avcodec 或 avutil 的内容有变化。

```sh
python3 -B tests/macos_shared_backend.py --sdk "$sdk"
python3 -B tests/macos_shared_backend.py --sdk "$sdk" --replacement "$rebuilt"
```

## 参考编解码器

`--opus-reference` 从同一 FFmpeg 9.0.2 官方源码包构建独立的测试前缀，启用 FFmpeg 原生 Opus 解码器及 AAC 编解码器，关闭 libavformat、程序和汇编优化。Opus 的 SILK 输出经 libswresample 重采样。

[Opus 对照测试](../../tests/iamf_opus_reference_tests.cpp)按 IAMF 的 OpusSpecific 输出声道数请求两个平面。FFmpeg 9.0.2 的 HYBRID 延迟处理会计算两路 CELT 缓冲区的偏移，此配置使两路均有有效存储。单声道包保持原样，测试逐帧核对两路 PCM 逐位相同后取一路与 libopus 对照。测试前缀在 `ooa-backend.json` 中标为 `opus_reference: true`。

主库构建时将 `OOA_OPUS_REFERENCE_PREFIX` 指向此目录，并设置支持相应编码的 `OOA_IAMF_PREFIX`。仅两项测试链接该参考前缀。`ooa.iamf_opus_reference` 对照 FFmpeg 原生解码器与 libiamf 内的 libopus 对同一批压缩包的解码结果。`ooa.iamf_aac` 用 FFmpeg 编码，再对照 FFmpeg 与 IAMF 读取器的解码结果。两项测试通过共享的 IAMF C++ SDK 调用读取器。

```sh
python3 tools/build_ffmpeg_backend.py --opus-reference --archive /path/to/ffmpeg-9.0.2.tar.xz --output /tmp/ooa-opus-reference
```

## 许可与来源

FFmpeg 及其 AAC 表保留原项目的署名和许可声明。当前配置的 FFmpeg 构建报告为 LGPL-2.1-or-later。OOA 的原创核心、适配代码和构建工具使用 Apache-2.0。

每个输出目录保留 `build/src` 上游源码、`COPYING.LGPLv2.1` 和 `ooa-backend.json`。二进制分发前，按实际链接方式、依赖组成和[上游说明](https://ffmpeg.org/legal.html)核对对应源码及许可材料。
