# Dolby TrueHD 对象音频：第一阶段适配

核对日期：2026-12-14。本文记录实验性 TrueHD 适配器 `ooa_truehd_adapter` 的范围、依赖、时间与绑定语义及其证据。实际能力以[支持矩阵](../SUPPORT.md#dolby-truehd实验)为准，验证记录见[验证规范](../VALIDATION.md#truehd-适配器)。

Dolby TrueHD 与 Dolby Atmos 是 Dolby Laboratories 的技术与商标。本适配器建立在 truehd crate 之上，该 crate 的作者把它定位为研究与开发用途的实现，不面向生产环境或消费级回放（见其 [README](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/README.md)）；本适配器同样是研究实现。本仓库及其依赖的开源许可不包含、也不意味着任何专利许可；使用者自行判断所需的权利。

## 范围

第一阶段只证明并交付三件事：TrueHD 码流中真实的对象 PCM 与其原生 OAMD 能取出；presentation 可选；对象槽位与 PCM 声道的绑定、随机访问和样本时间有明确语义。分层结论如下，各层分别报告。

| 层次 | 状态 | 说明 |
| --- | --- | --- |
| 基础解码 | 已验证 | presentation 0–3（2、6、8、16 路）的 24 位 PCM；声道标签、采样率、sample-accurate 时间线 |
| 对象提取 | 已验证 | presentation 3 的各声道 PCM 与 Evolution 帧中 payload ID 11 的 OAMD 原始字节，后者由 OOA 自己的 [OAMD 解析器](oamd.md)与 crate 的解析器分别读取并逐项比较 |
| 绑定 | 槽位到 PCM 声道 | OAMD 节目的第 i 个槽位绑定到 presentation 3 的第 i 路 PCM，床槽位须与声道标签及 major sync 声明一致；尚未生成场景模型中的对象元素 |
| 渲染 | 未提供 | 没有 renderer 消费 TrueHD 对象；`TrueHdFrame::scene` 只含 PCM 平面与按标签建立的 DirectSpeakers 床 |

## 依赖与构建

| 项目 | 内容 |
| --- | --- |
| 依赖 | [truehd 0.9.0](https://crates.io/crates/truehd/0.9.0)（Apache-2.0，仓库 [truehdd](https://github.com/truehdd/truehdd) 子目录 `truehd/`，发布提交 `e004cb7`），经它使用 [oamd 0.1.3](https://crates.io/crates/oamd/0.1.3)（Apache-2.0） |
| 接入方式 | [third_party/truehd/shim](../../third_party/truehd/shim) 中的小型 Rust shim 提供私有 C ABI，CMake 以 `cargo build --locked --release` 构建为静态库；shim 与 C 头文件均不安装 |
| 开关 | `-DOOA_TRUEHD=ON`，默认关闭；关闭时核心构建不需要 Rust。需要 Cargo 与 Rust 1.88 或更新版本，`OOA_TRUEHD_CARGO_OFFLINE=ON` 只用 Cargo 的本地缓存 |
| 固定 | `Cargo.lock` 固定 13 个 crates.io 包的版本与 SHA-256，Cargo 下载时核对；[pinned.json](../../third_party/truehd/pinned.json) 记录同样的版本、SHA-256 与许可，配置时 CMake 核对两者一致且锁文件中没有多余的包 |
| 许可 | 全部依赖闭包为 Apache-2.0、MIT OR Apache-2.0、Unlicense OR MIT 或 (MIT OR Apache-2.0) AND Unicode-3.0（后者仅 `unicode-ident`，编译期过程宏使用，不链接），均允许与 Apache-2.0 的本库一同再分发，见 [third_party/truehd](../../third_party/truehd/README.md) |

crate 自带 `StreamDecoder` 只交付解析后的 OAMD，不保留 payload 原始字节与 major sync 中的 16 声道 presentation 声明。shim 因此直接驱动 crate 的 `Extractor`、`Parser` 与 `Decoder`，按 `StreamDecoder` 同样的规则维护时间线与配置 epoch（采样率、声道数或标签变化，或 `substream_info` 改变时开始新 epoch），并把 payload 原始字节、crate 的解析结果与 major sync 的 `extra_channel_meaning` 一起交出。shim 的每个入口捕获 panic，crate 在恶意输入上 panic 时报告 `dependency_error`，解码器保持失败状态直到 `reset()`。

## 接口

`ooa::TrueHdDecoder`（[头文件](../../include/ooa/truehd_decoder.hpp)）是串行工作线程对象：

- `create({presentation, strict_lossless})`：presentation 0–3，超出范围返回空指针。码流没有所请求的 presentation 时，由 crate 解析到最高的可用 presentation，帧中报告实际（effective）presentation。
- `push(bytes)` 接受任意切分的字节，解码其补全的每个 access unit；`receive()` 依次交出 `TrueHdFrame`，无可交出时返回 `need_input`，`finish()` 之后返回 `end_of_stream`。
- `strict_lossless`（默认开）把 crate 解析器与解码器的警告当作错误：每个 restart header 的 `lossless_check`（编码器按其输入计算）及流一致性检查都成为硬检查。关闭时这些问题只记日志，PCM 照常交付。
- 错误在 `reset()` 之前一直有效；`last_error()` 给出 crate 的诊断。

`TrueHdFrame` 含：access unit 序号与字节偏移、实际 presentation、major sync 标志、配置变化（新 epoch）、duplicate 与 `gap_before`；PCM 场景帧（每路一个平面，ID 为声道序号加 1，24 位整数除以 2²³，精确）；crate 给出的声道标签；两声道 presentation 的 decoder channel modifier；presentation 3 的 16 声道声明（动态对象专用、LFE、内容描述）；本 AU 携带的 OAMD payload；本 epoch 内最近一个 payload；绑定状态。

## 时间语义

- 时间线以所选 presentation 的已接受样本计，从 `reset()` 后的第一个 major sync 开始为 0。配置变化开始新 epoch，样本计数继续累加（与 crate 的 `StreamDecoder` 相同），OAMD 状态在新 epoch 清空。
- duplicate access unit（seamless branch 之后重述已解码的时间）不交付 PCM（`scene` 为空），时间线不前进；crate 建议丢弃它们。
- `gap_before` 报告按 restart 时序在本 AU 之前缺少的样本数，适配器不插入静音，也不计入时间线；宿主需要时自行补零。
- OAMD payload 的 `applies_at` 为所在 AU 的起始样本加 Evolution payload 配置中的 `smploffst`（缺省为 0）；OAMD 对象元素的第 u 个更新从 `applies_at + updates[u].start_sample` 开始（`start_sample` 已含 `sample_offset` 与 32 样本为单位的 block offset），在 `ramp_samples` 内渐变。这与 truehdd 命令行工具导出 DAMF 事件时的位置（AU 起点 + `sample_offset` + block offset + `smploffst`）一致。

## 绑定

presentation 3 每路 PCM 对应 OAMD 节目中按节目顺序排列的一个对象：先是 major sync 标注的床声道，再是动态对象。`TrueHdMetadata::binding` 与 `TrueHdFrame::binding` 取下列状态：

| 状态 | 条件 |
| --- | --- |
| `bound` | OOA 解析成功；槽位数等于 PCM 路数；开头的床槽位逐个等于各路声道标签对应的 OAMD 床声道；其后全是按序号排列的动态对象；major sync 的 `dyn_object_only` 与 LFE 声明和节目一致 |
| `not_object_presentation` | 实际 presentation 不是 3 |
| `channel_based` | presentation 3 未声明对象（如全部为床的 16 声道节目），也没有 OAMD |
| `awaiting_metadata` | 声明了对象，但本 epoch 内尚未收到 OAMD（例如从中途的 major sync 开始解码） |
| `metadata_error` | OOA 的 OAMD 解析器拒绝该 payload，错误码保留在 `parse_error` |
| `channel_count_mismatch` / `bed_mismatch` | 槽位数与 PCM 路数不符；床槽位与标签或 major sync 不符 |
| `unsupported_program` | ISF、多个床实例、保留节目类别或动态对象不按序号排列 |

绑定成功时 `slots[i]` 给出槽位、PCM 平面序号与场景信号 ID。PCM 平面与 OAMD 的对象位置、增益和活动状态都已可用，但尚未转换为场景模型的对象元素，也不经过任何 renderer。

## 随机访问

解码从输入中第一个 major sync 开始，之前的字节跳过。宿主 seek 时调用 `reset()`，再从某个 major sync 的字节偏移开始送入。测试证明：从每个 major sync 恢复后，剩余 access unit 的 PCM 与连续解码逐样本相同，时间线相对恢复点从 0 开始；在下一个 OAMD payload 到达之前帧为 `awaiting_metadata`，之后的元数据（位置、增益、活动状态与更新时间，以恢复点为原点）与连续解码相同。从 access unit 内部开始时，解码在下一个 major sync 恢复。需要在 seek 目标处即有元数据的宿主，可从目标之前最近一个 OAMD payload 之前的 major sync 开始预解码，再丢弃目标之前的输出。

## 错误

| 情况 | 结果 |
| --- | --- |
| 同步、parity、CRC、语法错误，严格模式下的 `lossless_check` 不符或流一致性警告 | `corrupt`，带 crate 诊断（AU 序号与字节偏移） |
| `finish()` 时缓冲中有不完整的 access unit | `truncated`；之前完整的 access unit 已交付 |
| 其后的任何 `push()` | `failed`，直到 `reset()` |
| `finish()` 之后 `push()` | `finished` |
| crate panic | `dependency_error`，解码器失败 |
| 不含同步字的字节 | 不产生输出，也不报错（等待 major sync） |

## 素材

测试使用 truehd 仓库在固定提交 `e004cb7` 的 `truehd/tests/assets/` 中三份 Atmos 编码器输出片段，清单见 [tests/corpus/truehd-fixtures.json](../../tests/corpus/truehd-fixtures.json)，CI 在测试时下载并核对 SHA-256，本仓库不保存。仓库整体以 Apache-2.0 发布，文件本身没有单独条款；但 `truehd/Cargo.toml` 注明测试所需的码流与元数据转储“不可分发”，因此不放入发布的 crate。清单把再分发状态记为 `unknown`：这些文件只在测试时从原处取得，不随本仓库或其产物分发。

| 素材 | crate 测试给出的事实 | 本适配器的用途 |
| --- | --- | --- |
| `fba_atmos_cbi.mlp` | 某 FBA Atmos 编码的 AU 2944–3080：四个子流、四个独立 presentation（2/6/8/16 路），136 AU、5,440 样本、48 kHz；16 个元素全是床，没有对象元数据；四个 presentation 的 FNV-1a 64 摘要由编码器的源 WAV 计算 | presentation 选择与逐位无损的基础解码；presentation 3 为 `channel_based` |
| `fba_atmos_obj.mlp` | 140 AU 的 Atmos 编码，四个子流，LFE 床加对象，带承载元数据的 Evolution 帧 | 对象 PCM、OAMD、绑定、时间与随机访问 |
| `fba_atmos_dimtrim.mlp` | 400 AU 的 Atmos 编码，OAMD 带可选的 dimensional trim 与扩展对象元素 | 同上，覆盖更多 payload 与 major sync |

两份对象素材的 presentation 3 解码结果（本地与 CI 相同）：`fba_atmos_obj` 为 16 路（LFE 床 + 15 个动态对象），5,600 样本，2 个 major sync（AU 0、128），4 个 OAMD payload（样本 0、1520、3040、4600），全部声道数字静音；`fba_atmos_dimtrim` 为 12 路（LFE 床 + 11 个动态对象），16,000 样本，6 个 major sync，11 个 payload，各路约 −120 dBFS、峰值 16 LSB 的低电平信号。两者 Evolution payload 都不带 `smploffst`。这些素材证明对象 PCM 与元数据能被完整、无损地取出并对齐，但不含有节目意义的对象内容，不能用于评价空间位置是否“听起来正确”。

## 未覆盖

- 场景模型中的对象元素绑定（位置、增益、运动转换为 `SceneFrame` 对象）与任何渲染（OOA 原生 OAMD renderer、libear、双耳）。
- ISF 对象、多个床实例、每个 payload 含多个 update block 的 OAMD 在真实 TrueHD 流中的验证；当前两份素材的每个 payload 只有一个 update block（渐变 1,536 样本，前后更新首尾相接）。
- presentation 3 的 PCM 只由 `lossless_check`（每个 restart 一个 8 位校验）证明与编码器输入一致；FFmpeg 6.1.1 不解码 16 路 presentation，尚无独立解码器的逐样本对照。
- `gap_before` 的补零、seamless branch 与拼接流的元数据连续性、配置在流中变化的真实素材。
- 容器（MKV、M2TS、MP4）解复用、C ABI、Python 封装与 CLI 入口；适配器头文件不安装，不进入 SDK。
- 非 48 kHz 的对象流、176.4/192 kHz 素材（crate 仓库另有 `fba_176k`、`fba_192k`，未纳入本阶段）。
- macOS 与 Windows 上的构建；CI 只覆盖 Linux x64。
