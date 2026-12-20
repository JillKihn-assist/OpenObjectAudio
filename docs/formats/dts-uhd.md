# DTS-UHD 声道混合与 ACE

[ETSI TS 103 491 V1.2.1 附录 F.2](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=269) 的 Profile 2 使用一个完整声道混合，最多九路全频和一路 LFE。声道位置由掩码声明。通用混合中的独立信号与运动轨迹见 [XLL 点对象](dts-uhd-objects.md)。

## 码流工具

`ooa_streams inspect dts-uhd INPUT` 检查帧目录（FTOC）和时钟，按声明长度跳过元数据及音频。此命令可在默认构建中使用。实验性 [IEC 61937 多突发封装](../TRANSPORT_API.md#dts-uhd-多突发)也可直接读取完整混音及 MP4 的 `dtsx` 轨。

[SDK 配方](../SDK_BUILD.md#dts-uhd-ace)的 `--config core --with-dts-ace` 启用实验性 ACE 解码。也可通过 CMake 单独构建，提供[第 10 章数值表](../../third_party/etsi/README.md#ts-103-491-的-ace-解码表)和双精度 KISS FFT。独立解码只依赖这两项和 OOA 自身模块。[C ABI 1.23](../HOST_API.md#dts-uhd-ace-声道混合) 和 [Python](../PYTHON.md#dts-uhd-ace-声道混音) 使用相同的原生解码器，容器选轨由宿主负责。

```sh
ooa_streams inspect dts-ace input.dtsx
ooa_streams decode dts-ace input.dtsx audio.f32le
ooa_streams decode dts-ace input.dtsx tail.f32le --preroll 93
ooa_streams inspect dts-ace input.mp4 --coded-stream 1
ooa_streams decode dts-ace input.mp4 track.f32le --coded-stream 1
```

`inspect dts-ace` 在 FTOC 之后继续核对元数据、流组成、带宽、各段长度和填充。同步帧列出布局。预测帧继承最近的配置。频谱、低频和时域信号由 `decode` 检查和恢复。输入须从同步帧开始。解码错误会报告当前 AU 的字节偏移，撤销本次创建的文件。

普通 MP4 和分片 MP4 用 `--coded-stream N` 选择从零开始的文件轨道序号，计入视频及其他音轨。[原生索引](../../src/dts/uhd_mp4.cpp)核对 `dtsx`、`udts`、本地媒体范围与连续解码时间。接受单呈现、表示类型 0、48 kHz 和每样本 1,024 个采样点。呈现数按附录 B 的编码值加一解释。每个 MP4 样本应恰好包含一个 AU，样本表或分片标志应与同步字一致。每个同步帧的声道掩码按角色和仰角核对。检查结果中 `offset` 按选定轨道的裸流字节计，`source_byte` 为文件内的样本起点。输出保留全部编码样本，含编辑列表以外的预卷。

`decode` 生成小端交织 float32 PCM，摘要标记为 `native_ace_experimental`。每 AU 交付每声道 1,024 个样本。下一帧为前一帧提供窗重叠与低频插值所需的样本，首帧只建立历史，末帧按相同窗长零延拓后交付一次。`--preroll N` 解码并丢弃前 N 个 AU 的输出，保留滤波和预测历史。时间按编码流计，容器裁剪与编辑另行处理。全频输出按 2⁻¹⁵ 换算，低频按其量化步长还原。样本保留浮点峰值，绝对电平仍待独立参考验证。

| 摘要字段 | 含义 |
|---|---|
| `declared_speakers`、`declared_positions` | 按掩码从低位到高位列出角色、方位角和仰角，左正右负，LFE 位置为空 |
| `speakers` | PCM 交织顺序对应的完整角色列表。存在未绑定的流时为 `null` |
| `binding`、`coded_speakers` | `unique` 为结构唯一，`partial` 为部分已知，`external` 为外部指定。列表按原始编码顺序记录角色，待确认的位置为 `null` |
| `stream_order` | 角色未完全确定时，按低频、各单声道、各双声道流的先后顺序交付。每对内部保留编码索引 0、1。多对信号与具体扬声器对的绑定待独立测量 |
| `allocation_prediction` | 预测帧中位分配曲线参数的读取规则，整条流使用同一规则 |
| `allocation_models` | 六种位分配模型在含编码频带的全频流中的出现次数，含预卷。下标对应表 10-14 的模型编号 |
| `estimated_masking_streams` | 直接使用掩蔽估算的流数（模型 0、2、3）。后续预测流也可能受其影响 |
| `streams_with_spare_bytes`、`max_spare_bits` | 末轮精化后剩余至少一整字节的流数和最大剩余位数。其中尾部含非零位的流数另记为 `nonzero_spare_streams` |
| `over_budget_streams`、`max_deficit_bits` | 首轮精化后，频带配额之和超出可用位数的流数与最大差额。后续逐带结算会重新分摊差额 |

## 内联响度与动态范围参数

[ETSI TS 103 491 表 7-7 至 7-9](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=74) 规定完整声道混合直接在同步帧中传输一组完整节目的响度测量和三档 DRC 参数。读取到最后一档参数后紧接对象表示和声道掩码，按位衔接。字段换算与 [XLL 呈现参数](dts-uhd-objects.md#呈现响度与动态范围参数)共用。预测帧继承当前设置，下一同步帧可更新或清空。默认 PCM 保留原始电平。声道绑定完整时，[宿主渲染器](../HOST_API.md#dts-uhd-播放电平)可按[播放电平策略](dts-uhd-objects.md#播放电平)应用目标响度和显式压缩曲线。`ooa_streams decode dts-ace` 仍交付解码电平。

`ooa_streams inspect dts-ace`、[C 接口](../HOST_API.md#dts-uhd-呈现响度与动态范围参数)及 [Python](../PYTHON.md#dts-uhd-呈现响度与动态范围参数)以 `uhd_static_metadata` 输出 0 或 1 条记录。内联数据以 `packet_bytes=0` 标记，`packet_count` 和 `packets_received` 均为 1。C 读取器在预读和末尾排空时，按实际交付 PCM 的访问单元返回对应参数。

§7.5.2.1 规定完整声道混合省略四个呈现增益标志。读取器也兼容表 7-5 的四个零标志前缀。若同一组位可以解作带显式掩码的短头，亦可解作含内联响度的长头，两种解释均满足声道组成和对齐要求时返回 `unsupported_ace_metadata_prefix`。例如 `01 07 20 00 00` 的两种解释分别指向后上中置和前中置。

[自写码流](../../tests/dts_ace.py)覆盖两种前缀、预测继承和新同步帧清空参数，使用相同音频载荷对比携带与省略参数时的解码结果。下文 AndroidX 样本的静态参数为空，适用于既有路径回归。

## 声道顺序

默认保留编码顺序。低频流由唯一低频角色确定。只有一条单声道流或一条立体声流时，可分别确定对应的角色或左右声道对。多条同类流之间的对应关系需要额外的制作记录或测量。以 5.1.4 为例，通常能确认低频和中置，另八个位置保留为空。[表 9-17 和 9-23](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=146)规定了三类流的数量和解码顺序。[§7.8.11.30.9](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=122)的低位优先顺序适用于渲染例外矩阵的混音总线。

若编码器记录了源顺序，可用 `--ace-source-order` 按编码顺序给出全部角色名，用逗号分隔。解码器核对角色集合、低频位置、单声道区域及每对的左右顺序。通过后 PCM 按 `declared_speakers` 顺序输出。合法排列之间的选择依赖外部记录。

后中置高度 `TBC` 位于方位 180°、仰角 45°。下层前方 `BFC`、`BFL`、`BFR` 的方位依次为 0°、+45°、−45°，仰角均为 −30°。这四个角色按[表 B-5](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=253)映射到 MP4 中各自的扬声器位。声明层可识别 10.1 和 22.2 预设。Profile 2 的 ACE 波形解码仍限于最多 9 条全频和 1 条低频。

下例的 5.1 测试流先编码环绕对，后编码前置对。输出顺序为 `FC,FL,FR,Ls,Rs,LFE`。

```sh
ooa_streams decode dts-ace surround.dtsx mapped.f32le --ace-source-order LFE,FC,Ls,Rs,FL,FR
```

## 位分配预测

`decode dts-ace` 默认按 [表 9-56](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=170)读取 11 个符号的均匀码（`uniform11`）。`--ace-prediction unary21` 仅改变预测帧的曲线参数。它将截断一元码解出的差值围绕上帧参数作中心映射，覆盖表 9-62 的 21 档斜率。第 21 个符号由连续 20 个零组成。同步帧仍按表 9-56 读取，两种模式都由调用方选择，解码过程中保持固定。

`unary21` 是从外部测试流推导的实验规则。按 AU 从 0 计数，在 AU 138 与 185，两个相邻立体声流的分配模型不同，曲线参数位置均有连续 20 个零。按此规则定位后，两组事件中各自的前 16 个显式调整步数逐一相同。该样本覆盖模型 0、1、2 和 4。模型 3、5 的跨帧验证来自自写码流，外部互通仍待验证。

按[表 9-52 至 9-69](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=166)，模型 3 用本帧的初始频带能量构造参考曲线，再解码带符号的步数。模型 4 从上帧首轮精化前的预算恢复差分，并将下次预测的斜率索引重置为 10。模型 5 支持直接从零编码，以及在基础曲线上作模加法。三带[位串测试](../../tests/dts_ace_allocation_tests.cpp)覆盖 3→5→4→3 的切换、量化回绕及上下界的中心映射。

## 实验性解码规则

- [流头与布局](../../src/dts/ace.cpp)支持一个流集、静态声道掩码和单位增益。每条流在自己的字节范围内解析。表 8-16 的单流集和 ID 零码均为 0。实测另有两处均为 1 的紧凑形式，填充长度存于尾段首部且计入尾段总长。支持两种形式的字节对齐、长度校验和预测继承。跨同步帧保留相同几何下的合成历史。
- [频谱头和精化](../../src/dts/ace_stream.cpp)按 17、19、21 或 22 个频带处理。表 9-41 的直接延迟采用 1,020 个符号加 3，预测位 1 复用系数。表 9-46 的频率预测项跨带累积。流间噪声使用不同的确定性种子。
- [频带分配](../../src/dts/ace_allocation.cpp)的表 9-63 调用了缺少定义的掩蔽计算。OOA 用每带对数均方根与相邻较强频带之差的正部估算突出量，取各有效声道的最大值，乘以该带总频点数。对数均方根等于初始 lognorm 减去 ½ log₂ N，N 取实际频点数，log₂ N 按 Q4 四舍五入。44.1 kHz 的第 6、9、10 带（从零起算）均有 16 个频点，掩蔽估算采用 4，向量分区仍使用表 10-5 的原始数值。调整量受逐带上限和流预算约束。表 9-57 的步数上限用每带最大预算除以量化步长向上取整。预算偏差会改变向量边界和音色。
- [首轮精化](../../src/dts/ace_stream.cpp)按表 9-70 用流内全部声道的总频点数计算每频点预算，按表 9-52 和 9-72 仅为实际编码的声道扣除并读取精化位。仅左或仅右的立体声首带按 16 个频点计算，每次读取一个精化索引。
- [立体声与量化](../../src/dts/ace_bands.cpp)使用左右分离或中侧编码。中侧单分量带数允许 0 至有效频带数，全部为单分量时省略其余频带的选择位。单分量采用一位选择侧或中。双分量按和差变换逐路归一。[向量解码器](../../src/dts/ace_vq.cpp)使用递归分区和无符号金字塔索引，镜像表 10-19 的半表，按有效符号数量读取正负号。
- [时域合成](../../src/dts/ace_synthesis.cpp)以 KISS FFT 计算 DCT-IV。表 9-114 的反序作用在时域输出。反转输入会把低频搬到高频。用独立的 2,048 点加窗 MDCT 分析 500 Hz 和 1,250 Hz 叠加信号，时间反序的往返信噪比超过 120 dB。这一对照只衡量变换本身。
- [低频合成](../../src/dts/ace_lfe.cpp)对每帧 16 个低速样本解码，用表 10-20 的半核镜像成 1,024 抽头并作 64 倍插值。表 9-31 缺少预测量化系数值。实验模型将非零有符号码的幅度加 0.5、除以 32，取双曲正切并舍入至 Q16，恢复符号后递推二阶预测系数。

## 帧边界与时间

[实现](../../src/dts/uhd.cpp)按 [§6.4 表 6-11、6-12 和 6-20](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=52) 读取当前位置的帧目录。帧长等于三段长度之和，载荷内的同步字节按原段计数。

| 字段 | 同步帧 | 预测帧 |
| --- | --- | --- |
| 同步字 | `40411BF2` | `71C442E8` |
| FTOC 长度 | 包含同步字和末尾 CRC-16 | 包含同步字，省略 CRC |
| 元数据 | 1 块，长度由目录给出 | 0 块 |
| 音频 | 读块类型和长度 | 继承类型，重新读长度 |
| 时钟 | 读采样率与帧周期，跳过可选的 36 位时间码 | 沿用同步帧的时钟 |

同步帧从同步字到 FTOC 末尾按最高位优先计算 CRC-16，多项式为 `0x1021`，初值为 `0xffff`，含校验字的余数应为零。导航字段的读取范围止于 CRC 之前。表 6-11 将峰值码率平滑参数列为 XLL 参数。对单 ACE 块，若长度字段正好抵达 CRC，检查器在此结束导航。若仍有位可读且平滑标志为 1，返回 `unsupported_dts_uhd_pbr`。其余保留位与对齐位计入 CRC。

长度采用 [§5.2.3.1 的分段变长码](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=39)。FTOC、单个元数据块、单个音频块的语法上限分别为 5,408、32,767、65,535 字节，单帧最多请求 103,710 字节。按 [§9.4.1 的 ACE 时钟约束](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=141)，本模块接受 44,100 或 48,000 Hz，同一流采样率恒定，每帧 1,024 个标称样本。附录 F.2.3 对 MP4 样本条目另有 48,000 Hz 和 `MaxPayloadCode=0` 等约束。

## 增量读取

库内调用方为每条流创建一个 [`DtsUhdProbe`](../../include/ooa/dts_uhd_probe.hpp)，从已知帧边界调用 `probe_frame(bytes, at_end)`。单独检查一个同步帧可用 `probe_dts_uhd_frame`。

- `need_more` 保留前缀，补足至 `required_bytes` 后重试。跨帧状态保持原值。
- `frame_ready` 交付一帧，按 `consumed_bytes` 前移。只有这个状态消费输入。
- 最终输入设置 `at_end=true`。空输入返回 `end`，残缺帧返回 `error`。流结束、解析错误或主动 `reset()` 后需从同步帧开始。

## 离线验证

[`ooa.dts_uhd`](../../tests/dts_uhd_tests.cpp) 使用自写 FTOC 和占位载荷，覆盖四档变长码、时间码、逐字节截断、CRC 损坏、嵌入同步字、跨帧继承与重置。

外部对照使用 AndroidX Media 的 [TS 样本](https://github.com/androidx/media/blob/8c6678b657ede1e7883fc164ef73ed483c7796c3/libraries/test_data/src/test/assets/media/ts/sample_dts_uhd.ts) 和[逐帧记录](https://github.com/androidx/media/blob/8c6678b657ede1e7883fc164ef73ed483c7796c3/libraries/test_data/src/test/assets/extractordumps/ts/sample_dts_uhd.ts.0.dump)。提取出的 179,682 字节裸流共 234 帧，3 个同步帧的 11 字节 FTOC 均在音频块长度字段后直接进入 CRC。231 个预测帧中，27 个 FTOC 长 6 字节，204 个长 7 字节。逐帧长度、同步标志与 Java `Arrays.hashCode(byte[])` 均吻合。按 48,000 Hz 累计的帧起点向下取整到微秒后与参考逐帧相同。此对照验证分帧与标称时间，PCM 和声道身份需单独验证。

[自写音频测试](../../tests/dts_ace.py)使用单带及多带脉冲、独立左右向量和低频直流，按完整 2N 窗余弦和计算参考 PCM。覆盖 44.1/48 kHz、1/2/6/8/9/10 路、预卷、尾窗、两种填充、几何变化与错误回滚。单独的[合成测试](../../tests/dts_ace_synthesis_tests.cpp)覆盖长短窗切换和长时预测。

- 44.1 kHz 模型 3 信号在第 48 位开始传送频谱，11 个频带的初始预算为 `7,6,5,5,4,3,6,5,6,1,1`，逐带结算后使用 47 位编码 8 条谱线，最后一位精化首带。此向量验证 OOA 的掩蔽公式。
- 8.1 信号含一路低频、两条单声道和三对立体声。后中置按模型 5→3→4→5 切换，四个 AU 的脉冲分别从流内第 52、36、36、44 位开始（从零起算），频点为 1、3、5、7。默认仅低频已绑定。指定制作顺序后逐声道核对排列，C11 宿主按交付的 AU 核对模型和预算差额。

```sh
ffmpeg -i sample_dts_uhd.ts -map 0:0 -c copy -f data input.dtsx
python3 -B tests/dts_ace.py build/ooa_streams --androidx input.dtsx
python3 -B tests/dts_ace_mp4.py build/ooa_streams --androidx input.dtsx
python3 -B tests/dts_ace_host.py build/ooa_dts_ace_host_tests build/ooa_streams --androidx input.dtsx
```

[C11 宿主](../../tests/dts_ace_host_tests.c)用同一组信号核对整包与字节流输出、前瞻、末尾排空、读到半包时克隆、预卷及错误诊断。具有扬声器渲染能力的构建还逐路核对按外部顺序绑定的 5.1 输出。未确认的声道对仅交付 PCM。

[容器测试](../../tests/dts_ace_mp4.py)将自写信号和可选的 AndroidX 裸流分别封入普通与分片 MP4，比对完整解码及预卷后的 PCM 字节。覆盖多轨交织、错误同级轨、单字节样本边界偏移、错误同步标志、解码时间跳变与仰角冲突。

AndroidX 裸流中 3 个同步帧均声明 5.1.4，与 TS 描述符中的掩码一致。解码交付 239,616 帧 48 kHz PCM，10 条信号均非静音。第 1、93、187、233 个 AU 起的预卷结果与顺序解码逐字节相同。0.2 至 1.7 秒内的 LFE 以 30 Hz 为主，投影峰值约 0.0993。

以下位预算记录来自单侧编码精化修订前的 AndroidX 样本测试。1,170 条全频流中 483 条直接使用掩蔽估算。

| 预测读法 | 余量 ≥ 8 位 | 其中含非零位 | 最大余量 | 首轮超预算流数 | 最大差额 |
|---|---:|---:|---:|---:|---:|
| `uniform11` | 29 | 21 | 131 位 | 208 | 1,913 位 |
| `unary21` | 20 | 14 | 156 位 | 143 | 1,904 位 |

余量和差额用于定位频带边界，均无法直接衡量波形误差。该样本可验证时序、读数和重复性。缺少原始母带及独立解码 PCM，主声道保真度、多个立体声对的实际分配和完整 Profile 2 互通仍待验证。
