# TrueHD 裸流检查与对象音频接入

`ooa_truehd_probe` 读取连续 FBA 裸流，按访问单元（AU）检查同步、子流边界、校验字段和输出时钟。它能列出第四呈现中声明的每一列，并与独立 OAMD v0 载荷中的节目槽位逐项比较。工具随源码构建，依赖 OOA 核心与 C++20 标准库。C ABI、播放器和安装包的解码能力见[支持矩阵](../SUPPORT.md)。

## 使用

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target ooa_truehd_probe --config Release
build/ooa_truehd_probe input.thd
build/ooa_truehd_probe --units --require-dynamic input.thd
build/ooa_truehd_probe --oamd program.bin input.thd
```

输出为 JSON Lines，默认每个 major sync 一条记录。文件开头如有 16 字节 SMPTE 头，先输出原始十六进制，后续偏移从文件首字节计。成功读到文件尾时输出 `summary`，其中 `scope` 为 `headers`。结构或对照失败时报告首个出错 AU 的字节位置并返回 1，参数、文件访问或外部载荷错误返回 2。

| 选项 | 检查范围 |
| --- | --- |
| `--units` | 同时列出 minor sync。每条记录包含文件偏移、AU 字节数、FIFO 时间、输出起点、各子流去掉校验尾部的字节数，以及非填充扩展区的总字节数。 |
| `--require-fourth` | 每个 major sync 都须声明第四呈现。允许纯声道床。 |
| `--require-dynamic` | 每个 major sync 的第四呈现都须包含动态对象。缺第四呈现和缺动态对象分别报告。 |
| `--oamd program.bin` | 用 OOA 的 OAMD 解析器读取一份独立 v0 载荷（最多 1 MiB）。每个 major sync 逐列对照床实例与扬声器、ISF 格式与环内序号、动态对象序号。仅核对声明，外部载荷与音频的来源和时间关系需另验。 |

`presentation_masks` 按 2、6、8、16 声道呈现排列，位 0 代表子流 0，零代表缺席。`fourth_slots` 展开第四呈现的输出顺序。例如表 19 后的 14 路示例给出 `C LFE M1 M2 M3 M4 M5 M6 M7 U1 U2 U3 Obj1 Obj2`，其中动态对象只有两路。

[原生解析器](../../src/truehd_probe.cpp)以已知 AU 边界开始，按需接收字节，最多暂存一个 8190 字节 AU。首个 AU 须含 major sync，文件工具按 §5 检查后续间距。采样率在整条流内固定，44.1/48、88.2/96、176.4/192 kHz 每 AU 分别推进 40、80、160 个采样。`output_sample` 从首个重启头的 16 位时间开始累计，后续各子流重启时间按模 65536 验证。呈现配置仅在完整 AU 验证通过后更新。

覆盖范围包括 major sync CRC、目录校验半字节、重启同步字与 CRC、带保护的子流奇偶校验与 CRC、非填充 EXTRA_DATA 长度与奇偶校验。扩展区内容与压缩音频块仍按原始字节保留。`nominal_samples` 表示标称时间，流尾有效样本数需解码终止字段。内嵌 OAMD 提取、声道 PCM、对象信号与轨迹绑定、随机访问和渲染各自验收。

## 可重复验证

[增量测试](../../tests/truehd_stream_tests.cpp)覆盖任意字节拆分、截断、EOF 与重置。[文件测试](../../tests/truehd_probe.py)用整数多项式长除法生成带校验的自写头部，覆盖四种子流组合、纯床、动态对象、混合场景、三种 ISF、槽位冲突、配置切换与时钟回绕。合成向量中的音频块仅用于定界。

可选对照命令在临时目录生成多音信号，调用本机 `ffmpeg` 编码并用 `ffprobe` 读取包表。两者只用于测试。FFmpeg 9.1 在六档采样率下生成的九份立体声或 5.1 文件共 4,539 个 AU，逐包字节偏移、长度、起始采样和总标称时长一致。这组文件仅覆盖兼容呈现。

```sh
python3 -B tests/truehd_probe.py build/ooa_truehd_probe --ffmpeg
```

## 载体和呈现

[Dolby TrueHD 高层码流说明](https://developer.dolby.com/globalassets/technology/dolby-truehd/dolbytruehdhighlevelbitstreamdescription.pdf)（2018-02-07，§§2–5）定义 FBA 的访问单元（AU）、子流目录、呈现组合及输出顺序。[Dolby Atmos Renderer 指南](https://professional.dolby.com/siteassets/content-creation/dolby-atmos/dolby_atmos_renderer_guide.pdf#page=265)说明编码前的空间聚类。TrueHD 的无损范围是送入编码器的空间编码信号，制作工程中的对象可能已经合并。2、6、8 声道兼容呈现可单独播放，重构第四呈现后只消费该呈现的输出。

| 边界 | 识别与验证 |
| --- | --- |
| 裸流 | AU 长度为 12 位字数乘 2 字节。major sync 的 `format_sync` 位于 AU 偏移 4，FBA 为 `0xF8726FBA`，FBB 为另一种 MLP 语法。按 AU 边界、目录、校验和重启头确认同步。§5 的文件还允许开头有 16 字节 SMPTE 时间戳。 |
| Matroska | [`A_TRUEHD`](https://www.matroska.org/technical/codec_specs.html#a_truehd) 的每个 Matroska frame 对应一个 AU，初始化数据为空。分离 lacing 后恢复 frame 边界，保留 Block 时间与裁剪范围。 |
| ISO BMFF | [Dolby 封装说明 §§2.4–2.8](https://developer.dolby.com/globalassets/technology/dolby-truehd/dolby-truehd-mlp-bitstreams-within-the-iso-base-media-file-format.pdf#page=8)规定 `mlpa`、`dmlp`，每个 track sample 一个 AU。忽略入口中的固定声道数和样本位数，按 32 位整数解释采样率。以 major sync 验证 `stss` 候选与分片首样本。 |

FBA 的 `substream_info` 最高位标记 16 声道呈现存在，实际路数为 `16ch_channel_count + 1`。按 §§4.2、4.4 表 13–19，用 `extended_substream_info` 选择参与重构的子流，同时核对表 16 对较低呈现的约束。第四呈现可能只含扬声器信号。单独取第 4 条子流、识别 Atmos 标记或观察到 16 列缓冲都无法确定对象内容。

## 外部对照与候选后端

以下接口评估独立于原生检查器。首组对照使用 [truehdd 0.8.0，提交 e004cb7](https://github.com/truehdd/truehdd/tree/e004cb7965c6d8ac79a3a59484650f8f789291d9) 中的 [Rust 库 truehd 0.9.0](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/Cargo.toml#L1-L30)。[工作区锁文件](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/Cargo.lock#L596-L604)选用 [oamd 0.1.3](https://github.com/truehdd/oamd/blob/91cd1d47db430c189ac9fa8575147ca7a7ef5406/Cargo.toml)。两库均为 Apache-2.0，保留各自 LICENSE、[truehd NOTICE](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/NOTICE) 和 [oamd NOTICE](https://github.com/truehdd/oamd/blob/91cd1d47db430c189ac9fa8575147ca7a7ef5406/NOTICE)。作者将其定位为[研究实现](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/README.md#L4-L7)，[功能表](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/README.md#L71-L97)列出 DRC 只解析，seek、元数据插值及对象渲染由消费者负责。

| 候选 | 接口和取舍 |
| --- | --- |
| [FFmpeg n9.0.2](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/mlpdec.c#L408-L419) | 标记 `AV_PROFILE_TRUEHD_ATMOS` 后把解码子流上限设为索引 2。可另构建为基础 PCM 对照。[OOA 当前配方](../../tools/build_ffmpeg_backend.py)没有启用 TrueHD 解码。[许可](https://ffmpeg.org/legal.html)随构建选项核对，该文件为 LGPL-2.1-or-later。 |
| [LibTrueHD 75d2090](https://github.com/superuser404notfound/LibTrueHD/blob/75d2090039f09a52ac7bcc81e78fb2dafb1371af/include/truehd_atmos.h#L1-L38) | C API v2 可交付平面 float、元素和更新，采用借用缓冲及自动跳过损坏数据的策略。[MIT 包装层的固定分支](https://github.com/superuser404notfound/LibTrueHD/blob/75d2090039f09a52ac7bcc81e78fb2dafb1371af/Cargo.toml#L1-L31)默认关闭矩阵插值，影响带插值的对象 PCM。可参考接口，和 truehd 共用解码来源。 |
| [SpatialAudioBridge fb8f48c](https://github.com/kristofferR/SpatialAudioBridge/blob/fb8f48ce4dcabfa288057f47a79f740cc6cac899/Rust/SpatialAudioCore/include/SpatialAudioCore/SpatialAudioCore.h#L17-L31) | C 回调交付目标 PCM，可参考[中途接入和恢复测试](https://github.com/kristofferR/SpatialAudioBridge/blob/fb8f48ce4dcabfa288057f47a79f740cc6cac899/docs/validation.md#L17-L26)。[核心清单](https://github.com/kristofferR/SpatialAudioBridge/blob/fb8f48ce4dcabfa288057f47a79f740cc6cac899/Rust/SpatialAudioCore/Cargo.toml)为 Apache-2.0，另依赖 truehd 分支和 dca。 |
| [oadec 9592dc1](https://github.com/blast1see/oadec/blob/9592dc198e078647ff8e9ea0c5ed90c45185571d/crates/oadec-truehd/src/lib.rs#L40-L57) | 另一套 Rust 解码器，导出 `Decoder`、`MultiDecoder`、呈现和 ISF 身份。工作区 [0.14.0，GPL-3.0-only](https://github.com/blast1see/oadec/blob/9592dc198e078647ff8e9ea0c5ed90c45185571d/Cargo.toml#L19-L25)，定位为外部差分工具，保留独立的原始信号参考。 |

## 无媒体接口实测

以 Rust 1.100.1 编译上述 truehd 库，依赖版本与工作区锁文件一致。下表仅调用公开的[呈现映射](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/mod.rs#L103-L136)和[选择逻辑](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/mod.rs#L209-L256)。对每对输入调用 `PresentationMap::with_substream_info`，将 `[false, false, false, true]` 交给 `effective_presentations` 与 `substream_mask_by_required_presentations`。掩码 bit 0 指子流 0。

| `substream_info` | `extended_substream_info` | 索引 3 的掩码 | 实际索引 | 所需子流掩码 |
| --- | --- | --- | --- | --- |
| 0xC8 | 0 | 0x8 | 3 | 0x8 |
| 0xC8 | 1 | 0xC | 3 | 0xC |
| 0xE8 | 2 | 0xE | 3 | 0xE |
| 0xFC | 3 | 0xF | 3 | 0xF |
| 0x7C | 0 | 0 | **2** | 0x7 |

最后一行展示了自动回退。严格对象模式应核对实际索引。为保留该信息，可用 [`Decoder::decode_presentations`](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/decode.rs#L79-L121) 读取按有效索引返回的数组。单结果接口会直接选取首个有效输出。

第二组探针以 FBA、`substream_info=0xC8` 为上下文，给 [`ChannelMeaning::read`](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/structs/channel.rs#L40-L116) 输入自写十六进制字段。各行均以 `0000000000000001` 开头，表内列出其后的字节。将解析结果放入声明四条子流的 `MajorSyncInfo`，比较 [`StreamDescription::from_access_unit`](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/describe.rs#L259-L285) 和 [`AccessUnit::get_channel_labels(3)`](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/structs/access_unit.rs#L368-L376)。

| 后续字节 | 声明的组成 | 实测 |
| --- | --- | --- |
| `2f9ed3880c82` | C、LFE、10 路 ISF、2 个动态对象 | 两个接口的标签都只有 C、LFE，动态对象计数字段的原始值为 1 |
| `2f9ef08bfe00` | 16 路纯声道床 | [`has_object_presentation`](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/describe.rs#L154-L163) 为真，`carries_objects()` 为假 |
| `1f9ea194` | 单 LFE 床与 10 路 ISF | 摘要标签为空，AU 标签为 LFE |
| `1f9e2c00` | 首路 LFE 与 2 个动态对象 | 两个接口都给出 LFE |

第三组只验证 OAMD v0 的节目字段。用 `ObjectAudioMetadataPayload::read` 读自写的零元素载荷 `17 80` 和 `12 24 00`，前者解析为 LFE 加 11 个动态对象，后者为 10 路 ISF。[oamd 0.1.3 的 `b_dyn_object_only_program()`](https://github.com/truehdd/oamd/blob/91cd1d47db430c189ac9fa8575147ca7a7ef5406/src/payload.rs#L139-L161) 分别返回假、真，和两组载荷内的标志恰好相反。应按原始载荷和 [OAMD 节目结构](oamd.md#2-位序与节目槽位)核对。另需注意，truehd 功能表中“跳过床对象元素”的描述与锁定依赖有差异，[oamd 已尝试解析该元素](https://github.com/truehdd/oamd/blob/91cd1d47db430c189ac9fa8575147ca7a7ef5406/src/payload.rs#L434-L445)，解析成功也只说明取得了字段。这些测试只覆盖字段与接口行为，未解码压缩音频。

## 第四呈现解码与绑定的验收方案

首个信号实验限定为 48 kHz、连续流、单一稳定节目，使用动态对象及可选首路 LFE。以下步骤描述候选后端的对照路径。

1. 用 `Extractor` 分帧，[Parser](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/parse.rs#L163-L225) 与 Decoder 使用相同的呈现请求。保留 major sync、restart header、AU 偏移、原始 Evolution 载荷及诊断，及时取走分支记录。直接使用 [StreamFrame](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/stream.rs#L198-L215) 会失去原始载荷和部分配置。
2. 解码器已执行[矩阵插值、移位及 `ch_assign` 重排](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/decode.rs#L784-L861)。以[返回值](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/decode.rs#L916-L939)的 `sample_length × channel_count` 读取 `pcm_data[样本][输出列]`，按有符号 24 位整数留存参考，转平面 float 时除以 `2²³`。按连续配置、实际呈现、输出列标识信号，保留到 AU 的追溯关系。
3. 动态专用模式的可选 LFE 占第 0 列。混合模式按表 18 的床位序、表 19 的 ISF 环序、动态对象序号展开。ISF 码 2、3、4 分别对应 7+3、9+5、7+5+3 路，按 M/U/L 依次展开。其他码在此载体保留。[OOA 的通用 ISF 表](../../src/oamd_isf_format.hpp)范围更宽。表 18 位 9 指定 LFE2，仍需独立激励核对重构列和渲染路由，适用范围限于 TrueHD。
4. 上游用 [`flags & 0x1000`](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/structs/extra_data.rs#L124-L156) 识别 Evolution，用 [payload ID 11](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/decode.rs#L470-L498) 读取 OAMD。2018 年说明将该标志位列为保留，§4.8 只规定 EXTRA_DATA 外层结构。将这条路径标为实现证据。保留[包装字段与载荷字节](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/structs/evolution.rs#L11-L106)，逐项核对槽位类型、顺序、总数、分组和覆盖区间。区分本 AU 无新更新、解析失败、前驱缺失和节目冲突。后端可对损坏 OAMD 只发警告并继续输出 PCM。

## 时间和随机访问

48 kHz 的标称 AU 为 40 个采样。按 Dolby §§2.7、4.6、4.7，`input_timing` 用于 FIFO，restart 的 `output_timing` 是输出首样本编号模 65536。连续区间展开回绕，以输出位置推进 minor AU，按实际有效长度处理流尾。单独保留容器 PTS、裁剪与配置边界。上游的[累计样本计数](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/stream.rs#L488-L505)跳过重复 AU，亦未计入 [`gap_before`](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/decode.rs#L193-L216)。拼接处需利用外部时间依据另行判定。

48 kHz 更新时刻的候选公式为 `AU 输出首样本 + Evo.smploffst + OAMD.sample_offset + 32 × block_offset_factor`。其中后两项依据 [TS 103 420 V1.2.1 §5.3](https://www.etsi.org/deliver/etsi_ts/103400_103499/103420/01.02.01_60/ts_103420v010201p.pdf#page=24)，TrueHD 的外层锚点取自 [truehdd 的 DAMF 导出实现](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/src/damf.rs#L413-L441)。其[单块示例](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/src/damf.rs#L1056-L1071)把 3040、7、16、1 映射到 3095，事件落在下一 AU。缺省偏移、非零外层偏移、多更新和跨 AU 渐变仍需配对向量。按 40 样本递进 AU，按事件时间推进 OAMD。

seek 索引应保存可重启的 major sync 字节位置、展开后的采样位置和配置。恢复对象状态还需要能独立起算的元数据，以及跨越目标位置的渐变起点、终点和待生效更新。先从能恢复两者的较早位置重置解析器、解码器及元数据历史，预解至目标样本再切片。缺少快照时可从流首重放作基准。对比连续解码和 seek 的首样本、全部后续事件及各路 PCM，覆盖无新载荷的 major sync 和渐变中点。

## 语料与最小验收

最有用的公开线索是 oadec 的[手写场景及来源清单](https://github.com/blast1see/oadec/blob/9592dc198e078647ff8e9ea0c5ed90c45185571d/crates/oadec-cli/tests/fixtures/README.md#L1-L13)。[场景 JSON](https://github.com/blast1see/oadec/blob/9592dc198e078647ff8e9ea0c5ed90c45185571d/crates/oadec-cli/tests/fixtures/authored-scene.json)和[编码任务](https://github.com/blast1see/oadec/blob/9592dc198e078647ff8e9ea0c5ed90c45185571d/crates/oadec-cli/tests/fixtures/fixture-thd.xml#L20-L36)的 SHA-256 与清单一致。输入为 48 kHz、96,000 个采样、静音 LFE 加 6 个对象，含 5 个可辨识频率和 3 次脉冲。DEE 5.2.1 配置 12 个空间簇。以下数值来自对固定提交中两段 JSON 记录的读取，媒体摘要由上游提供，未在 OOA 下载或解码媒体。

- [码流记录](https://github.com/blast1see/oadec/blob/9592dc198e078647ff8e9ea0c5ed90c45185571d/crates/oadec-cli/tests/golden/authored-scene-mlp.txt#L4-L23)给出 2,400 个 AU、22 个 major sync、`0xFC/3` 和 LFE 加 11 个动态对象。第四子流的 [0x31EC 重启头与 124 个插值块](https://github.com/blast1see/oadec/blob/9592dc198e078647ff8e9ea0c5ed90c45185571d/crates/oadec-cli/tests/golden/authored-scene-mlp.txt#L320-L342)可用于检查矩阵插值。
- [OAMD 记录](https://github.com/blast1see/oadec/blob/9592dc198e078647ff8e9ea0c5ed90c45185571d/crates/oadec-cli/tests/golden/authored-scene-mlp.txt#L1284-L1358)含 63 个单块载荷，13 个块的偏移因子为 1。渐变时长合计 `62 × 1536 + 768 = 96000`，与 `2400 × 40` 一致。外层偏移全为 0。该样本无法检验非零外层偏移、活跃 LFE 或 ISF。保护字段的[上游验证状态](https://github.com/blast1see/oadec/blob/9592dc198e078647ff8e9ea0c5ed90c45185571d/crates/oadec-cli/tests/golden/authored-scene-mlp.txt#L99-L116)为未尝试。

oadec 记录了合成来源，纳入语料前还需确认具体素材的使用和再分发条件。truehd 的[测试清单](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/Cargo.toml#L9-L12)说明部分测试依赖不可分发的码流与转储。其[纯床参考摘要](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/tests/decode_verify.rs#L574-L613)可供设计对照。OOA 仅登记有明确条件的本地语料或自写合成信号。代码许可、素材权利、专利、商标和产品认证分开审查。

| 验收阶段 | 最小证据 |
| --- | --- |
| V1–V2 载体和兼容呈现 | 完整 AU 与任意分块的目录、位置和选择一致。覆盖缺第四呈现、纯床、截断、CRC 错误与配置变化。按扬声器身份和统一位深、增益对比独立基础 PCM。 |
| V3 第四呈现 | 经授权的编码后逐列整数参考或第二套解码器差分，逐样本比对有效长度、插值块和通道重排，分别记录参考来源。另查重启校验、dialnorm、DRC 和已应用的增益。 |
| V4 绑定 | 已知两条运动轨迹及独立 LFE 激励，交换两列、交换元数据、移动一个采样均应检出。比较跨 AU 更新、回绕、短尾、reset 和 seek。来源声轨与空间聚类后的列分开记录。 |
| V5–V6 渲染与宿主 | 对 2/6/8/10 路逐扬声器核对时序、方向和增益。覆盖长流空间上限、返回帧生命周期、跨平台安装与旧 ABI 消费。混合床与 ISF 另需逐分量激励和独立矩阵对照。 |

**主要接入成本**在元数据、时钟和宿主边界。truehd 要求 Rust 1.88 以上，只提供 Rust 库。可选构建需固定依赖闭包，使用私有 C 边界管理缓冲所有权和错误，验证跨平台链接。OOA 已有 [OamdDecoder](../../include/ooa/oamd.hpp) 和 [ISF 表](isf.md)，但 [OamdRenderer](../../include/ooa/oamd_renderer.hpp) 目前接收 [JocBoundFrame](../../include/ooa/joc_scene_binding.hpp)，来源限定为 JOC 行或旁路 LFE。完成逐列绑定后再提取渲染所需的公共输入，保留 TrueHD 自己的来源与时间，另验 JOC 路径的 PCM 和 ABI 兼容性。
