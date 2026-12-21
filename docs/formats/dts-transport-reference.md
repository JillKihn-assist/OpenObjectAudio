# DTS Type IV 软件接收时钟

[离线测试](../../tools/dts_transport/receiver_clock.py)分别核对载波和压缩节目两条时间线。载波时间包含中途停送的间隔，节目时间从零开始按 AU 时长连续累加。两者均以样本计数换算为有理数秒。

## 载波时钟

[Rust 适配器](../../tools/dts_transport/receiver_clock.rs)只把载波通道数、采样率和实际字节交给 [bitstream-decoders 0.2.2](https://github.com/allolive/bitstream-decoders/blob/3c562ba23def223131a43e10cbcb7c4a4f504b22/src/iec.rs#L227-L345)。首读两个字节，后续每次至多 509 个 16 位字。接收器自行寻找 Pa、识别 DTS、按 Pd 提取负载，并用相邻 Pa 的最短距离估算突发周期。

每种配置先连续接收一次，再从同一载波中模拟两次停送。第二个 AU 后插入一个全零载波帧，第四个 AU 后插入两个完整突发周期再加一帧。测试按实际消耗的载波帧数记录接收器的三个事件。

| 事件 | 发生位置 |
| --- | --- |
| `Late` | 预期下一个 Pa 到达时，读完首个全零载波帧 |
| `Overdue` | 超过预期时间一个突发周期后，再读完一个全零载波帧 |
| `Data` | 恢复后读完包含 Pd 的载波帧。双通道需要两帧，八通道需要一帧 |

40 种配置共 80 轮。连续接收时全部保持原时钟。停送时报告 80 次 `Late`、40 次 `Overdue` 和 80 次 `Data`，事件位置与 `take_pause_frames()` 累计的停送帧数均吻合。测试按实测停送帧数校正每个 Pa 的时间，以 FFprobe 9.1 读取的 MP4 包长划分压缩字节，逐包核对起止时间和 SHA-256。

| 输入 | 配置 | 两轮突发合计 | 两轮按 MP4 核对的 AU | 独立裸流分帧与时钟吻合的 AU |
| --- | ---: | ---: | ---: | ---: |
| Profile 2 完整声道混音 | 8 | 16,896 | 3,072 | 1,536 |
| Profile 3 通用混合，常规 XLL | 14 | 960 | 224 | 112 |
| Profile 3 通用混合，预取 XLL | 8 | 576 | 128 | 0 |
| 独立 ExSS LBR，含 6,144 样本帧 | 10 | 120 | 120 | 另见 [LBR 接收测试](../TRANSPORT_API.md#独立-exss-软件接收) |

## 节目时钟

对 DTS-UHD 停送恢复轮次，测试从接收器交付的每段载荷中跳过 `raw` 的 1 字节或 `fefe` 的 12 字节。另一个 FFprobe 进程仅接收连续压缩字节，使用 [DTS-UHD 裸流解析器](https://github.com/wingedonezero/FFmpeg/blob/2e8002aedeaea6de83487deecce2a689a8291654/libavcodec/dtsuhd_parser.c#L127-L170)独立划分 AU 并生成时间戳。

常规流共 1,648 个 AU，其中 808 个预测帧。采样率、同步标志、包长、摘要、PTS 和时长均与 MP4 一致。Profile 2 每组覆盖 192 个交替的同步帧和预测帧，持续 4.096 秒。Profile 3 覆盖 44.1、48、88.2、176.4 和 192 kHz。内容 Profile 取自 MP4 样本条目。

**预取帧的边界仍有差异。** [合成输入](../../tests/fixtures/dts_uhd_pbr.hpp)在首个 AU 即将丢弃的 XLL 尾部放入两种 FTOC 同步字。八组共 64 个物理 AU，裸流解析器只报告 24 个块。该版本[累加逻辑块长度并跳过 PBR 字段](https://github.com/wingedonezero/FFmpeg/blob/2e8002aedeaea6de83487deecce2a689a8291654/libavcodec/dtsuhd_common.c#L961-L975)。例如 192 kHz 首块长 6,670 字节，物理 AU 只有 56 字节。测试在 `unmatched_pbr_runs` 单列这些结果，独立分帧计数仅包含全流匹配的配置。[按预取字段还原物理 AU](../TRANSPORT_API.md#预取流连续分帧与冷启动)另有项目自写的对照程序。

这些结果覆盖软件接收器的突发间隔、停送恢复和常规裸流时间戳。原生多突发封装、接收端解析 MBControl 后的名义延迟、设备锁定和实际播放时延仍需独立验证。

## 复现

准备 `ooa_streams`、`ooa_dts_host_fixture`、Rust 1.89 或更新版本、C 编译器和读取 MP4 的 FFprobe 9.1。以下命令从仓库根目录执行。Rust 模块采用 LGPL-3.0-or-later，脚本在编译前核对 SHA-256。裸流 FFprobe 使用 FFmpeg 9.1 与[固定提交](https://github.com/wingedonezero/FFmpeg/commit/2e8002aedeaea6de83487deecce2a689a8291654)中的解析器和解复用器，均采用 LGPL-2.1-or-later。补丁只取裸流相关文件，保留原版 MOV 实现。参考程序在临时目录独立运行。

```sh
rx=$(mktemp -d)
(
  set -e
  cd "$rx"
  rev=3c562ba23def223131a43e10cbcb7c4a4f504b22
  curl -fsSL "https://raw.githubusercontent.com/allolive/bitstream-decoders/$rev/src/iec.rs" -o iec.rs
  curl -fsSL https://ffmpeg.org/releases/ffmpeg-9.1.tar.xz -o ffmpeg-9.1.tar.xz
  echo '1a4d394ae63d190a526cd052eb4415c156b5c5e2df37efab41a7de0b8fde2433  ffmpeg-9.1.tar.xz' | shasum -a 256 -c -
  rev=2e8002aedeaea6de83487deecce2a689a8291654
  curl -fsSL "https://github.com/wingedonezero/FFmpeg/commit/$rev.patch" -o probe.patch
  awk '/^diff --git a\/configure / {keep=1} /^diff --git a\/libavformat\/isom_tags.c / {exit} keep' probe.patch > demux.patch
  echo '1c05ca80499c7bf6557355e6e2bdd981b931c57511a9600f28fa0d9f560bd507  demux.patch' | shasum -a 256 -c -
  tar -xf ffmpeg-9.1.tar.xz
  cd ffmpeg-9.1
  patch -p1 < ../demux.patch
  ./configure --disable-everything --disable-autodetect --disable-doc --disable-debug \
    --disable-ffmpeg --disable-ffplay --disable-network --disable-avdevice --disable-avfilter \
    --disable-swscale --disable-swresample --enable-protocol=file --enable-demuxer=dtsuhd \
    --extra-version=raw-2e8002ae
  make -j2 ffprobe
)
python3 -B tools/dts_transport/receiver_clock.py build/ooa_streams build/ooa_dts_host_fixture \
  --iec "$rx/iec.rs" --raw-probe "$rx/ffmpeg-9.1/ffprobe" --ffprobe ffprobe
```
