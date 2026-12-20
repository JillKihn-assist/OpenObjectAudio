# AC-4 同步帧、呈现与子流目录

| 命令 | 每帧检查范围 |
| --- | --- |
| `ooa_streams inspect ac4 INPUT` | 同步帧、CRC、TOC（目录）前缀中的版本、序号、基础采样率、帧率和呈现数量 |
| `ooa_streams inspect ac4-toc INPUT` | 继续解析呈现、子流组、声道或对象配置、子流索引表及音频数据范围，重组本地音频子流的高帧率分片 |

基本流输入从同步字开始，格式为 [ETSI TS 103 190-1 V1.4.1 附录 G](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=315) 定义的连续 `ac4_syncframe`。[MP4 与分片 MP4](ac4-mp4.md) 的 `raw_ac4_frame` 由样本表定界。追加 `--coded-stream N` 选择轨道，索引从 0 开始。

## 分块读取

库内的 [`probe_ac4_frame` 和 `inspect_ac4_frame`](../../include/ooa/ac4_probe.hpp) 每次处理输入开头的一帧。前者读取前缀，后者在工作线程上分配并返回目录。调用方保留尚未消费的字节。目录持有解析结果，诊断文本具有静态生存期。

| 状态 | 调用方操作 |
| --- | --- |
| `need_input` | 保留前缀，追加到总计 `required_bytes` 字节后重新提交。读取长度字段期间可能需要再次补充。 |
| `frame_ready` | 读取 `frame`，按 `consumed_bytes` 前移一帧，继续提交剩余字节。 |
| `end` | 已设置 `at_end=true` 且剩余字节为空。 |
| `error` | 检查当前帧起点和 `error`。最终输入中的残缺帧也会返回此状态。 |

只有 `frame_ready` 消费输入。读取最后一块后，持续设置 `at_end=true` 直至返回 `end` 或 `error`。[实现](../../src/ac4/probe.cpp)按长度前移，帧内出现的同步字节属于该帧。

## 长度与 CRC

`raw_frame_bytes` 取同步字之后的 16 位大端长度。读到 `FFFF` 时，改用紧随其后的 24 位大端长度。`byte_count` 还计入 4 或 7 字节帧头以及可选的 2 字节 CRC，最大为 16,777,224 字节。

- `AC40` 的 `crc_present` 为假。
- `AC41` 的 `crc_present` 为真。按附录 G.4.2，从长度字段首字节到 CRC 末字节计算余数，包括扩展长度的 `FFFF`。生成多项式为 `0x18005`，寄存器初值和最终异或值均为零，按最高位优先处理，余数为零时通过。

## 时间与呈现

TOC 前缀止于 `payload_base`，语法见 [TS 103 190-1 §4.2.3.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=28) 和 [TS 103 190-2 V1.3.1 §6.2.1.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=112)。版本 0、1、2 共用这段语法。遇到版本扩展标志时，版本至少为 3，检查器报告版本超出范围。

| 字段 | 含义 |
| --- | --- |
| `sequence_counter` | 当前帧序号，范围 0–1020。0 可标记拼接点，常规序列从 1020 回到 1。跨帧连续性由调用方判断。 |
| `sample_rate` | 基础采样率 44,100 或 48,000 Hz。子流的采样率倍数另行解析。 |
| `frame_rate_num / frame_rate_den` | 每秒同步帧数。48 kHz 的索引 3 为 30000/1001。索引 13 在 48 kHz 和 44.1 kHz 下分别为 375/16 和 11025/512。44.1 kHz 只能用索引 13。详见[表 82–84](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=73)。 |
| `iframe_global`、`presentations` | 全局 I 帧标志和本帧声明的呈现数量，数量允许为零。 |
| `payload_base` | 从字节对齐的完整 TOC 末尾到首个子流的字节距离。 |

前缀检查核对剩余空间能否容纳呈现声明、子流索引表的最短语法及 `payload_base`。需要按呈现提取子流时使用 `inspect_ac4_frame`。

### 每帧的基础采样点数

[帧时钟](../../src/ac4/frame_clock.hpp)按 [TS 103 190-2 §5.11 表 47](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=110)给出 `resampler_phase` 和 `base_samples`。非零序号取模 5。序号 0 在首帧使用相位 0，在后续帧延续上一帧相位并循环递增。对分数帧率，取相邻两个有理边界分别向下取整后的差。例如 48 kHz、30000/1001 fps 的五相位依次占 1,601、1,602、1,601、1,602、1,602 点。

