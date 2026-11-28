# AC-3 / E-AC-3 / JOC 载体边界

本模块提供 libooa 的首个格式专用载体实现。C++ 接口处于内部草案阶段；通用场景模型、时间线与宿主 ABI 单独定义。

## 标准依据

- [ETSI TS 102 366 V1.4.1（2017）](https://www.etsi.org/deliver/etsi_ts/102300_102399/102366/01.04.01_60/ts_102366v010401p.pdf)：E.1.2 定义同步帧语法，E.1.3.1 定义字段语义，F.1/F.2 定义 ISO BMFF 中的字节序与 sample 组合。
- [ETSI TS 102 366 V1.2.1（2008）](https://www.etsi.org/deliver/etsi_TS/102300_102399/102366/01.02.01_60/ts_102366v010201p.pdf)：E.1.3.1.4、E.1.3.1.5 定义历史低采样率语法。
- [Dolby：Dolby Digital Plus in Transport Streams](https://dolby.my.site.com/professionalsupport/s/article/An-overview-of-Dolby-Digital-Plus-in-Transport-Streams)：说明同步字与 AC-3 / E-AC-3 的 `bsid` 区分。
- [FFmpeg 8.0 的官方解析器文档](https://www.ffmpeg.org/doxygen/8.0/ac3__parser_8c_source.html)：用作历史采样率字段的兼容性核对；实现来自上述公开规范。

## 已实现范围

| 层次 | 当前行为 |
| --- | --- |
| 位读取 | MSB-first，单次读取 0～64 bit，支持跳过与字节对齐；失败保留游标和输出值 |
| 固定帧头 | E-AC-3 读取 6 字节前缀；AC-3 读取到 `acmod` 及条件字段后的 `lfeon`，大端需 7 字节、换字序需 8 字节 |
| 帧长度 | E-AC-3 使用 `frmsiz`；AC-3 使用采样率和 `frmsizecod`，保留 44.1 kHz 的奇偶字长 |
| 类型 | E-AC-3 独立、依赖、转换类型，以及具有独立身份的 AC-3 core |
| 格式识别 | `bsid` 0～10 走 AC-3 语法，11～16 走 E-AC-3 语法；保留值返回格式支持错误 |
| 采样率 | 基准 48、44.1、32 kHz；AC-3 bsid 9/10 分别除以 2/4，E-AC-3 历史语法另定义 24、22.05、16 kHz |
| 块数量 | 全采样率支持 1、2、3、6 blocks；历史低采样率固定 6 blocks |
| 声道相关前缀 | 保留 `acmod` 与 `lfeon`；实际声道身份需要后续 BSI / channel map 解释 |
| 字节序 | 大端与逐 16 bit 字交换；帧视图保留输入字节序 |
| 连续分帧 | 从已知同步边界开始，严格按声明长度推进，返回借用的完整帧视图 |
| 完整 sample | 核验子流顺序、固定前缀配置和各子流累计六块的分组结构 |

2017 版将 `fscod = 3` 标为 reserved。库同时接受 2008 版明确规定的 `fscod2 = 0/1/2` 历史语法；`fscod2 = 3` 返回 `reserved_sample_rate`。采样率数值可以直接区分该历史分支。

`sample_count()` 表示当前同步帧每条编码声道的时间长度。每块对应 256 个样本。依赖子流与其独立子流共享时间区间，求和时应依据子流组织关系。

## 同步帧与访问单元

`Eac3SyncframeReader` 读取单个同步帧。`inspect_eac3_access_unit` 接受调用方界定的一个完整 ISO BMFF E-AC-3 sample；此层的访问单元按 ETSI Annex F.2 包含每条子流六块音频，时长为 1536 / sample_rate 秒。

检查器要求每个时间组从独立子流 0 开始，独立 ID 递增。AC-3 core 按 E.1.3.1.2 占独立 ID 0，其后的 E-AC-3 dependent 保留原生类型与声道替换映射。每个独立子流后面的依赖子流 ID 从 0 递增。类型 2 子流独立解码，其后接依赖子流时返回 `invalid_substream_order`。同一时间组的所有子流须有相同采样率和块数；时间组之间保留子流数量、顺序、类型、`bsid`、`acmod`、`lfeon` 与采样率。不同时间组允许采用不同块数和帧长，例如 1 + 2 + 3 块构成一个完整 sample。

检查器使用有界栈存储，覆盖最多 8 条独立子流、每条最多 8 条依赖子流。该格式的分组规则集中在 `eac3_access_unit` 模块，供上层将时间和流身份转换为通用表示。

## 独立节目解码

固定解码后端从每个已验证时间组提取原生 independent ID 0…7 中的一个节目及其至多八个 ID 0…7 dependent。独立 ID 0 的字节起点标记时间组；所选 independent 起点标记音频来源；所选最后一个同步帧的起点标记 EMDF 元数据 owner。输入的子流 ID、CRC 和载荷字节保持原值，word-swapped 输入在送入后端时恢复标准字节序。

未选节目参与帧边界、顺序与组内一致性检查，其音频语法、CRC 和元数据保持跳过。后端仅维护所选节目的解码历史与配置；所选节目缺席返回 `presentation_not_found`，dependent 之间争用同一位置返回 `conflicting_dependent_channels`，多 dependent 的双单声道及超过 16 个最终位置各有拓扑诊断。节目选择及 PTS/DTS 映射见[宿主接口](../HOST_API.md#状态推进)。

多 dependent 的基础呈现采用最后一个 dependent 的逐块动态增益和重压缩词，前面的 dependent 保持相应存在标志为零。编码源的 dialnorm、随机噪声、overlap 和窗状态分别保留；每个同步帧独立验证长度与 CRC。最多九个同步帧的组可以达到 36,864 字节，元数据来源仍保留每帧的实际位坐标。单 dependent 的既有兼容行为保持。一般元素流的多 dependent 解码与 CMAF 对象 profile、JOC 信号布局资格分别验收。

## 输入、所有权与错误

所有解析入口接受 `std::span<const std::uint8_t>`，调用期间输入须有效。`BitReader`、`Eac3SyncframeReader` 和返回的帧视图借用输入；拥有者须保证其生命周期和内容稳定。解析过程使用固定栈空间，保持无分配、无 I/O、无异常抛出。

`parse_eac3_syncframe_header` 只要求前缀可读。其成功结果可以用于提前获取帧长；完整载荷由 `Eac3SyncframeReader` 检查是否到齐。

| 结果 | 含义 |
| --- | --- |
| `end_of_input` | 帧读取器恰好到达输入末尾 |
| `truncated_header` | 输入不足对应语法及字节序所需的前缀 |
| `invalid_syncword` | 当前边界的同步字错误 |
| `unsupported_bitstream_id` | 固定位置上的 `bsid` 超出 0～16 |
| `reserved_stream_type` | 保留的类型 3 |
| `reserved_sample_rate` | 历史语法中的保留 `fscod2` 值 |
| `invalid_frame_size` | 声明长度容纳不了已解析前缀与尾部 CRC |
| `truncated_frame` | 完整前缀声明的帧长超过剩余输入 |
| `invalid_substream_order` | sample 子流起点、顺序或依赖关系错误 |
| `inconsistent_substream_configuration` | sample 各时间组的前缀配置或子流集合有差异 |
| `invalid_block_count` | 时间组块数有差异，或完整 sample 累计块数偏离六块 |

错误结果的 `byte_offset` 指向发生问题的帧起点；缺少后续子流或音频块时指向输入末尾。错误时 `header`、`frame`、`info` 供值初始化使用，业务读取以 `error == none` 为前提。

读取失败保留位置，调用方负责补齐数据或结束处理。宿主可以在已验证的同步边界构造新读取器完成 reset/seek。容器解复用、增量字节缓存和丢失同步后的恢复由各自上层负责。

## 验证证据

`tests/access_unit_tests.cpp` 包含纯内存行为测试：跨字节位读取、64 bit 值、读取失败的状态保留、前缀字段组合、历史采样率、所有 `bsid` 值、两种字节序、帧长上下界、每个前缀和帧截断点、载荷内同步字、混合帧长、子流分组及最大子流组合。

2026-11-28 使用 FFmpeg 9.0.2 生成 9 组自写正弦信号：48 / 44.1 / 32 kHz，各含 mono / stereo / 5.1，合计 162 个真实编码同步帧。解析出的偏移、长度、采样率、块时长和声道模式与 ffprobe 对齐；ffprobe 解码帧均为 1536 个样本，FFmpeg 离线解码完成。逐 16 bit 字交换后的同一批 162 帧取得一致结果。44.1 kHz 语料包含相邻不同帧长。

ffprobe 的裸流时长使用 `1/90000` 时间基。验证使用整数时间基和 `nb_samples`，保留量化差异。

低采样率使用独立构造的头字段测试和改写前缀的分帧探针。FFmpeg 9.0.2 解码器报告 `Reduced sampling rate is not implemented`，因此该组证据覆盖字段和边界解析；真实低采样率 PCM 解码仍待验证。

复现基础测试：

```sh
c++ -std=c++20 -Wall -Wextra -Wpedantic -Werror \
  -fsanitize=address,undefined -fno-omit-frame-pointer -g \
  -Iinclude src/bit_reader.cpp src/eac3_access_unit.cpp \
  tests/access_unit_tests.cpp -o /tmp/ooa-carrier-tests
/tmp/ooa-carrier-tests
```

生成一条自有双声道素材并比较实际帧边界：

```sh
ffmpeg -hide_banner -v error -y -f lavfi \
  -i 'aevalsrc=0.125*sin(2*PI*317*t)|0.125*sin(2*PI*426*t):s=44100:d=0.65:c=stereo' \
  -c:a eac3 -b:a 192k -f eac3 /tmp/ooa-synthetic.eac3
/tmp/ooa-carrier-tests --inspect /tmp/ooa-synthetic.eac3
ffprobe -v error -f eac3 -show_packets -show_streams \
  -show_entries packet=pos,size,duration:stream=sample_rate,time_base \
  -of json /tmp/ooa-synthetic.eac3
ffprobe -v error -show_frames -show_entries frame=nb_samples \
  -of json /tmp/ooa-synthetic.eac3
ffmpeg -hide_banner -v error -i /tmp/ooa-synthetic.eac3 -f null -
```

`--inspect` 的 TSV 列依次为字节偏移、帧字节数、采样率、样本数、`acmod`、`lfeon`。生成和解码命令全程离线无声。测试语料为自写信号，下载的标准、外部音频与生成文件均留在仓库外。

## 后续格式工作

增量分帧由 `Eac3StreamFramer` 提供。一帧就绪即返回其借用视图与准确消费量，调用方继续投递未消费后缀；缓冲容量来自 `frmsiz` 的 4096 字节上限。`finish` 区分完整结束和截断，`reset` 重新建立输入起点。载荷与 AU 分组继续由相应层处理。

`parse_emdf` 按 Annex H.2 从已定界的 bit 范围读取一个容器，返回 payload 配置、数据位范围和精确消费长度，支持非字节对齐的起点。未知 payload 保留，保护数据单独标记为 `unverified`。固定 FFmpeg 后端从实际 skip/aux 语法位置导出承载区域，当前全片检查覆盖 3076 个真实区域及 12,304 个 payload。

JOC 参数解码器已处理传输矩阵的 Huffman 和频率差分；缺少 side info 的槽位返回空矩阵视图。真实样本的 3076 个 payload、2,768,400 个量化系数已与独立位流计算逐项比对。该样本覆盖全部行显式传输、五路输入、dense、fine 和单数据点；其余工具组合保留各自的合成验证范围。

对象分支的增益恢复见下节。QMF 域内核完成反量化、频带展开、时间插值和对象信号计算。可选 FFT 后端实现分析与合成，依据 §7 正文矩阵；正文合成相位与伪代码 14 的差异在实现中有明确说明。[OAMD v0 原生解析](oamd.md) 已实现节目结构、属性与更新时间；[原生绑定](joc-scene-binding.md)交付逻辑信号和事件；[原生房间渲染](../rendering-oamd.md)消费相应属性。固定后端的完整多子流、所有编码工具和真实兼容矩阵继续独立验证。

`ec-3` 容器标签、扩展字段存在或字段非零仅提供载体信息。JOC 能力报告需要 payload 识别、重构结果与元数据绑定的独立证据。当前执行能力由所选信号及渲染 profile 共同决定。

## 对象分支的 clip gain

`JocDecoder` 保留原始三位 x、五位 y，以及 TS 103 420 印刷公式 `S=1+(y/32)·2^(x−4)`。`JocSignalOptions::clip_gain_interpretation` 决定输入恢复算法：默认 `encoded_downmix` 使用 `D=(1+y/32)·2^(x−4)`，`etsi_103420` 使用 S。两者在码字 (5,6) 分别为 2.375 和 1.375。D 的表示范围为 [0.0625,15.75]；S 为 [1,8.75]。

默认解释和过渡位置依据公开的逐对象及 LFE 测量；本机合成测试独立验证运算和时序，真实单位增益流用于检查兼容性。[外部逐对象测量](https://github.com/blast1see/oadec/blob/e3ab44b8fd6221b6a256916813201eb085175e1c/docs/audit/evidence/engine-round-2026-11/50-the-clip-gain-in-the-downmix.json)

恢复只作用于对象呈现输入，位于 QMF 分析前；LFE 使用相同幅度后进入对齐延迟。基础声道呈现保留编码本来的 level。连续帧的输入样本 n 使用 `old+(new−old)·min(n,256)/256`，首帧或不连续边界直接使用已知目标值。矩阵核使用单位 clip gain，EOF 排空已恢复的历史。两个解释均保留原始 OAMD object gain，后者由 renderer 独立执行。

当前信号 worker 在配置 0/1/2 执行未移相路径，在 48 kHz 配置 3/4 执行具名 [OOA 相位模型](../algorithms/joc-phase.md)。最低子带复滤波、高带环绕旋转及实际矩阵时间分别验证；每个输出切片报告实际延迟与尾长。其他移相采样率和厂商逐对象等价性继续单独验收。
