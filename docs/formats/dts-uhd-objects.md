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

## 从码流到场景

1. [`DtsUhdDirectoryProbe`](../../include/ooa/dts_uhd_directory.hpp) 逐帧确定各块边界，验证 FTOC 和显式携带的元数据 CRC。目录中的字节区间借用输入缓冲。取得 `frame_ready` 后，向 [`DtsUhdSceneDecoder::decode`](../../include/ooa/dts_uhd_scene.hpp) 传入该目录、时间轴编号和帧起始样本。
2. [`DtsUhdObjects`](../../include/ooa/dts_uhd_objects.hpp) 读取呈现 0 的单个 `0x01` 元数据块。[表 7-22、7-23](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=92) 的类型 6 为每条波形指定一个三维声源。每个声源的场景身份由对象 ID 和对象内的源序号确定。
3. [`decode_dts_uhd_xll`](../../include/ooa/dts_uhd_xll.hpp) 读取 `0x40` 公共头及其后声道集。[表 4-2](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=32) 将 XLL 的块内导航值定义为首条波形的声道索引。`0x41` 含一组，`0x42` 含两组，后者的声道索引跨组连续，NAVI 位于块尾。传入的逻辑块索引可以与传输次序不同。
4. [场景绑定](../../src/dts/uhd_scene.cpp) 按逻辑音频块索引和声道索引匹配解码平面。每条波形由一个源引用，活动源生成 `MonoObject`。PCM 保留原始振幅，线性增益由对象状态承载。输出帧拥有平面和运动数据。预测帧要求时间轴编号一致、采样位置连续。发生错误、跳转或切流后，重置目录和场景解码器，从同步帧恢复。

输出属于呈现级整体缩放之前的对象场景。依据 [TS 103 491 §7.5.1](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=73)，呈现级解码器在缺省情况下还需计算整体缩放。OOA 保留每条源的原始 PCM，由通用场景渲染器应用一次对象增益。测试验证该合同，未覆盖呈现级防饱和、厂商渲染或 TS 103 584 全流程等价。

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
| `audio_chunk_index`、`waveform_index` | 逻辑块索引、块内从零开始的首声道索引加源序号。实际声道范围在匹配解码平面时核实 |
| `active`、`smoothing_code` | 活动标志和可选的 5 位平滑索引。缺省值保留为空，显式 0 代表立即切换 |
| `points` | 各采样点的完整状态，含帧内时钟偏移 `tick_offset`、右正方位角、上正仰角、归一化半径和线性增益 |

[§5.2.3.2](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=39) 和 [§7.8.11.21–28](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=111) 规定参数的首次出现和后续更新。首点携带方位角时直接读取编码。半径、仰角、增益与平滑系数有预设值，参数出现后还需读取更新位。后续采样点继承上一点的值，包括上一帧的末点。角度的基本步长为 1.5°，方位角的 ±109.5° 编码对应 ±110°。增益取 [§5.2.2.1](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=37) 的 Q15 值除以 32,768。

同步帧清空历史。预测帧的对象列表省略已登记的静态对象，缺席的动态 ID 在该列表解析完成后解除登记。全部对象静态时，预测帧可省略整个元数据块，调用方传入空区间。含动态对象的预测帧需提供对象列表。

## 验证范围

- [元数据测试](../../tests/dts_uhd_objects_tests.cpp) 覆盖同一对象的多个源、逆序更新、静态继承、动态再登记、增益与角度量化、扩展字段跳过及残缺输入。
- [合成码流](../../tests/fixtures/dts_uhd_object_stream.hpp) 将两条不同的双极性信号编码进逻辑块 3。对象 7 指向声道 1，对象 11 指向声道 0。[集成测试](../../tests/dts_uhd_integration_tests.cpp) 对照六种采样率的逐样本 PCM、对象身份、增益、帧内换位和跨帧移动，另核对 96 kHz、8,192 样本帧的最后一次更新。[文件工具测试](../../tests/dts_cli.py) 在完整构建中检查九种扬声器布局的前方声像，在 5.1 检查移向环绕，在 5.1.2 和 7.1.2 检查移向顶侧。双耳测试把同一组参考波形写入 ADM，使用相同的虚拟扬声器与两种 OAR 滤波器，补偿 255 样本延迟后比较 PCM。
- 类型 6 的波形数量按表 7-22 读取，编码值加一，表 7-32 按该数量提取逐源位置。[§7.8.11.17](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=104) 的字段出现条件与表 7-22 有出入。单波形和多波形均按两张语法表制样验证。
- 场景路径限定单位半径、显式零平滑的活动源。位置在采样点立即更新。[ETSI TS 103 584 §5.2.4](https://www.etsi.org/deliver/etsi_ts/103500_103599/103584/01.01.01_60/ts_103584v010101p.pdf#page=18) 定义的非零平滑需要逐扬声器保留前一增益。完整 DTS 点声源渲染器、商业编码器互通与硬件输出需另行验证。
- 对象组、多源共用波形、渲染例外、扩展渲染参数、交互、分布式静态元数据和对象响度超出当前范围。显式呈现增益的起始 dB 值在 [表 7-5 和 §7.5.2.2](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=73) 中有差异，当前仅接收省略四组呈现增益的码流。
