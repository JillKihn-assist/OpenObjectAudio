# MPEG-H Audio：准入评估与首个 profile

核对日期：2026-12-14。本文是 [路线图 §10](../ROADMAP.md#10-新格式准入与实施优先级) 要求的格式范围记录：核对 Fraunhofer mpeghdec 的公开接口能交付什么、宿主能设置哪些交互参数、可用素材能验证到哪一层，并据此定义首个 profile `mpegh_mhm1_rendered_v1` 与它的验收证据。实际能力以[支持矩阵](../SUPPORT.md#mpeg-h-audio)为准。

结论先行：mpeghdec 的公开接口只交付渲染到目标扬声器布局后的 PCM，不交付渲染前的元素信号或对象元数据。因此本库**不声明** MPEG-H 的对象重构、场景绑定或由 OOA 渲染；首个 profile 是“解码器渲染输出”的准入：确定的目标布局 PCM、逐声道的 OOA 扬声器身份、精确时间、宿主交互与错误行为。

## 标准与实现

| 项目 | 内容 |
| --- | --- |
| 标准 | ISO/IEC 23008-3（MPEG-H 3D Audio）；mpeghdec r4.0.1 的 README 引用 [ISO/IEC 23008-3:2026](https://www.iso.org/standard/90199.html) |
| 解码器 | [mpeghdec r4.0.1](https://github.com/Fraunhofer-IIS/mpeghdec/tree/r4.0.1)（提交 `4448b69`），声明能力为 Baseline profile Level 4 |
| MP4 读取 | [mmtisobmff r1.0.4](https://github.com/Fraunhofer-IIS/mmtisobmff/tree/r1.0.4)（`e296913`）与其工具库 [ilo r2.0.2](https://github.com/Fraunhofer-IIS/ilo/tree/r2.0.2)（`b8cb3eb`），即 mpeghdec 示例程序所用的读取器 |
| 目标布局 | mpeghdec Wiki 的 [target layouts](https://github.com/Fraunhofer-IIS/mpeghdec/wiki/MPEG-H-decoder-target-layouts)（Wiki 提交 `c5decdc`）：索引 1–20 为 CICP，更大的值是 mpeghdec 自己的列表 |

`mpegh3daProfileLevelIndication` 中 0x0B–0x0F 为 LC profile Level 1–5，0x10–0x14 为 Baseline profile Level 1–5。下文的 TRI 素材在码流配置中声明 0x0D（LC Level 3），mpeghdec 解码它没有错误、没有隐藏帧；传输层素材声明 0x10–0x13（Baseline）。LC 中 Baseline 以外的工具（例如 HOA 内容）不在本次证据之内。

## 接口评估

| 接口 | 内容 | 对本库的意义 |
| --- | --- | --- |
| [`mpeghdecoder.h`](https://github.com/Fraunhofer-IIS/mpeghdec/blob/r4.0.1/include/mpeghdecoder.h) | `mpeghdecoder_init(cicpSetup)` 在打开时固定一个目标布局（拒绝 ≤0、8、21–99、352–399 与 >422）；`setMhaConfig` 接收 `mha1` 的带外配置；`processTimescale` 送入一个访问单元及其时间戳；`getSamples` 每次取出至多 3072 个样本/声道的交错 int32 PCM；`flushAndGet` 排空、`flush` 丢弃；`setParam` 只有 DRC 与响度参数 | 输出是渲染后的目标布局 PCM，带 `numSamplesPerChannel`、`ticks`、`pts`（纳秒）、`loudness`（以 −0.25 LU 为步长）与 `isConcealed` |
| 内部 `aacdecoder_lib.h`（不安装） | 声明 `AAC_MPEGH_GOA_ENABLE = 0x0909`（“Export object meta data for 3D post processing”） | `aacDecoder_SetParam` 中没有处理它的分支，r4.0.1 未实现；公开头也不导出。**没有渲染前对象接口** |
| [`mpeghUIManager.h`](https://github.com/Fraunhofer-IIS/mpeghdec/blob/r4.0.1/include/mpeghUIManager.h) | `FeedMHAS` 读入 MHAS 访问单元，`GetXmlSceneState` 给出场景 XML（preset、元素、组、switch group、允许的交互范围），`ApplyXmlAction` 接收 ActionEvent XML，`UpdateMHAS` 把交互写回访问单元（缓冲比输入多 256 字节）后再送入解码器 | 宿主可选的交互：preset（动作类型 30）、静音（40）、突出度（41）、方位（42）、仰角（43）、switch group 选择（60）；ActionEvent 须带场景的 uuid 与版本 |

用目标布局 PCM 冒充对象信号、或从渲染结果反推对象，都不符合本库的准入规则。若以后 mpeghdec 公开渲染前接口，或另有可用的 MPEG-H 解码实现交付元素信号与元数据，对象重构与绑定按新的 profile 另行评估。

## 首个 profile：`mpegh_mhm1_rendered_v1`

| 范围 | 首个 profile | 不在范围内 |
| --- | --- | --- |
| 载体 | ISO BMFF 中的 `mhm1` 轨（普通与分片 MP4），带内 MHAS 配置；取第一个 MPEG-H 轨，与 mpeghdec 示例相同 | `mha1`（带外配置）、`mhm2`/`mha2`、MPEG-2 TS、原始 MHAS 流、IEC 61937；本次素材中没有 `mha1` |
| 采样率 | 素材的 48 kHz | 其他采样率未经素材验证 |
| 内容 | 声道床、对象与 switch group（Baseline 工具）；配置在同步单元处改变 | HOA 内容、双耳输出 |
| 输出 | 目标布局 2、6、190、16、144、19、300（2、6、8、10、10、12、16 路），每路映射到一个 OOA 扬声器角色 | 其他目标布局：解码器可以打开，但本库没有角色映射，返回 `nullopt` |
| 交互 | preset、switch group、突出度、方位与仰角动作；目标响度（`setParam`） | 静音以外的场景持久化、无障碍偏好、DRC 效果的验证 |
| 层次 | 基础解码与渲染均由 mpeghdec 完成 | 对象重构、场景绑定、OOA 渲染、C ABI、SDK、实时路径 |

适配器 [`ooa::mpegh::RenderedDecoder`](../../src/mpegh/rendered_decoder.hpp) 是私有 C++ 组件 `ooa_mpegh_adapter`，只在配置 `OOA_MPEGHDEC_PREFIX` 时构建，不进入 `libooa`、安装包或 C ABI。它提供：

- `read_mpegh_mp4()`：经 mmtisobmff 读出轨的编码名、时间刻度、时长、采样率、`mhaC`、profile/level、参考布局、edit 列表与样本（字节、pts、时长、同步标记）；
- `read_stream_config()`：自写的 MHAS 解析，读首个带内 `mpegh3daConfig` 的 profile/level、采样率（索引或 24 位显式值）与参考布局；
- `RenderedDecoder`：`create(target)`、`set_mha_config()`、`push(au, pts, timescale)`、`receive()`（每帧的声道数、样本数、采样率、`ticks`、`pts_ns`、响度、隐藏标记与交错 int32 PCM）、`finish()`、`reset()`；`mhm1` 轨不调用 `setMhaConfig`：本地验证中对 `mhm1` 轨传入其 `mhaC` 后，调用返回成功，但之后不再输出任何帧；
- `UiManager`：`feed()`、`scene()`、`apply()`、`update()`；`update()` 须作用于刚 `feed()` 的同一访问单元；
- `target_layout()`、`profile_layouts()` 与 `speakers()`：目标布局的声道顺序与 OOA 扬声器。

### 声道身份

MPEG-H 的方位以正前方为 0、向左为正，与 OOA 的 `PolarPosition` 相同；上层仰角按 mpeghdec 的几何表取 35°。

| 目标 | 声道顺序（mpeghdec 标签） | OOA 角色 |
| --- | --- | --- |
| 2 | M_L030 M_R030 | front_left front_right |
| 6（5.1） | M_L030 M_R030 M_000 LFE1 M_L110 M_R110 | front_left front_right centre lfe surround_left surround_right |
| 190（7.1） | M_L030 M_R030 M_000 LFE1 M_L135 M_R135 M_L090 M_R090 | …… rear_left rear_right side_left side_right |
| 16（5.1+4H） | 5.1 + U_L030 U_R030 U_L110 U_R110 | 5.1 + top_front_left top_front_right top_rear_left top_rear_right |
| 144（5.1+4H） | 5.1 + U_L030 U_R030 U_L135 U_R135 | 同上（U±135 也取 top_rear，位置不同） |
| 19（7.1+4H） | 7.1 + U_L030 U_R030 U_L135 U_R135 | 7.1 + top_front_left/right top_rear_left/right |
| 300（9.1+6H） | 7.1 + M_L060 M_R060 + U_L030 U_R030 U_L135 U_R135 U_L090 U_R090 | 7.1 + wide_left/right + top_front、top_rear、top_side 各一对 |

## 时间

- 解码器延迟由 mpeghdec 在内部补偿：输出的 `ticks` 等于输入的 pts（以 48 kHz 计），第一帧的刻度为 0；
- 末尾访问单元携带 AUDIOTRUNCATION（MHAS 包类型 17），mpeghdec 据此裁去尾部（TRI 留下 512 个样本，传输层素材留下 128 个样本）；MP4 样本表中最后一个样本的时长与之相同；
- 因此输出的总样本数等于容器的轨时长（TRI 2880000，传输层素材 28800，配置改变素材 86400），与目标布局无关；
- 解码从同步样本开始：从非同步单元送入时，输出从其后的第一个同步单元开始。

## 交互

宿主通过 UI manager 读出场景并施加动作。在 TRI 素材上本地观察到：preset、switch group 与突出度动作施加于单元 100（起点为样本 102400）时，输出从样本 102144 或 102145 开始改变，即比该单元早 256 或 255 个样本；方位动作从该单元起点开始改变输出。素材允许的范围由场景 XML 给出：O1 的方位 ±109.5°、仰角 0–33°；超出范围的方位被限制到边界（方位 170° 与 109.5° 输出相同）；O1 不允许静音，静音动作被拒绝且输出不变。

目标响度按 `setParam` 设置：素材的响度为 96（−24 LKFS），目标 124（−31 LKFS）把输出缩放为 −7 dB（比值 0.44668）。目标 64（−16 LKFS，需 +8 dB）只得到约 2.38 倍而不是 2.51 倍，推测受 mpeghdec 内部限幅器约束；只有衰减方向作为证据。

## 错误与随机访问

- 空访问单元、时间刻度 0、空的 `mhaC` 在调用时被拒绝（`invalid_argument`）；
- 64 字节的随机数据、全零数据、不含配置的 MHAS 不产生任何帧；UI manager 拒绝无效数据；mmtisobmff 拒绝小的无效文件；
- 访问单元被截去一半后，mpeghdec 对之后每个单元都返回 buffer error，直到 `reset()`；在下一个单元调用 `reset()` 后，从下一个同步单元（单元 96）恢复、没有隐藏帧，单元 201 之后与连续解码逐样本相同；
- 访问单元中翻转字节或只剩 1 字节时，mpeghdec 输出标为隐藏的帧，刻度不变，之后回到与无损解码逐样本相同；
- 从同步单元开始解码，前 4 帧与连续解码相差不超过 2×10⁻³（满幅为 1），120 帧之后逐样本相同。

MP4 的截断检测依赖 mmtisobmff：本地截断探测中，CICP 6 普通与分片文件的每一种截断都被拒绝（其中一种报告为没有 MPEG-H 轨）；`moov` 位于文件末尾的 TRI 文件截去最后 1 字节时仍被接受。因此截断文件不作为确定的拒绝证据。

## 固定依赖与许可

| 组件 | 版本 | 来源与摘要 | 许可 |
| --- | --- | --- | --- |
| mpeghdec | r4.0.1 | [third_party/mpeghdec](../../third_party/mpeghdec/README.md)（固定提交的 `git archive`） | Fraunhofer FDK MPEG-H 软件许可（`LicenseRef-Fraunhofer-FDK-MPEG-H`） |
| mmtisobmff | r1.0.4 | 同上 | 同上 |
| ilo | r2.0.2 | 同上 | 同上 |

mpeghdec 自身的 CMake 以 Git 下载 ilo 与 mmtisobmff；本库的配方先以本地固定归档声明它们，构建不访问网络。三个项目的许可**只授予著作权许可，不授予专利许可**，并限定软件只用于已获相应专利许可授权的用途（第 3 节）。本库不评估、也不代为取得专利许可；是否启用这一可选组件，包括在 CI 中运行准入测试，由维护者与使用者判断。组件默认关闭，不进入任何发行产物。许可要点与构建方法见[依赖说明](../../third_party/mpeghdec/README.md)。

## 素材

Fraunhofer IIS 的 [mpegh-test-content](https://github.com/Fraunhofer-IIS/mpegh-test-content/tree/405e2ef0366e837ca8ebf5a20b4b9863861d9a96)（提交 `405e2ef`），许可为 CC BY-NC-ND 4.0：署名 Fraunhofer-Gesellschaft zur Förderung der angewandten Forschung e.V.，非商业使用，不得分发修改后的版本。文件经 Git LFS 存放，CI 在测试时按[语料清单](../../tests/corpus/mpegh-test-content.json)下载并核对 SHA-256。仓库不保存这些文件，也不保存由它们解码的音频；本文只记录摘要与测量值。

| 清单 ID | 内容 | 用途 |
| --- | --- | --- |
| `tri_fileset_17` | 音乐混音：5.1+4H 声道床、switch group 中的三路单声道解说 D1–D3、一个动态对象 O1，preset Default、Dialog+、Venue；60 s，2813 个单元，每 48 个单元一个同步单元 | 全部目标布局、交互、对象方位扫描、随机访问、损坏输入 |
| `cicp_02`、`cicp_06`、`cicp_16`、`cicp_19` | 传输层测试的 Baseline 32 kbps 声道素材，各 29 个单元 | 同标签直通与零输出 |
| `cicp_06_fragmented` | 同一 CICP 6 素材的分片 MP4 | 普通与分片 MP4 一致 |
| `config_change`、`config_change_fragmented` | 单元 0/29/58 依次为 CICP 2、14、6 的配置 | 带内配置改变 |

## 证据

测试程序 [`mpegh_admission_tests.cpp`](../../tests/mpegh_admission_tests.cpp) 分两种模式：`interface` 不需要素材，`material` 在素材缺失时跳过（返回 77）。以下按层次分别报告。

**基础解码与渲染（mpeghdec）。** TRI 素材解码到每个目标布局的结果（PCM 摘要为交错 int32 的 FNV-1a 64）：

| 目标 | 声道 | 输出样本 | 首刻度 | 帧 | 末帧 | 响度 | 静音输出 | PCM 摘要 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 2 | 2 | 2880000 | 0 | 2813 | 512 | 96 | — | `29283f79947028f2` |
| 6 | 6 | 2880000 | 0 | 2813 | 512 | 96 | — | `9fa62cd208b319c9` |
| 190 | 8 | 2880000 | 0 | 2813 | 512 | 96 | M_L090 M_R090 | `8722ff465d5bca89` |
| 16 | 10 | 2880000 | 0 | 2813 | 512 | 96 | — | `1a9f11f6119c496c` |
| 144 | 10 | 2880000 | 0 | 2813 | 512 | 96 | — | `1a9f11f6119c496c` |
| 19 | 12 | 2880000 | 0 | 2813 | 512 | 96 | M_L090 M_R090 | `c948f2e1145775ac` |
| 300 | 16 | 2880000 | 0 | 2813 | 512 | 96 | M_L090 M_R090 M_L060 M_R060 U_L090 U_R090 | `35b865fa8f776b0c` |

两个实例解码同一段得到相同输出。默认 preset 下，mpeghdec 把床的 M±110 放到 M±135、U±110 放到 U±135，因此部分输出全程静音，16 与 144 的 PCM 相同；这些输出的身份由下面的方位扫描验证。

**声道身份（本库的映射）。**

- 直通：CICP 2/6/16/19 素材解码到包含其全部标签的每个目标时，同标签的输出与源布局解码结果逐样本相同，其余输出恰为零；CICP 6 的 LFE 信号与主声道不同（RMS 低于主声道的 1/10）。传输层素材各声道的内容相同，因此直通只证明标签集合与静音，不能区分同一源内声道的互换；
- 方位扫描：在 TRI 的单元 96 把 O1 移到 ±30°、±60°、±90°、±109.5°（有上层的布局另加 (0°,33°)、(±60°,33°)、(±109.5°,33°)），比较移动前后的差异。除 M_000 与 LFE 外差异最大的输出都在 5° 内处于离该方向最近的扬声器上，左右符号一致；每个输出都至少一次成为最大者，或以 ≥0.15 的份额出现在 45° 内。立体声目标中 +90° 使 M_L030 的 RMS 变为 1.11 倍、M_R030 变为 0.87 倍，−90° 相反。M_L135/M_R135 只作为次要输出出现。

**交互。** 不施加动作的 UI manager 输出与直接解码逐样本相同。在 5.1 目标上于单元 100 施加：preset 1（Dialog+）、preset 2（Venue）、D2、D3、O1 突出度 +6 dB 都改变输出，M_000 占变化能量的 0.99 以上（测试要求高于 0.95），第一个改变的样本落在单元 99 至 100 之间；preset 0 与 D1（已处于激活状态）不改变输出；D2 与 D3、preset 1 与 preset 2 的结果互不相同；切换后场景 XML 显示 preset 1 激活。静音 O1 被拒绝（not allowed），方位 170° 与 109.5° 相同。

**传输层。** CICP 6 的普通与分片 MP4 解码相同；配置改变素材在目标 2/6/19 下保持 2/6/12 路，输出 86400 个样本，刻度等于 pts，普通与分片相同。

**不能验证或不声明的内容。**

- 对象重构、对象元数据与场景绑定：公开接口不提供；
- `mha1`、`mhm2`/`mha2`、TS、原始 MHAS、IEC 61937：本次没有素材或未接入；
- HOA 内容、双耳渲染、DRC 效果、交互的持久化与无障碍设置；
- 48 kHz 以外的采样率；LC profile 除 TRI 以外的内容；
- 其他目标布局；
- 渲染精度：没有独立的 MPEG-H 参考渲染，证据只到身份、时间与确定性，不评价 mpeghdec 渲染器的空间质量；
- C ABI、SDK 打包、实时与线程资格。

## 构建与 CI

```sh
cmake -S . -B build -DOOA_MPEGHDEC_PREFIX=/path/to/mpeghdec-prefix \
  -DOOA_MPEGH_MATERIALS_DIR=/path/to/mpegh-material
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure
```

前缀按[依赖说明](../../third_party/mpeghdec/README.md#构建)构建，配置时核对固定记录与产物散列。测试 `ooa.mpegh_interface` 不需要素材；给出素材目录时，`ooa.mpegh_materials` 先用 `tools/corpus_manifest.py verify` 核对清单，`ooa.mpegh_admission` 再运行全部素材检查。[MPEG-H 工作流](../../.github/workflows/mpegh-linux.yml)在 Linux x64 上构建 Release 与 sanitize 两个变体（sanitize 中 mpeghdec 只加 ASan，原因见依赖说明），下载并核对素材，运行 CTest 并单独输出上表。核心构建与完整 SDK 不包含这一组件。