`base_samples` 是按帧头预测的基础采样率长度。子流倍频、实际解码和播放编辑另行处理。MP4 的 `duration` 则使用轨道 `timescale`，两者单位可能不同。

## 从呈现定位音频

目录按 [Part 2 表 4–5](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=37) 区分码流版本与呈现版本。数组下标均从 0 开始。可选字段在 C++ 中用 `std::optional` 表示，JSON 省略缺失项。

1. 从 `programs` 读呈现。每项的 `version`、`id`、`config`、`md_compat` 分别表示呈现版本、标识、配置和解码器兼容级别。`enabled` 表示呈现是否启用，`pre_virtualized` 表示已预先虚拟化，`multi_pid` 表示跨多个 PID，`alternative` 表示可选呈现。`presentation_substream` 与 `emdf_substreams` 直接索引子流表。配置 6 只携带附加 EMDF 信息。
2. 按呈现内 `groups` 的角色顺序查顶层 `groups`。呈现版本 0 的每个音频描述对应一个独立组。码流版本 1 的配置 7 在限长区内携带呈现版本 1 和内联组。码流版本 2 的呈现版本 1、2 按显式组号共享组。组内 `content_classifier` 表示内容类别，`oamd_substream` 指向独立对象元数据子流。
3. 查组内 `audio`。每项的 `substream_index` 是首个音频子流，`hsf_substream` 指向高频扩展，`sample_rate` 已计入采样率倍数。外部组可仅有描述而缺少本流索引。`rate_factor` 指定从首个索引起连续读取的子流数，`independent_mask` 的第 i 位表示第 i 个子流能否独立于先前帧解码。
4. 从顶层 `substreams` 取字节区间。所有 `byte_offset` 和 `audio_offset` 都以本帧同步字为原点。首个子流位于帧头长度加 `toc_bytes` 加 `payload_base`，后续位置由[子流表](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=81)的长度累加得到。`size_present=false` 时，唯一子流的 `byte_count` 是到原始帧末尾的可用上限，可能包含尾部填充。

未分片音频的 `audio_offset`、`audio_bytes` 由子流内的 `audio_size` 定界，范围含音频对齐填充，随后是元数据。Part 1 的呈现标识表示归属关系。[Part 2 §6.3.2.2.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=157) 要求 `ac4_presentation_v1_info` 中显式提供的标识在当前目录内唯一。

## 高帧率音频分片

[Part 2 §5.1.3](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=56) 允许一个编码帧分布在 `rate_fraction` 为 2 或 4 的连续传输帧中。传输帧序号对该值取余，余数为 0 时开始重组，最后一片的余数为 `rate_fraction - 1`。同一目录可以同时包含两种分频。按 [§6.3.2.1.3](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=156)，只要有呈现处在续片位置，全局 I 帧标志就必须为 0。

`inspect_ac4_frame` 可以单独检查任一传输帧，`substreams` 中的区间只覆盖当前片段。跨帧处理时，每条基本流使用一个 `Ac4Assembler`。依次调用 `push(inspection, bytes, frame_offset)`，传入完整目录、对应的同步帧字节和帧起点。组装器按物理子流索引收集本地音频片段，共享子流只存一份。空片保留定位信息，长度头可以横跨多个片段。最后一片到达后，`completed` 返回组装后的子流字节及音频区间。

`ac4-toc` 在完成重组的帧上输出 `assembled` 数组。每项包含 `substream_index`、`rate_fraction`、`byte_count` 和相对组装后子流起点的 `audio_offset`、`audio_bytes`。`fragments` 按顺序记录各片的 `sequence`、`frame_offset`、`byte_offset` 和 `byte_count`。裸流中片段起点为 `frame_offset + byte_offset`。MP4 中先用 `frame_offset` 匹配输出行的 `offset`，再按 `mp4_offset + byte_offset - (bytes - mp4_bytes)` 换算文件位置。

序号 1020 的下一帧为 1。序号 0 开始新单元，随后任意非零序号仍须匹配片段顺序。当前单元内的漏片、错位、拼接中断、子流数量变化及音频配置冲突都会返回错误并清空缓存。主动跳转调用 `reset()`，流结束调用 `finish()` 检查未收齐的单元。重组范围限于本流中的 `ac4_substream`，跨 PID 合并、独立元数据与高频扩展负载的重组及呈现选择留给后续流程。

