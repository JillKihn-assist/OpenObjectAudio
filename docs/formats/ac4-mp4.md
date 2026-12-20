# MP4 与分片 MP4 中的 AC-4 检查

```sh
ooa_streams inspect ac4 movie.mp4 --coded-stream 1
ooa_streams inspect ac4-toc movie.mp4 --coded-stream 1
```

`--coded-stream` 按 `moov` 中所有 `trak` 的顺序从 0 编号，示例选择第二条轨。第一条命令检查各帧的 TOC 前缀，第二条还解析呈现、组和子流目录。两者都按编码顺序逐样本输出 JSONL，保留播放编辑列表可能裁掉的样本。以上两条命令用于元数据检查。[单声道与立体声 ASF 解码](ac4.md#单声道与立体声-asf-解码)另有命令，采用相同的轨道选择和样本边界。

## 样本位置与时间

每个 MP4 样本承载一个 `raw_ac4_frame`。[读取器](../../src/ac4/mp4.cpp)为它构造 [AC40 同步帧](ac4.md)，以便和裸流使用同一套检查。原始长度小于 65,535 字节时头长 4 字节，从 65,535 字节起使用 7 字节头。合成帧的 `crc` 为假。

| JSONL 字段 | 单位与起点 |
| --- | --- |
| `mp4_offset`、`mp4_bytes` | 原文件中样本首字节的绝对偏移和样本字节数 |
| `mp4_sync` | 容器标记的同步样本，与当前帧的 `b_iframe_global` 一致 |
| `offset`、`bytes` | 串联所选轨的 AC40 帧后的字节偏移和帧字节数，计入合成头 |
| `substreams[].byte_offset`、`audio_offset` | 相对当前 AC40 帧首字节的偏移。换算文件位置时，加上 `mp4_offset`，减去 `bytes - mp4_bytes` |
| `assembled[].fragments` | 每个 `frame_offset` 对应一个样本行的 `offset`。片段在文件中的起点是该行的 `mp4_offset + byte_offset − (bytes − mp4_bytes)`，长度为片段的 `byte_count` |
| `decode_time`、`duration` | 媒体时间轴上的解码起点和时长，以 `timescale` 个刻度为一秒。分片保留 `tfdt` 的起点 |
| `base_samples` | 基础采样率下按帧率与重采样相位计算的样本数，详见 [TS 103 190-2 §5.11](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=110) |
| `clock_delta_ticks` | 当前连续时间段内，容器累计时长减去按 `base_samples` 累计的时长，单位为媒体刻度。解码时间跳变时从新段起点重新累计 |

例如 29.97 fps、48 kHz 时，序号 0 到 4 共计 8,008 个采样点。若 48,000 刻度的样本表连续五次填写 1,601，最后一帧会报告 −3。按 240,000 刻度表示时，固定时长 8,008 与逐帧整数采样数有周期性偏差，五帧后回到零。检查器只报告差额，保留容器时间与原始序号。

媒体时间尺度和单帧时长采用 [ETSI TS 103 190-1 V1.4.1 表 E.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=304)。以 48 kHz、30000/1001 fps 为例，240,000 刻度时每帧 8,008 个刻度，48,000 刻度时每帧取 1,601 或 1,602。读取器核对每个样本的时长，保留容器给出的整数序列。索引 8 和 11 使用 240,000 刻度，44.1 kHz 只适用索引 13。

## 输入范围

- 文件从 `ftyp` 开始，含 `moov` 和同一文件内的媒体数据。分片文件包含初始化信息和相应的 `moof`、`mdat`。每个样本完整落在一个 `mdat` 负载内，大小范围为 1 至 16,777,215 字节，实际内容还须通过帧检查。
- 支持 `soun` 轨、单个 `ac-4` 样本项和一个 `dac4` 盒。基础采样率与呈现结构取自样本 TOC。读取器核对 DSI 与 TOC 的码流版本、基础采样率和帧率索引，并将 `stss` 或分片样本标志与 `b_iframe_global` 对照。每个分片的首样本必须为同步样本。
- [Part 1 附录 E](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=303) 的 DSI v0 按字段定位各呈现，并核对呈现数。[Part 2 V1.3.1 §E.6.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=226) 允许 DSI v1 与 TOC 的呈现数量和顺序有别。读取器在各自的 `pres_bytes` 范围内检查版本 0、1 呈现字段的长度，按声明长度跳过未知呈现版本。目录输出来自帧内 TOC。基于 DSI 的呈现选择、标签解析及完整一致性认证超出当前范围。
- 外部媒体引用、加密样本项、独立媒体分片和非零合成时间偏移超出此入口的支持范围。

`tests/ac4_mp4.py` 用自写样本表和分片构造文件，按帧对照同步流目录。另用 FFprobe 9.1 的 `-ignore_editlist 1 -show_packets -show_data_hash sha256` 核对了 8 份普通和分片文件的 24 个样本。两条路径报告的时基、解码点、时长、偏移、长度与同步标志一致。按检查器给出的文件位置截取样本，摘要与 FFprobe 逐项一致。
