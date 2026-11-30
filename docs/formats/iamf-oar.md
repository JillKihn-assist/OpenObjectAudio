# IAMF v2 与 OAR：格式范围与依赖评估

核对日期：2026-11-30。本文是 [路线图 §10](../ROADMAP.md#10-新格式准入与实施优先级) 要求的格式范围记录，确定 IAMF 适配器与 OAR 渲染模块的首个交付子集、提取接点、固定依赖及其许可。实际能力以[支持矩阵](../SUPPORT.md)为准；本文所列的适配器与渲染器在相应模块合入并通过验证后才进入支持矩阵。

## 标准版本

| 规范 | 版本 | 本文使用的要点 |
| --- | --- | --- |
| [IAMF](https://aomediacodec.github.io/iamf/v2.0.0.html) | v2.0.0（AOMedia Final Deliverable，2026-08-10） | 音频元素类型为声道（0）、场景（1）、对象（2）；对象元素含 1 或 2 个对象；位置参数为极坐标（方位 9 位有符号、限幅 ±180°，仰角 8 位、±90°，距离 7 位、除以 127）或 8/16 位笛卡尔坐标；极坐标动画为 STEP 或 INTER_LINEAR；编码为 Opus、AAC-LC（`mp4a`）、FLAC、LPCM（`ipcm`，16/24/32 位，16/32/44.1/48/96 kHz，交错） |
| [OAR](https://aomedia.org/specifications/oar/1.0.0/) | v1.0.0（AOMedia Final Deliverable，2026-05-27） | 渲染声道、场景（AmbiX，即 ACN 顺序与 SN3D 归一化）与对象元素；对象使用极坐标，笛卡尔输入按 BS.2127 换算；距离 0.1…1.0 按 1.0 处理，小于 0.1 时衰减高阶球谐；双耳使用 Direct、Ambient（默认）、Reverberant 三种滤波器配置 |

IAMF 规定，具体渲染算法由 OAR 规范定义。两项规范中的方位角均以正前方为 0、向左为正。

## 解码器评估：渲染前元素信号的接点

| 项目 | libiamf v2.0.1（`63cafdd`） | iamf-tools v4.0.0（`28e5b07`） |
| --- | --- | --- |
| 语言与构建 | C11，CMake | C++，Bazel 为主；CMake 需预装 Abseil 与 Protocol Buffers |
| 公开解码接口 | [`IAMF_decoder.h`](https://github.com/AOMediaCodec/libiamf/blob/v2.0.1/code/include/IAMF_decoder.h) 交付所选 mix presentation 渲染到目标布局后的 PCM | [`iamf_decoder_interface.h`](https://github.com/AOMediaCodec/iamf-tools/blob/v4.0.0/iamf/include/iamf_tools/iamf_decoder_interface.h) 同样交付目标布局 PCM |
| 渲染器 | 内置 OAR（子模块 `a7a5cc8`） | 自带渲染实现 |
| 编码依赖 | 构建时经 ExternalProject 下载 Opus 1.4、fdk-aac 2.0.3、FLAC 1.4.2；可关闭，此时只解 LPCM | 预装的 Opus、FLAC、fdk-aac 等 |
| 许可 | BSD-3-Clause-Clear 与 AOM 专利许可 1.0；内含 Speex 重采样器（BSD）与 wav 写出器（独立许可文件） | BSD-3-Clause-Clear 与 AOM 专利许可 1.0 |
| 源码体量 | 标签完整树约 5 GB（一致性测试素材）；解码器源码 `code/` 约 1 MB | 约 170 MB |

两者的公开接口都只交付渲染后的目标布局 PCM，不能直接用作元素信号。用目标布局下混冒充元素信号、补零或简单上混伪造对象都不符合本库的准入规则。

libiamf 的 `iamf_presentation.c` 是可维护的接点。每个时间单元中，所选 mix presentation 的每个元素先完成 OBU 解析、基础解码、可伸缩声道层的重建与同步，再依次进入：

1. `iamf_presentation_priv_update_element_downmix_info`、`..._gain_offset`、`..._mix_gain` 与 `..._positions`：从参数数据库取出覆盖本帧的子块（以 `parameter_rate` 计的整数时长、动画类型、起止与控制值），转换后交给渲染器；
2. `iamf_renderer_add_element_audio_data(element->block)`：元素的 planar float PCM，附带本帧的 skip、padding 与二次 skip/padding。

这些调用之后才进入 OAR 渲染。因此适配器通过一个固定补丁在此处登记观察回调：激活 presentation 时报告元素表（ID、类型、声道数、采样率、帧长、输入布局、所属 sub-mix），每个时间单元报告元素的渲染前 PCM 及其原始参数子块。补丁不改动解码与重建过程，也不改变 libiamf 的渲染输出，补丁文件及其 SHA-256 随适配器提交固定。导出原始子块而不是 libiamf 换算后的浮点时长，适配器以有理数时间计算精确的子块边界。

iamf-tools 的内部处理链同样能够提供渲染前帧，但其构建需要 Protocol Buffers 与较大的 C++ 依赖闭包，公开解码接口也不交付元素信号；首个适配器采用 libiamf。iamf-tools 的编码器接口可作为后续生成对照素材的候选。

## 渲染器：OAR 的版本与接入

OAR 的 C 接口（[`oar.h`](https://github.com/AOMediaCodec/oar/blob/v1.0.0/include/oar.h)）直接接收元素 PCM、元素配置与元数据，渲染到扬声器布局或双耳：

- 创建参数为目标布局、每块样本数与采样率；元素按组加入（最多 2 组），声道元素给出布局，场景元素给出阶数（0…4），对象元素给出对象数（1 或 2）；
- 元数据为增益（dB；常数、逐样本或动画）、IAMF 下混模式、对象位置（极坐标或笛卡尔，常数或 STEP/LINEAR 动画）与头部朝向四元数（仅双耳）；
- 目标布局包括 stereo、5.1、5.1.2、5.1.4、7.1、7.1.2、7.1.4、3.1.2、9.1.6、10.2.9.3、7.1.5.4 及 BS.2051 系统 E/F/G，另有双耳；
- 输出端可启用响度处理与峰值限幅（规范给出 −1 dBTP 上限）。

**版本选择需要维护者确认。** OAR 标签 v1.0.0 指向 `1efd01d`；libiamf v2.0.1 的 OAR 子模块为 `a7a5cc8`，比该标签多 77 个提交，`oar.h` 新增 `oar_flush`、`oar_set_limiter_threshold` 与 `oar_get_limiter_delay`，libiamf 的后处理还使用此后才加入的 `audio_effect_peak_limiter`。因此 libiamf v2.0.1 不能编译在 OAR v1.0.0 标签上。两份 OAR 链接进同一进程时，`oar_*` 接口与 `cvector`、`chashmap` 等内部函数同名冲突。本工作线固定 `a7a5cc8` 一份 OAR，供 libiamf 与 OOA 渲染模块共用；该提交的 CMake 项目版本仍为 1.0.0，实现的规范版本为 OAR v1.0.0。另一方案是渲染模块使用标签 v1.0.0、libiamf 的 OAR 隐藏在独立共享模块内部，代价是同一进程中存在两套渲染实现。

### 坐标、增益、延迟与尾部

| 项目 | 规范或实现所述 | OOA 的处理 |
| --- | --- | --- |
| 坐标 | 方位 0° 为正前、向左为正，仰角向上为正，距离归一化到 0…1；笛卡尔按 BS.2127 换算为极坐标 | 适配器保留 IAMF 原始坐标与参数来源；渲染模块按 OAR 约定传入，不改变方位符号 |
| 增益 | 元素与组增益以 dB 给出；IAMF mix gain 与 element gain offset 为 Q7.8 dB | 原始值与实际应用的阶段分别记录，每项只应用一次 |
| 延迟 | 规范未给出数值；双耳渲染器使用分段 FFT 卷积，实现提供 `oar_get_limiter_delay` | 渲染模块以脉冲实测扬声器与双耳路径的延迟，记录为 `delay_samples` |
| 尾部 | 规范未给出数值；双耳滤波器长度为 Direct 256、Ambient 8192、Reverberant 8192 样本（48 kHz，见 OBR 文档） | 以实测记录 `tail_samples`，EOF 后用 `oar_flush` 完整排空 |
| 限幅 | 可经接口关闭 | 测量与对照时关闭，并在结果中记录状态 |

### 双耳数据

OAR 的双耳渲染器（OBR）把通道和对象元素编码为三阶 Ambisonics，再与按球谐系数分解的 HRIR/BRIR 卷积。三种配置的滤波器以 WAV 字节数组形式嵌在 liboar 源码中（`binaural_filters_*.cc`，48 kHz），文件头声明 BSD-3-Clause-Clear 与 AOM 专利许可 1.0。OAR 规范 §4.2.5 只说明系数随 liboar 提供，规范与仓库都没有写明这些响应的测量来源数据集。因此本库按仓库许可使用与分发这些系数，并在文档和安装包中如实说明来源数据集未公开；耳机 profile 的验证以真实两耳响应的行为（时间差、声级差与频谱差异）为准。

## 固定依赖

| 组件 | 版本 | 来源与摘要 | 许可 |
| --- | --- | --- | --- |
| liboar | `a7a5cc8` | [third_party/oar](../../third_party/oar/README.md) | BSD-3-Clause-Clear、AOM 专利许可 1.0 |
| Abseil | 20250512.1 | 同上（OBR 依赖） | Apache-2.0 |
| PFFFT | `0aec032` | 同上（固定提交的 `git archive`） | FFTPACKv5 BSD 式许可 |
| Eigen | `3147391`，仅 MPL-2.0 部分 | 沿用 libear 的固定归档 | MPL-2.0 |
| GoogleTest | 1.17.0 | 同上，仅满足 OBR 构建声明，不进入产物 | BSD-3-Clause |
| libiamf | 2.0.1 | [third_party/iamf](../../third_party/iamf/README.md)（`code/` 目录的 `git archive`） | BSD-3-Clause-Clear、AOM 专利许可 1.0；Speex 重采样器与 wav 写出器的随附许可 |

首个子集只解 LPCM，不获取 Opus、FLAC 与 fdk-aac。fdk-aac 的许可另附专利与使用条件，接入 AAC 前需要单独的许可审查；Opus 与 FLAC 可按同样方式固定后加入。

## 首个交付子集

| 范围 | 首个子集 | 明确不支持（返回确定的 unsupported 诊断） |
| --- | --- | --- |
| Profile | IA 序列头的 primary/additional profile 在 libiamf 2.0.1 支持范围内（其能力串为 `iamf.005.005.ipcm`，即至 Advanced-2） | 更高或保留的 profile 值 |
| 载体 | 原始 IAMF OBU 序列，任意分块输入 | MP4/ISOBMFF 等容器封装 |
| 编码 | LPCM（`ipcm`），48 kHz | Opus、AAC-LC、FLAC 及其他采样率 |
| 元素 | 对象元素（1 或 2 个对象）与单层声道元素；场景元素按 ACN 身份交付 PCM | 可伸缩多层声道元素（声明多层即拒绝）、场景元素到场景模型的绑定 |
| 参数 | 对象位置（极坐标、笛卡尔）、mix gain、element gain offset，子块边界按 IAMF 7.5 节换算到样本 | demixing 与 recon gain 参数的应用、贝塞尔动画的渲染 |
| 呈现 | 按 ID 选择 mix presentation；缺省时取第一个；OAR 渲染至多两个 sub-mix，各用自己的输出 mix gain | 交互选择以外的偏好规则、两个以上的 sub-mix |

适配器分别报告四个阶段：容器与 OBU 解析、基础解码、元素信号提取、参数与对象绑定。截断 OBU、非法大小与引用、超过上限的元素或声道数、缺失或冲突的 mix presentation、不支持的编码或 profile 都有确定的错误码与诊断，不越界、不静默降级。

## 场景模型的缺口与第一个消费者

对象元素映射到拥有型帧中的对象，位置与增益保留子块时间；单层声道元素映射到具名扬声器床。本库的场景模型尚无 HOA 元素类型，首个子集中场景元素的 PCM 与 ACN 身份由适配器交付，不进入场景帧的空间绑定。第一个消费者是 OAR 渲染模块：扬声器输出覆盖 2、6、8、10 声道，耳机输出覆盖双耳；两条链路分别验收。

## 语料与可观测真值

测试使用自写 LPCM IAMF 码流：每个元素携带不同频率、极性或时段的可辨识信号，位置与增益参数块覆盖子块边界。真值来自写入的信号与参数本身：元素 PCM 与源信号逐样本相同，交换对象身份或偏移参数时间可被检出。libiamf 仓库的一致性测试素材体量大、许可随该仓库，暂不进入本库测试。
