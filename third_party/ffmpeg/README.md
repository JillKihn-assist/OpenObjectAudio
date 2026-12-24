# FFmpeg 离线测量与参考测试

[标准 SDK](../../docs/SDK_BUILD.md) 的库和 CLI 使用原生文件读取器和解码器，均无需链接 FFmpeg。构建时有两种独立的可选用途。

| 用途 | 输入 | 结果 |
| --- | --- | --- |
| [DTS VQ 测量](../../docs/SDK_BUILD.md#adpcm高频-vq-和-xll-低频参考) | 外部 `ffmpeg` 命令和自写信号 | 生成 `core-vq.bin`。已有固定摘要的测量表时可直接复用 |
| [IAMF 对照测试](../../docs/SDK_BUILD.md#可选的-iamf-对照测试) | 本地 FFmpeg 9.0.2 源码包 | 生成测试专用静态库。只有 Full 的 `--with-codec-reference` 配置需要这份源码 |

## 参考编解码器

[构建工具](../../tools/build_ffmpeg_backend.py)从[原版 FFmpeg 9.0.2](https://ffmpeg.org/releases/ffmpeg-9.0.2.tar.xz) 构建 Opus 解码器和 AAC 编解码器。归档的 SHA-256 为 `8c3850283eb25fa026482078a04051e0be17347b09ef81a0849bec15a96e002e`。此配方关闭 libavformat、命令行程序和汇编优化。Opus 的 SILK 输出经 libswresample 重采样。

使用 SDK 脚本时，在 `materials` 和 `build` 的 `--config full` 上启用 `--with-codec-reference`。直接配置 CMake 时，可单独构建测试前缀。

```sh
python3 -B tools/build_ffmpeg_backend.py --opus-reference \
    --archive /path/to/ffmpeg-9.0.2.tar.xz --output /tmp/ooa-opus-reference
```

在启用 [IAMF/OAR](../../docs/SDK_BUILD.md#iamf-与-oar) 和测试的构建中指定 `-DOOA_OPUS_REFERENCE_PREFIX=/tmp/ooa-opus-reference`。两个测试通过 IAMF C++ SDK 读取同一批压缩包。

- [`ooa.iamf_opus_reference`](../../tests/iamf_opus_reference_tests.cpp) 比较 FFmpeg 原生 Opus 和 libopus。测试按 IAMF OpusSpecific 请求两个平面，为 HYBRID 模式的两路 CELT 缓冲区提供存储。单声道包保持原样，逐帧核对两路 PCM 逐位相同后取一路比较。
- [`ooa.iamf_aac`](../../tests/iamf_aac_tests.cpp) 使用 FFmpeg 编码自写扫频信号，再逐平面比较 FFmpeg 与 OOA 原生 AAC-LC 的解码结果。验收范围见 [IAMF 编解码器](../../docs/formats/iamf-oar.md#aac)。

前缀保留上游源码、`COPYING.LGPLv2.1` 与 `ooa-backend.json`。收据记录来源、配置、许可和文件摘要。FFmpeg 保留上游版权及[许可声明](https://ffmpeg.org/legal.html)。OOA 的测试工具采用 Apache-2.0。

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