## 声道与对象声明

- 声道子流的 `channel_mode` 是 [Part 1 表 88](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=77) 或 [Part 2 表 56](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=160) 的 `ch_mode`。`channel_count` 为编码宽度，`original_channel_count` 按后环绕、中置和顶部存在标志折算原始宽度。例如 7.1.4 编码中的后环绕和两路顶部若标记为静音，原始宽度为 8。
- 对象子流的 `object_count` 按 [Part 2 §6.3.2.8–10](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=161) 读取。直接编码按表 60 计数，码字 5–7 保留。A-JOC 的 `object_count` 对应完整模式，`ajoc_downmix_count` 对应核心下混，两者均计入显式 `b_lfe`。`lfe` 只反映该标志。床或 ISF 的分配描述可以跨子流，单个描述的扬声器数与当前子流的信号数有别。

目录检查限制每帧最多 65,536 项描述与索引引用，拒绝越界索引、矛盾的共享组帧率、互相冲突的子流类型及超出子流的音频长度。版本 2 要求每个组都能从引用它的呈现确定帧率。语言标签、OAMD 扩展和保留数据按语法定界。A-JOC 信号重构、对象与 OAMD 的实际绑定及渲染仍待实现。

[离线测试](../../tests/ac4_probe_tests.cpp)使用自写单声道同步帧和目录向量，CRC 期望值由多项式长除法独立计算。目录向量以标记字节核对子流位置，覆盖共享组、内联组、分片、倍帧率、扩展长度和截断边界。该模块仅使用 OOA 的 `BitReader` 和 C++20 标准库。

## 单声道与立体声 ASF 解码

