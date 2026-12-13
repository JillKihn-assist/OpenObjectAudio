# 首个稳定 profile：E-AC-3/JOC 原生渲染（候选）

本文定义第一个准备冻结的支持范围 `ooa-eac3-joc-1`，并按[路线图 M6](ROADMAP.md#9-m6c-abi-1-与首个稳定-profile) 的门槛逐项列出现有证据与缺口。范围取自已经验证的 JOC 路径；在缺口补齐、ABI 冻结之前，它是候选，接口仍是 0.x 开发预览。

范围、排除项的返回结果和受验证的平台先行冻结，规则见[兼容政策](#兼容政策)；稳定发布仍需补齐 [M6 核对表](#m6-核对表)中未满足的门槛。

该候选以 ABI 1.2 引入的 E-AC-3 宿主操作为基线。后续 ABI 1.3 加入 IAMF/OAR，ABI 1.4 加入 ADM/BW64；这两个格式各按自己的输入与渲染 profile 验收。[支持范围](SUPPORT.md)

## 范围

| 项目 | 纳入 | 排除（确定的不支持路径） |
| --- | --- | --- |
| 载体 | AC-3/E-AC-3（ETSI TS 102 366）字节流或完整访问单元，48 kHz；宿主自行解复用 MOV/MP4、Matroska 或裸流 | 其他采样率的 JOC 移相路径；不完整的末尾访问单元报截断 |
| 节目 | 独立节目 ID 0…7，所选节目至多 8 个 dependent，最多 16 个具名基础声道 | dependent 争用同一位置、多 dependent 的双单声道、converted-from-AC-3 |
| 重构 | JOC（ETSI TS 103 420）配置 0/1/2 的未移相路径，配置 3/4 的 48 kHz 具名相位模型，每组 1536 样本，至多 16 条重构行 | 缺少矩阵行、基础声道身份不符 |
| 对象属性与绑定 | OAMD v0；床、ISF 与动态对象槽位；同一来源与容器内唯一的 JOC/OAMD 配对、唯一 LFE 旁路 | LFE2 与多 LFE 的来源绑定；未知必需属性与保留语义 |
| 渲染 | `OOA_OAMD_PROFILE` 的 `native_room_s420_s448_v2`（缺省）到 2.0、5.1、5.1.2、7.1、7.1.2、5.1.4、7.1.4，以及不含 ISF 槽位的 9.1.6 | 9.1.6 目标上的 ISF 槽位（没有 9.1.6 的 ISF 矩阵，返回 `OOA_UNSUPPORTED`，`missing_isf_matrix`）；`ooa_room_v1` 与 `ooa_isf_reference_v1` 不在本 profile 中（工程近似，见下文 ISF）；自定义扬声器阵列 |
| 宿主协议 | C ABI 1.2：`access_unit_probe` 列出节目并定位访问单元；`OOA_COMPLETE_SCENE` 解码、配置确认、渲染；seek 为 reset 加预滚动；目标切换为在帧边界新建渲染器、先送入保留的帧；所需长度由解码器历史、OAMD 增益斜坡与沿用属性的恢复点决定；后续配置以新 epoch 确认并重启渲染器；`finish` 与 `renderer_drain` 排空 | 音频回调中调用（`OOA_CAP_REALTIME` 为 false）；基础声道回退须显式选择 `OOA_BASE_AUDIO` |

## 排除项与诊断

下表列出宿主遇到各排除项时经 C 接口得到的结果。解码器的失败由 `decoder_receive` 返回，`decoder_diagnostic` 给出阶段（`OOA_STAGE_*`）、`detail` 与位置；所选节目的基础解码拒绝另在 `backend_known`、`backend_stage`、`backend_detail` 中给出后端原因。渲染器的失败由 `renderer_process` 返回，`renderer_diagnostic` 另给出槽位、元素与原生问题。

| 排除项 | 返回 | 阶段 | 原因 | 测试 |
| --- | --- | --- | --- | --- |
| 节目 ID 不在 0…7 | `decoder_create` 返回 `OOA_UNSUPPORTED`，不创建会话 | — | — | `decoder_session_tests.cpp` |
| 所选节目缺席 | `OOA_UNSUPPORTED` | `OOA_STAGE_BASE` | 后端 `presentation_not_found` | `decoder_session_tests.cpp`、`eac3_decoder_tests.cpp` |
| 两个以上 dependent 争用同一位置 | `OOA_UNSUPPORTED` | `OOA_STAGE_BASE` | 后端 `conflicting_dependent_channels` | `eac3_decoder_tests.cpp` |
| 双单声道带 dependent | `OOA_UNSUPPORTED` | `OOA_STAGE_BASE` | 后端 `dual_mono_with_dependent`、`dual_mono_with_multiple_dependents` 或 `dual_mono_dependent_without_channel_map` | `eac3_decoder_tests.cpp` |
| 最终超过 16 个位置 | `OOA_UNSUPPORTED` | `OOA_STAGE_BASE` | 后端 `channel_union_exceeds_limit` | `eac3_decoder_tests.cpp` |
| converted-from-AC-3 | `OOA_UNSUPPORTED`；其后再跟 dependent 时在组帧处报 `OOA_CORRUPT` | `OOA_STAGE_BASE` | 后端 `converted_from_ac3`；后者为 `invalid_access_unit` | 未测试（访问单元解析测试只覆盖分组） |
| 字节流末尾不完整的访问单元 | `decoder_finish` 之后的 `decoder_receive` 返回 `OOA_TRUNCATED`；访问单元输入中的不完整单元返回 `OOA_CORRUPT` | `OOA_STAGE_FRAMING`；访问单元输入为 `OOA_STAGE_BASE` | `truncated_frame`、`truncated_header` 或块数不足 6 的 `invalid_block_count`；访问单元输入为 `invalid_access_unit` | 字节流：`decoder_session_tests.cpp`；访问单元输入未测试 |
| 配置 3/4 在 48 kHz 以外 | `OOA_UNSUPPORTED` | `OOA_STAGE_RECONSTRUCTION` | `unsupported_phase_shift` | `joc_signal_decoder_tests.cpp` |
| 缺少重构矩阵行 | `OOA_UNSUPPORTED` | `OOA_STAGE_RECONSTRUCTION` | `missing_matrix` | `joc_signal_decoder_tests.cpp` |
| 基础声道身份不符 | `OOA_UNSUPPORTED` | `OOA_STAGE_RECONSTRUCTION` | `incompatible_base_layout`；行数或 LFE 与 OAMD 不符为 `OOA_BINDING_UNRESOLVED`、`OOA_STAGE_BINDING` | `decoder_session_tests.cpp` |
| LFE2 或第二个 LFE | `OOA_BINDING_UNRESOLVED` | `OOA_STAGE_BINDING` | `unsupported_lfe_assignment` | `joc_scene_binding_tests.cpp` |
| 保留的对象或 trim 字段、非标准次序、保留节目类别 | `OOA_BINDING_UNRESOLVED` | `OOA_STAGE_BINDING` | `unresolved_program` | `joc_scene_binding_tests.cpp` |
| 其余 OAMD 问题（不含沿用属性缺少前驱、未知元素与保留的 alternate） | `OOA_BINDING_UNRESOLVED` | `OOA_STAGE_OAMD` | `detail` 为对应的 `OOA_ISSUE_*` | 未在会话层测试 |
| 未知元素内容；不支持的 OAMD 版本 | `OOA_UNSUPPORTED` | `OOA_STAGE_OAMD` | `OOA_ISSUE_UNKNOWN_ELEMENT`；`unsupported_version` | 未在会话层测试 |
| 完整场景缺少 JOC/OAMD 配对，或载体时间不按帧对齐 | `OOA_BINDING_UNRESOLVED`；时间不对齐为 `OOA_UNSUPPORTED`，不回退到基础声道 | `OOA_STAGE_CARRIER` | `detail` 为 `OOA_CARRIER_*` | `c_api_metadata_tests.cpp`、`decoder_session_tests.cpp` |
| 渲染时遇到保留语义或不支持的元素 | `OOA_UNSUPPORTED` | `OOA_STAGE_OAMD_RENDER` | `reserved_metadata` 或 `unsupported_element`，带 `native_issue` 与 `property_origin` | `oamd_renderer_tests.cpp` |
| 9.1.6 目标上的 ISF 槽位 | `renderer_process` 返回 `OOA_UNSUPPORTED`，渲染器保持可用 | `OOA_STAGE_OAMD_RENDER` | `missing_isf_matrix`，带槽位 | `oamd_renderer_tests.cpp` |
| 自定义扬声器阵列 | `renderer_create` 返回 `OOA_UNSUPPORTED`，没有诊断；具名布局的声道置换可以创建 | — | — | `oamd_renderer_tests.cpp` |
| 在音频回调中渲染 | `query_capability(OOA_CAP_REALTIME)` 返回 `OOA_OK`、`supported` 为 0 | — | — | `c_api_tests.c` |

返回状态与阶段是宿主可依赖的结果。`OOA_ISSUE_*`、`OOA_CARRIER_*` 是公开枚举；其余 `detail` 与 `backend_detail` 的取值来自库内的 C++ 枚举，没有公开名称，只用于记录和报告问题，不属于兼容承诺。解码器诊断的 `message` 一律为 “Decoder stage failed”，具体原因只在上述字段中。

测试列中只有载体配对与实时能力两项在 C 接口上测试，其余在会话、解码后端、重构或渲染器的 C++ 层测试，C 接口按同一映射转发。converted-from-AC-3、访问单元输入中的不完整单元和会话层的 OAMD 问题映射还没有测试，见[仍需的证据](#仍需的证据)。

## 宿主操作与实际消费者

[`tests/player_host.c`](../tests/player_host.c) 是只用 `ooa/ooa.h` 的最小播放宿主，同时在构建树（`ooa.player_host`）与迁移后的安装目录（`ooa.installed_player`）中运行：

1. 打开：读入文件，逐个调用 `access_unit_probe` 建立访问单元索引（起始字节、每单元 1536 样本），首个单元给出节目列表。
2. 选节目、读取：`presentation_source_id` 选节目，字节流按任意分块送入，确认配置后渲染到 5.1.4；后续配置（JOC 序列重启）以新 epoch 确认，渲染器以新 epoch reset，保留帧作废。只导出各帧的 codec 有效样本。
3. seek：新 epoch 下 `decoder_reset` 与 `renderer_reset`，从目标单元前 p（0–4）个单元的起始字节送入，丢弃目标样本之前的输出。
4. 切换目标：在一帧的边界销毁原渲染器、为 9.1.6 新建渲染器，先送入保留的最近 w（0–4）帧并丢弃其输出，此后的帧交给新渲染器。
5. 排空：`decoder_finish`、读到 `OOA_END`，再 `renderer_drain` 到 `OOA_END`。

每项结果都与整段连续播放逐样本比较：比较前先要求双方在约定区间内每个样本恰好写入一次，区间外没有写入；丢头、丢尾、中间空洞、重复写入与区间外写入各有负对照。见[验证记录](VALIDATION.md#播放宿主)。这一消费者确定了 ABI 1.2 只需新增 `access_unit_probe`：没有它，宿主只能自行解析同步帧才能列出节目、找到 seek 位置（解码器的字节流输入必须从同步帧开始，不会自行重新同步）。

预滚动长度不需要新的查询接口。重启后的差异有三个来源（[规则](HOST_API.md#访问单元seek-与目标切换)）：解码信号，在两份素材上不到一个访问单元即与连续解码相同；渲染器的 OAMD 增益斜坡，每个在上一斜坡到达目标之前开始的更新保留 1 − k/(D + 1) 的差异，宿主从帧的更新视图即可算出；更新沿用的前驱属性，reset 后缺失，直到重新编码它们的更新（恢复点）出现，宿主从帧来源的 `OOA_ISSUE_MISSING_PREDECESSOR` 可以看出。访问单元边界本身不保证恢复。以下长度只适用于所测素材，它们每个单元都重新编码所用属性：没有斜坡的自写流预滚动 1 个单元、新渲染器不送入旧帧即逐样本相同；DEE 9.1.6 素材的 1536 样本斜坡首尾相接，每个更新只把差异乘以 1/1537，需要 3 个单元的预滚动或 3 个保留帧。

## M6 核对表

| 门槛 | 现有证据 | 状态 | 缺口 |
| --- | --- | --- | --- |
| 输入工具组合 | Dolby Encoding Engine 的 9.1.6 床（公开 `dee_joc_916.ec3`）与本地四份外部素材（Apple HLS 完整样本、ICL DEE 514／714／916、cfg4 512 样本）；自写 cfg0 双床场景 | 部分 | 只有 DEE 一种编码工具链的公开素材；其他编码器、广播与流媒体编码组合需要许可明确的素材 |
| 目标布局 | 2/6/8/10/12/16 路的身份、顺序与路由测试；DEE 9.1.6 床逐片段识别 | 满足 | — |
| 精确时间 | 源样本时钟、PTS／DTS、577 样本 JOC 延迟与 1152 样本滤波尾部由持续流测试逐周期核对；seek 后的样本位置由播放宿主核对 | 满足 | — |
| 状态转换 | 配置确认、EOF 与重复 `finish`、reset；两次 JOC 序列重启（三个配置，后两个以新 epoch 确认）；seek（0–4 单元预滚动）与目标切换（0–4 个保留帧，配置边界后只用新配置的帧）逐样本对照连续播放，差异与斜坡规则的预测相符；200 次 seek 与 reset 循环逐样本相同；沿用属性在 reset 后缺少前驱、重新编码后恢复（OAMD 解析测试） | 满足（自写与 DEE 素材） | 斜坡规则只在 DEE 一种编码链的素材上测量；其他编码器的更新间隔与斜坡长度，以及跨 seek 点沿用属性的素材（恢复点更远）需要相应素材 |
| 所有权 | 帧引用计数、reset 与会话销毁后仍可读的帧（持续流测试）；ASan/UBSan | 满足 | — |
| 旧宿主 | 以 ABI 1.1、1.2、1.3、1.4 头文件编译的 C API 测试在当前 ABI 1.5 库上运行（构建树），安装目录覆盖 1.1、1.3 与 1.4；1.0 结构前缀测试。ABI 1.4 发布时的全部 C 宿主（含 ADM、IAMF 宿主与示例）冻结保存，每次安装以所建配置的能力运行；Linux 上另把它们链接到从发布提交构建的 ABI 1.4 库，再换成当前库运行已编译的二进制，见 [ABI 1.4 宿主](../tests/abi/1.4/clients/README.md)与[验证记录](VALIDATION.md#abi-14-宿主与最小依赖组合)。见[联合 CI](VALIDATION.md#abi-14-admiamfoar-联合-ci) | 满足 | — |
| 长流内存 | ABI 1.4 联合 CI 的 Linux、macOS、Windows Release 任务各完成 8,192 AU × 4 周期、两次 reset 与 30 个进程内存检查点，运行内场景与 PCM 摘要一致。见[联合 CI](VALIDATION.md#abi-14-admiamfoar-联合-ci)，ABI 1.3 的记录见[三平台验证](VALIDATION.md#abi-13-三平台验证) | 部分 | 更多输入和状态序列下的资源上限 |
| 独立数值对照 | 五份真实素材的跨平台输出一致；DEE 床的声道身份由编码器输入次序独立给出 | 部分 | 与商业参考渲染（如 Dolby Reference Player）在同一信号上的逐声道对照及误差预算 |
| 错误诊断 | 截断、损坏、不支持组合的阶段与原因测试，各排除项的返回见[排除项与诊断](#排除项与诊断)；解析路径的 sanitizer 运行；覆盖引导的解析 fuzz：本 profile 的访问单元、EMDF、OAMD 与 JOC 四个入口在 Linux x64 上以 libFuzzer 与 ASan/UBSan 各运行 300 秒，无失败，各平台的每次 CTest 重放种子与保存的回归输入，见[解析 fuzz](VALIDATION.md#解析-fuzz) | 满足 | fuzz 为手动触发的限时运行，没有持续运行；部分排除项只在 C++ 层测试，三项未测试 |
| 可复现安装包 | `tools/build_sdk.py` 从固定材料在 Linux、macOS 与 Windows 的完整 SDK 工作流中构建、测试并验证迁移后的安装消费，重跑时复用全部依赖；`package` 把发布的 SDK 打成带源码提交、ABI、依赖许可与逐文件摘要的归档，两次打包字节相同，`verify-package` 在新目录中消费通过。见[联合 CI](VALIDATION.md#abi-14-admiamfoar-联合-ci) 与[SDK 候选包](VALIDATION.md#sdk-候选包) | 满足 | 包未发布；第三方组件与 ETSI 表的再分发条款尚未核对；二进制中仍有构建机路径字符串 |
| 支持平台清单 | Linux x64、macOS arm64 与 Windows x64 的完整 SDK 工作流，Linux 另有 ASan/UBSan；清单与各平台的编译器见[支持平台](#支持平台) | 满足 | Linux arm64 只在默认核心中持续验证 |
| 稳定 C ABI | 当前 ABI 1.5 仍是 0.x 开发预览；ABI 1.1 至 1.4 的旧宿主在每次构建中运行，见上文旧宿主 | 未满足 | 正式冻结的 ABI 版本与稳定承诺；[冻结前的验收](API_DESIGN.md#10-abi-冻结前的验收)中尚未逐项核对的部分 |

## 支持平台

本 profile 的平台清单只列出每次改动都运行完整 SDK 与安装消费的平台。所列编译器取自 GitHub 托管运行器 2026-12 的版本，运行器镜像更新后以工作流日志为准。

| 平台 | 编译器与生成器 | 持续验证 | 记录 |
| --- | --- | --- | --- |
| Linux x64（Ubuntu 24.04） | GCC 13.3；Unix Makefiles 与 Ninja Multi-Config | 完整 SDK Release 两种生成器、ASan/UBSan；仅读取与仅 ADM 读取配置；候选包的新目录消费 | [联合 CI](VALIDATION.md#abi-14-admiamfoar-联合-ci)、[最小依赖组合](VALIDATION.md#abi-14-宿主与最小依赖组合)、[SDK 候选包](VALIDATION.md#sdk-候选包) |
| macOS arm64（macOS 26） | Apple clang 21 | 完整 SDK Release；候选包的新目录消费 | 同上 |
| Windows x64 | MSVC 19.52；Visual Studio 生成器 | 完整 SDK Release；候选包的新目录消费 | 同上 |

以下不在清单中：Linux arm64 只在默认核心中持续验证（完整 SDK 有 2026-11 的单次记录），MSVC 默认 Debug 的调试迭代器（`_ITERATOR_DEBUG_LEVEL=2`，见[历史验证](VALIDATION.md#windows-默认核心)），32 位目标，以及其他操作系统与编译器。Python 封装另在默认核心中以 Python 3.9 验证。

## 兼容政策

在 ABI 冻结之前，`ooa-eac3-joc-1` 先冻结下列内容。改变其中任何一项需要新的 profile 名称，旧名称的行为保持不变：

1. **范围**：[范围](#范围)表中纳入的载体、节目、重构、对象属性、绑定、渲染与宿主协议。范围扩大另立 profile，不在原名称下增加。
2. **排除项的结果**：[排除项与诊断](#排除项与诊断)中各项的返回状态与阶段。排除项改为支持时，以新 profile 名称发布。
3. **默认算法**：`native_room_s420_s448_v2`（ID 1）的渲染规则与目标布局。改变输出数值的修正使用新的算法 ID，ID 1 继续按原规则执行。ID 2、ID 3 与 ID 4 不受本 profile 约束。
4. **平台**：[支持平台](#支持平台)中的平台在本 profile 下不移除。

C 接口按[版本规则](API_DESIGN.md#1-分发和版本)演进：minor 版本只追加函数和可选字段，保留既有结构前缀与缺省行为。每次构建都运行以 ABI 1.1 至 1.4 头文件编译的宿主，Linux 另运行 ABI 1.4 发布时编译的二进制，见[旧宿主](#m6-核对表)。ABI 1 冻结之后，这一检查扩展到冻结版本的宿主。`OOA_CAP_REALTIME` 的发布与本 profile 分开，见[路线图 M6](ROADMAP.md#9-m6c-abi-1-与首个稳定-profile)。

## 仍需的证据

- **LFE2 与多 LFE 的绑定**：需要带第二个 LFE（如 22.2 或带 LFE2 的 9.1.6 床）的真实 JOC 编码素材，各 LFE 播放可辨识的信号，以及能给出逐声道输出的独立参考（商业参考渲染或编码器输入的逐声道记录），用于确定 LFE2 由哪条重构行、哪个 OAMD 床槽位承载。在此之前绑定返回 `OOA_BINDING_UNRESOLVED`。
- **受控 ISF 的商业参考**：`ooa_isf_reference_v1` 以固定 5.1.4 参考矩阵近似 ISF 的角向控制。纳入稳定范围需要同一 ISF 信号在受控 trim、warp、balance 下的商业参考多声道输出，用来确定连续编码系数与控制施加位置并给出误差预算。
- **更多编码工具组合**：许可明确、非 DEE 编码链产生的 JOC 素材，覆盖不同对象数与 JOC 配置。
- **长流资源边界**：更多输入、配置切换与错误恢复等状态序列下的资源上限。
- **排除项的 C 接口测试**：converted-from-AC-3、访问单元输入中的不完整单元与会话层的 OAMD 问题映射尚无测试；其余排除项在 C 接口上的状态与阶段只经 C++ 层测试和同一映射推断。
- **稳定 C ABI**：正式冻结的 ABI 版本，以及包的发布、第三方组件与 ETSI 表的再分发条款核对。
- **实时资格**（不属于稳定发布门槛）：OAMD 原生渲染器已拆分为工作线程准备与回调执行，执行零分配并与 `process` 逐位相同；声明 `OOA_CAP_REALTIME` 前需要在目标机器上以 Release 构建测量最坏耗时、分位数据与超时次数，见[准备与执行测试](../tests/REALTIME.md)。
