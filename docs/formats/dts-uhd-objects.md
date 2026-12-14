# DTS-UHD 的 XLL 点对象

这条 C++20 工作线程路径处理单流、单个可选呈现的 DTS-UHD 点对象。支持 32、44.1、48 kHz 的基准时钟，以及同频或双倍采样率的单频带 XLL。对象与波形的身份来自帧目录、对象元数据及 XLL 声道集。

[ETSI TS 103 491 V1.2.1 附录 F.3–F.4](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=270) 定义了 Profile 3 的码流、MP4 样本条目和设备要求。此路径只覆盖其中一种 XLL 组合。Profile 3 的 MP4 条目为 `dtsy`、`DecoderProfileCode=1`。通用混合标志、容器类型和声道数量各自提供的信息有限，实际对象以元数据和解码波形为准。[全声道混合的 ACE 帧目录](dts-uhd.md)和 [DTS-HD 的固定 7.1.4 高度扩展](dts.md)使用各自的解析器。

## 检查与渲染

```sh
ooa_streams inspect dts-uhd-objects input.dtsuhd
ooa inspect input.dtsuhd
ooa render input.dtsuhd --target 7.1.4 --output room.wav
ooa render input.dtsuhd --target binaural --output headphones.wav
```

`ooa_streams` 输出的 `signals` 是各源的身份与原始峰值，`objects` 给出对应信号及各次更新的绝对样本、物理坐标和线性增益。坐标为右、前、上三个正轴。编码时间码另列为 `time_code`。完整 CLI 通过 [C ABI 1.8](../HOST_API.md#dts-的-c-接口)读取场景，扬声器渲染要求 libear，双耳限 48 kHz，另须相应的 OAR 组件。用 `ooa capabilities` 检查实际构建。

## MP4 和分片 MP4

```sh
ooa tracks film.mp4
ooa inspect film.mp4 --stream 1
ooa render film.mp4 --stream 1 --target 7.1.4 --output room.wav
```

`stream` 从 0 开始，取所有 `trak` 在 `moov` 中的顺序。上例选择第二轨。存在多条可读的 DTS-UHD 轨时要指定索引。与 IAMF 混合时默认沿用 IAMF 的选择规则，与 AC-3、E-AC-3 或 TrueHD 混合时可用 `--stream` 选中 DTS-UHD 轨。

[ETSI TS 103 491 附录 B](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=251) 定义了样本条目和同步规则。当前文件读取器支持自包含的 `dtsy` 音轨，含一个 `udts` 配置、一个主流和一个呈现，`RepresentationType=6`。单个文件须包含初始化段和所需的媒体数据。配置中的 `decoder_profile=3` 表示容器声明，帧的 `dts_profile=9` 表示 C API 的 `OOA_DTS_UHD_XLL`。

- `tracks` 分开列出声明的采样率、波形数和 MP4 样本数。候选轨经首个访问单元的解码和对象绑定后，报告 `codec_supported=true` 和 `probe=first_access_unit`。完整性检查需执行 `inspect`。Profile 2 的 `dtsx` 可显示配置，ACE 音频解码仍待实现。
- 每个 MP4 样本对应一个完整访问单元。读取器检查样本在 `mdat` 内的范围、时长、同步标记和实际帧数据。每个轨道分片在各个 `mdat` 中使用的首帧都须同步。分片之间保留对象平滑历史。`source_byte` 和错误诊断中的 `byte` 使用文件字节位置。
- `decode_time` 采用 `time_base` 的媒体刻度，`start_sample` 与对象更新采用 PCM 样本。媒体时钟须为 44.1 或 48 kHz 基准时钟的整数倍。PCM 采样率可以是基准值或两倍。例如，48 kHz 基准上 1,024 个周期的 96 kHz 音频产生 2,048 帧 PCM。
- 当前媒体时间轴从零开始且连续。支持按时间顺序排列、互不重叠的等速媒体编辑。渲染保留预测和平滑所需的前序帧，补偿双耳延迟后按半开区间导出。空白插入、倒序、重复片段、外部媒体引用、分离的网络分片和多流组合留待后续支持。

## 按区间导出

```sh
printf '48000 12000\n0 4800\n48000 12000\n' > ranges.txt
ooa render film.mp4 --stream 1 --target 5.1.2 --ranges ranges.txt --output excerpts.wav
ooa render input.dtsuhd --target binaural --ranges ranges.txt --interval 24000 --max-checkpoints 128 --output ears.wav
```

每行依次填写起始帧和正整数帧数。起点从零算起，采用正常导出 WAVE 的采样率和编辑后时间轴。输出按文件顺序拼接，可重复、倒序或跨越多个编辑段。上例在 48 kHz 下依次取第 1 秒起的 250 ms、开头 100 ms，再重复第一段。

CLI 先顺序解码并渲染整条音轨，建立[稀疏检查点](../HOST_API.md#dts-uhd-随机访问)。每个请求从相应的源位置之前或恰在该位置的检查点恢复。检查点覆盖对象预测、平滑和静态双耳滤波历史。首次建表的时间随曲长增加，宿主可在顺序播放中同步建表。双耳目标限 48 kHz。用 `ooa capabilities` 的 `dts_uhd_seek` 与 `dts_uhd_binaural_seek` 查询。

`--interval` 以编辑前的 PCM 帧指定检查点间隔，实际位置对齐到 AU 边界。`--max-checkpoints` 包含原点，设为 1 时每次从头开始。JSONL 中的 `range` 记录列出请求、输出位置和第一段的源检查点位置 `checkpoint_frame`。跨编辑段的 `preroll_frames` 与 `bytes_read` 累加各段重放量，均不含首次建表。越界、无效范围和码流错误保留原有输出文件。

## 从码流到场景

1. [`DtsUhdDirectoryProbe`](../../include/ooa/dts_uhd_directory.hpp) 逐帧确定各块边界，验证 FTOC 和显式携带的元数据 CRC。目录中的字节区间借用输入缓冲。取得 `frame_ready` 后，向 [`DtsUhdSceneDecoder::decode`](../../include/ooa/dts_uhd_scene.hpp) 传入该目录、时间轴编号和帧起始样本。
2. [`DtsUhdObjects`](../../include/ooa/dts_uhd_objects.hpp) 读取呈现 0 的单个 `0x01` 元数据块。[表 7-22、7-23](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=92) 中，类型 6 为每条波形指定一个三维声源，类型 7 为一条波形指定多个三维声源。每个声源的场景身份由对象 ID 和对象内的源序号确定。
3. [`decode_dts_uhd_xll`](../../include/ooa/dts_uhd_xll.hpp) 读取 `0x40` 公共头及其后声道集。[表 4-2](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=32) 将 XLL 的块内导航值定义为首条波形的声道索引。`0x41` 含一组，`0x42` 含两组，后者的声道索引跨组连续，NAVI 位于块尾。传入的逻辑块索引可以与传输次序不同。
4. [场景绑定](../../src/dts/uhd_scene.cpp) 按逻辑音频块索引和声道索引匹配解码平面。每条波形绑定一个编码对象，活动的空间点各自生成 `MonoObject`。PCM 保留原始振幅，线性增益由对象状态承载。输出帧拥有平面和运动数据。预测帧要求时间轴编号一致、采样位置连续。发生错误、跳转或切流后，重置目录和场景解码器，从同步帧恢复。

输出属于呈现级整体缩放之前的对象场景。依据 [TS 103 491 §7.5.1](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=73)，呈现级解码器在缺省情况下还需计算整体缩放。OOA 保留每条源的原始 PCM，由通用场景渲染器应用一次对象增益。测试验证该合同，未覆盖呈现级防饱和、厂商渲染或 TS 103 584 全流程等价。

## 单声道多点对象

[TS 103 491 表 7-22](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=94) 规定类型 7 只有一条波形。[表 7-32](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=112) 在每次位置更新时传递点数和每个点的索引。OOA 将同一对象的各个点绑定到同一个 `SignalId`，每个点按 `1 + 256 × object_id + source_index` 获得独立的 `ElementId`。顺序变化时，位置和参数更新标志按源索引继承。不同编码对象同时引用同一波形时返回不支持。

[TS 103 584 §6.5.1](https://www.etsi.org/deliver/etsi_ts/103500_103599/103584/01.01.01_60/ts_103584v010101p.pdf#page=35) 将各点的扬声器增益相加再平滑。点数和身份固定时，各点共享相同的对象增益、波形和 λ。由于平滑是线性运算，OOA 可逐点平滑后累加到各路输出，源 PCM 只保留一份，点数不参与归一化。当前场景在同一对象的连续活动区间内保持点集合与波形映射稳定。

点数编码覆盖 1 至 60。表 7-32 的索引位宽函数缺少边界定义。当前接收 `bit_width(n)` 与 `bit_width(n - 1)` 相等的 54 种点数，索引须为 0 至 n−1 的排列。1、2、4、8、16、32 点以及对象存续中改变点数的情况仍待独立码流验证。这一限制仅适用于类型 7。

## 时钟与采样位置

按照 [TS 103 491 §6.4.6.8–9](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=56) 和 [§7.8.11.21](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=111)，帧目录给出基准时钟、帧长与音频倍频。对象位置和增益每 512 个基准时钟周期可更新一次。绑定时将帧内时间换算为 PCM 样本，绝对样本位置为 `start_sample + tick_offset × (sample_rate / clock_rate)`。每个 XLL 声道集都须与目录声明的音频采样率相符。

| 基准时钟 | 音频采样率 | 两次元数据采样之间的 PCM 样本数 |
| --- | --- | --- |
| 32、44.1、48 kHz | 32、44.1、48 kHz | 512 |
| 32、44.1、48 kHz | 64、88.2、96 kHz | 1,024 |

## 单独读取对象元数据

[`parse(metadata, sync_frame, duration_ticks)`](../../src/dts/uhd_objects.cpp) 接收含块 ID、已由目录剥离校验字的字节区间。传入帧目录的 `frame_duration`，取值为 512 至 4,096 个时钟周期，长度为 512 的整数倍。表 4-2 对 ACE 另有规定，其块内导航值选择 ACE 流集。

| 输出 | 定义 |
| --- | --- |
| `object_id`、`source_index` | 对象 ID 为 0–223，源序号从 0 开始。顺序变化时按身份继承状态 |
| `audio_chunk_index`、`waveform_index` | 逻辑块索引和块内从零开始的波形索引。类型 6 从首声道起按源序号递增，类型 7 共用首声道索引 |
| `active`、`smoothing_code` | 活动标志和可选的 5 位平滑索引。缺省值保留为空，显式 0 代表立即切换 |
| `points` | 各采样点的完整状态，含帧内时钟偏移 `tick_offset`、右正方位角、上正仰角、归一化半径和线性增益 |

[§5.2.3.2](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=39) 和 [§7.8.11.21–28](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=111) 规定参数的首次出现和后续更新。首点携带方位角时直接读取编码。半径、仰角、增益与平滑系数有预设值，参数出现后还需读取更新位。后续采样点继承上一点的值，包括上一帧的末点。角度的基本步长为 1.5°，方位角的 ±109.5° 编码对应 ±110°。增益取 [§5.2.2.1](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=37) 的 Q15 值除以 32,768。

同步帧清空历史。预测帧的对象列表省略已登记的静态对象，缺席的动态 ID 在该列表解析完成后解除登记。全部对象静态时，预测帧可省略整个元数据块，调用方传入空区间。含动态对象的预测帧需提供对象列表。

## 扬声器增益平滑

活动源须在首次声明时给出平滑码。后续帧可以继承或更新。按 [TS 103 491 §5.2.2.7](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=38)，32 个码值对应四位小数的系数。实现用独立拟合式 `round(9999.88 × tanh(0.154755 × code)) / 10000` 还原，舍入后逐项相同。[§7.8.11.23](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=114) 只给出缺省值的名称，缺省时元数据保留空值，绑定活动源返回不支持。

[TS 103 584 §5.2.4](https://www.etsi.org/deliver/etsi_ts/103500_103599/103584/01.01.01_60/ts_103584v010101p.pdf#page=18) 描述逐采样、逐扬声器的指数平滑。OOA 依据图 5 和 TS 103 491 §7.8.11.22.3，将对象振幅乘入目标增益一次。TS 103 584 §6.5.1 的伪码在混合处再次乘入增益，与图示存在差异。采用的公式与状态规则见[物理点对象增益平滑](../rendering.md#物理点对象增益平滑)。

同步帧重新声明元数据，连续播放中相同的活动元素仍沿用渲染历史。恢复已有时间线时使用同一位置的读取器和渲染器副本。重置两端会从零开始建立平滑与滤波历史。非零系数由 [C ABI 1.9](../HOST_API.md#物理点对象增益平滑) 和 Python 元素字段 `gain_smoothing` 交付。两个检查工具只在值非零时输出该字段。

## 验证范围

- [随机访问测试](../../tests/dts_seek_cli.py) 按顺序导出结果逐字节核对裸流、普通与分片 MP4 的范围请求，包括预测帧、跨编辑段、双耳延迟、尾端和重复请求。
- [MP4 文件测试](../../tests/dts_mp4_cli.py) 对比普通与分片文件和对应裸流的渲染结果，覆盖 44.1、48、88.2、96 kHz、交织选轨、分片同步、跨时钟编辑、双耳尾音与中途失败时的文件保留。样本来自自写码流，商业编码器互通需要独立验证。
- [元数据测试](../../tests/dts_uhd_objects_tests.cpp) 覆盖同一对象的多个源、逆序更新、静态继承、动态再登记、增益与角度量化、扩展字段跳过及残缺输入。
- [合成码流](../../tests/fixtures/dts_uhd_object_stream.hpp) 将两条不同的双极性信号编码进逻辑块 3。对象 7 指向声道 1，对象 11 指向声道 0。[集成测试](../../tests/dts_uhd_integration_tests.cpp) 对照六种采样率的逐样本 PCM、对象身份、增益、帧内换位和跨帧移动，另核对 96 kHz、8,192 样本帧的最后一次更新。[文件工具测试](../../tests/dts_cli.py) 在完整构建中检查九种扬声器布局的前方声像，在 5.1 检查移向环绕，在 5.1.2 和 7.1.2 检查移向顶侧。双耳测试把同一组参考波形写入 ADM，使用相同的虚拟扬声器与两种 OAR 滤波器，补偿 255 样本延迟后比较 PCM。
- 类型 6 的波形数量按表 7-22 读取，编码值加一，表 7-32 按该数量提取逐源位置。[§7.8.11.17](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=104) 的字段出现条件与表 7-22 有出入。单波形和多波形均按两张语法表制样验证。
- 场景路径限定单位半径的活动源。测试将全部 32 个平滑码写入合成同步帧，核对解码系数及 5.1 逐样本输出；另以预测帧核对对象重排、立即切换与非零平滑的互换。完整 DTS 点声源渲染器、商业编码器互通与硬件输出需另行验证。
- [混合码流](../../tests/fixtures/dts_uhd_multipoint.hpp) 含一个三点共用波形的对象和一个独立中置对象。测试核对两条源波形、四个元素、点与对象的两级重排、位置继承、从前方转到环绕时的中置叠加和 5.1 全部样本。重复或越界的索引、截断的更新字段在元数据阶段返回错误。
- 对象组、跨对象共用波形、渲染例外、扩展渲染参数、交互、分布式静态元数据和对象响度超出当前范围。显式呈现增益的起始 dB 值在 [表 7-5 和 §7.5.2.2](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=73) 中有差异，当前仅接收省略四组呈现增益的码流。