`ooa_streams decode ac4-asf` 解码一个 Part 1 SIMPLE/ASF 音频子流。参见[本地码表构建说明](../../third_party/etsi/README.md#ts-103-190-1-的-ac-4-asf-码表)。此选项只影响码流工具，C ABI 的解码器能力保持不变。

```sh
ooa_streams decode ac4-asf track.ac4 output.f32le
ooa_streams decode ac4-asf movie.mp4 output.f32le --coded-stream 1 --preroll 1
```

输出文件须为新路径，内容是无文件头的小端 float32。单声道为中置 C，双声道按 L、R 顺序逐采样交错。JSON 汇总给出 `profile`、`sample_rate`、`frame_rate_index`、`channels` 及声道身份。`frames` 按每声道的采样点数计，`access_units` 按写出的访问单元数计，两者均扣除预卷。

### 声道与频谱

每帧须有一个版本 0 的呈现，绑定一个全速本地音频子流。[频谱解码器](../../src/ac4/asf.cpp)按 [TS 103 190-1 §5.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=139) 读取区间、码书、符号、扩展幅值和差分比例因子。

立体声可独立声明两个声道的窗长、分组和频带数，或采用共享分组和以下变换。频谱先分别反量化并缩放，再按各频带的矩阵合成左右声道。

| `sap_mode` | 处理方式 |
| --- | --- |
| 0 | 保留 L、R |
| 1 | 按掩码选择 M/S 频带，其他频带保留 L、R |
| 2 | 全部频带做 M/S，左声道取和、右声道取差 |
| 3 | 每两个频带共享 SAP 系数。对启用的频带，记两路频谱为 M、D，增益为 g，左声道为 (1+g)M+D，右声道为 (1−g)M−D |

稀疏 SAP 在跳过频带对后，将下一频带对的预测起点置零。[V1.2.1 §5.3.2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.02.01_60/ts_10319001v010201p.pdf#page=167)明确给出此赋值。[V1.4.1 §5.3.2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=174)的伪码省略了这一步。

### 长短窗切换

按[表 99–103](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=84)，每帧分成 1 至 16 个变换块。1,536、1,920 和 2,048 点帧允许前后半帧使用不同窗长。等长的相邻窗可合为一组，窗长改变时自动起新组。例如 1,920 点帧可由一组两个 480 点窗加一个 960 点窗组成。

每个声道按组、频带、窗、谱线的次序读取频谱。组内各窗的同一频带共用比例因子，差分从上一非静音频带延续到下一组。启用 SAP 时间预测时，若相邻组的频带数相同，则从前一组同一带对预测；首组和频带数改变的组从本组低频向高频预测。

重叠相加时，在整帧缓冲区中央对齐相邻两块，按两者中较短的窗长交叉渐变。每次输出当前块长度的采样点，剩余部分和当前块未经加窗的右半段供下一块使用。各声道合成完整帧后统一重采样。[切换测试](../../tests/ac4_switch_cli.py)在一条绝对时间轴上逐样本核对长短窗和独立声道。

### 输出时钟

[时域合成](../../src/ac4/synthesis.cpp)以双精度 KISS FFT 执行 IMDCT，按 [§5.5 表 186](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=188) 选择 KBD 窗。左右声道各自保留重叠缓冲区，普通 I 帧延续历史。起始帧和序号为 0 的拼接帧须可独立解码。拼接隔离两侧的合成和滤波历史，序号 1,020 回绕至 1 时保持连续。

| 帧率索引 | 内部点数，按索引顺序 | 重采样比 | 每声道输出点数 |
| --- | --- | --- | --- |
| 0、3、5、8、11 | 1,920、1,536、960、768、384 | 1,001/960 | 2,002、1,601 或 1,602、1,001、800 或 801、400 或 401 |
| 1、4、6、9、12 | 1,920、1,536、960、768、384 | 25/24 | 2,000、1,600、1,000、800、400 |
| 2、7、10 | 2,048、1,024、512 | 15/16 | 1,920、960、480 |
| 13 | 2,048 | 1 | 2,048 |

索引 13 原样输出 44.1 或 48 kHz 的 IMDCT 重叠相加结果，标记为 `stage=imdct`。其余索引输出 48 kHz，标记为 `stage=resampled_imdct`。[表 83、84](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=74)规定变比。OOA 选用 [128 抽头四项 Nuttall 窗多相 sinc](../../src/ac4/resampler.cpp)，各相位按直流增益归一化，截止频率取 20 kHz 和较低奈奎斯特频率的中点。

中心滤波需要 64 个输入点前瞻。解码器收到下一帧后才交付前一帧，输出时刻仍由源采样点和五相时钟决定。流外信号按静默处理，结束时排空最后一个区间。`--preroll N` 对前 N 个区间完成解码和滤波，仅写出后续样本。输出时长按 TOC 计算，容器偏差见 [`clock_delta_ticks`](ac4-mp4.md)。

### 输入元数据

`input_dialnorm_dbfs` 给出所有输入帧对话参考电平的最小值和最大值。下列 `input_metadata` 统计也包含预卷帧，计数与重采样器的输出时刻无关。

| 字段 | 含义 |
| --- | --- |
| `drc_frames` | 携带动态范围控制数据的输入帧数 |
| `dialogue_frames` | 携带对白增强数据的输入帧数，含复用参数的帧 |
| `emdf_payloads` | 当前音频子流内嵌的 EMDF 载荷总数，终止标记单独处理 |

[元数据读取器](../../src/ac4/asf_metadata.cpp)按[表 66–79](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=61)分别限定工具区和每个增益集的长度。按表 74 的剩余位数公式，增益集长度包括两位版本号。读取器按模式和帧长核对增益码字，按声道配置和处理方式检查对白增强码字。独立帧建立新配置，后续依赖帧可沿用先前的配置。内嵌 EMDF 按[表 18](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=34)读取标识、配置、字节长度和终止标记。

### 处理边界

- 支持 AC40、带 CRC 的 AC41 同步帧及[普通和分片 MP4](ac4-mp4.md)。容器模式按编码顺序解码，保留编辑列表以外的样本，要求所选片段解码时间连续。单个输出文件保持采样率、帧率索引和声道布局固定。
- 工具数据用于检查结构和统计输入。输出保持 IMDCT 级的数值尺度，播放前应核对电平。响度增益、动态范围处理、对白增强、控制延迟补偿及 EMDF 载荷语义另行验收。
- 频谱噪声填充、SSF、A-SPX、高采样率扩展、QMF、多子流混音与对象渲染超出当前范围。

[单声道](../../tests/ac4_mono_cli.py)和[立体声](../../tests/ac4_stereo_cli.py)以自写正负谱线和独立余弦和逐点核对合成结果。[时钟测试](../../tests/ac4_rate_cli.py)另用全流直接卷积在各区间边界和内部取样，覆盖普通和分片 MP4、回绕、拼接和预卷。[滤波器测试](../../tests/ac4_resampler_tests.cpp)核对通带、混叠、冲激位置与声道隔离。商业节目和独立成品解码器对照待补。
