# MP4 与分片 MP4 中的 MPEG-H 单流检查

```sh
ooa_streams inspect mhas movie.mp4 --coded-stream 1
ooa_streams inspect mpegh movie.mp4 --coded-stream 1
```

两条命令都按 `moov` 中所有轨道的顺序从 0 编号。示例读取第二轨，按编码顺序为每个 MHAS 包输出一行 JSONL。`mhas` 显示包头和容器位置，`mpegh` 另列[配置、场景和裁剪信息](mpegh.md)。在 MP4 输入下两者均先检查整个样本及其帧内配置，完整样本通过后才输出各包。

## 样本与时钟

| 字段 | 语义 |
| --- | --- |
| `mp4_offset`、`mp4_bytes` | 原文件中所属样本的起点与总字节数 |
| `packet_file_offset` | 当前包头在原文件中的绝对字节位置 |
| `offset`、`bytes` | 串联所选轨全部样本后，当前包头的字节位置及含包头的包长。`config_offset`、`scene_offset` 与 `offset` 共用原点 |
| `preroll` | [配置和前置访问单元](mpegh.md#预卷索引)在文件内的起始位为 `8 × (packet_file_offset + header_bytes)` 加各自的位偏移 |
| `mp4_sync` | 容器通过 `stss` 或分片样本标志声明的同步状态，作用于整个样本 |
| `decode_time`、`duration`、`timescale` | 所属样本的媒体解码起点、时长和每秒刻度数，同一样本中所有包共享这组值 |
| `mhac_profile_level`、`mhac_reference_layout` | 可选 `mhaC` 盒声明的级别与参考布局编号，帧内配置另见 `config` |

媒体时钟取自容器，保留 `tfdt` 的起点和样本表给出的时长。检查器逐包报告裁剪指令，保留编辑列表可能裁掉的编码样本。计算片段时长时，每个样本的 `duration` 只计一次。输出范围止于元数据，PCM 解码、裁剪后的样本数与空间渲染另行验证。

## 支持范围

- 支持以 `ftyp` 开始、带 `moov` 的文件，分片需与初始化信息位于同一文件。所选音轨含单个 `mhm1` 样本项，媒体数据来自本地 `mdat`。每个样本最多 64 MiB 和 4,096 个包。独立媒体分片、外部数据引用、加密项、非零合成时间偏移及多样本项超出范围。
- [ISO/IEC 23008-3:2015/Amd.2:2016 §§20.4、20.6](https://standards.iteh.ai/catalog/standards/iso/60c796b0-6954-44cb-9faa-57a477614463/iso-iec-23008-3-2015-amd-2-2016) 定义 `mhm1` 的带内配置和可选 `mhaC`。检查器接受版本 1 的配置记录，核对声明长度，跳过盒内的配置体，以带内配置包建立关联。原始音频帧项 `mha1`、`mha2` 和多流项 `mhm2` 另需对应的封装路径。
- 每个样本包含完整 MHAS 包和恰好一个音频帧包。帧前可携带裁剪指令。读取器拒绝局部 CRC16/CRC32 包。支持主流标签 1–16 和使用标签 0 的控制包。新配置重置当前流的场景关联。
- 当前范围要求文件和各分片的首样本为同步样本。每个同步样本的帧前均需带内配置包，独立的场景包需紧随配置包。非同步样本沿用已有配置。`independent` 表示音频帧的首位，允许独立帧出现在非同步样本中。同步样本要求该位为 1。

[ATSC A/342-3 §5.2.2](https://www.atsc.org/wp-content/uploads/2026/04/A342-3-2026-04-MPEG-H-System.pdf#page=13) 还规定广播随机访问点的缓冲信息和配置切换等条件。检查器保留容器的同步声明，未验证完整 AudioPreRoll、即时播放能力或广播配置合规性。

`tests/mpegh_mp4.py` 使用自写配置、场景和帧头，逐包对照裸流目录。测试覆盖跨分片切换、媒体时间与文件位置、样本边界、同步声明、配置盒长度及多流拒绝。

另用 FFprobe 9.1 的 `-ignore_editlist 1 -show_packets -show_data_hash sha256` 核对了 4 份带或省略 `mhaC` 的普通和分片文件，共 8 个样本。容器时基、解码点、时长、偏移、长度和同步标志一致，按文件位置截取的样本摘要也逐项一致。该对照的单位是 MP4 样本，一个样本可含多个 MHAS 包。
