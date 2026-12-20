# AC-4 动态点对象与采样时序

[C 宿主](../HOST_API.md#ac-4-的-c-接口)根据编码方式选择读取器。绑定入口的输出块须覆盖 `object_updates`。每个块同时交付增益处理前的对象 PCM 和本块发生的属性更新。宿主负责应用增益、平滑和空间渲染。

| 输入 | 最低 ABI | 能力查询 | 创建读取器时的 `required_flags` |
| --- | --- | --- | --- |
| [直接编码动态对象](ac4.md#直接编码的动态对象) | 1.64 | `OOA_CAP_AC4_OAMD` | `OOA_AC4_DIRECT_OBJECTS \| OOA_AC4_BIND_OAMD` |
| [直接对象 QMF](ac4.md#直接对象的-qmf-时钟) | 1.75 | `OOA_CAP_AC4_DIRECT_QMF` | `OOA_AC4_DIRECT_OBJECTS \| OOA_AC4_DIRECT_QMF \| OOA_AC4_BIND_OAMD` |
| [静态 5.0 下混的 A-JOC 干声重构](ac4-ajoc.md) | 1.65 | `OOA_CAP_AC4_AJOC_OBJECTS` | `OOA_AC4_AJOC_OBJECTS` |
| [静态 5.0 或 5.1 的 A-JOC 干湿声重构](ac4-ajoc.md) | 1.66 | `OOA_CAP_AC4_AJOC_WET` | `OOA_AC4_AJOC_WET` |
| [自适应下混重构](ac4-ajoc.md#自适应下混) | 1.72 | `OOA_CAP_AC4_AJOC_ADAPTIVE` | `OOA_AC4_AJOC_ADAPTIVE` |
| [自适应 Core](ac4-ajoc.md#自适应-core) | 1.73 | `OOA_CAP_AC4_AJOC_ADAPTIVE_CORE` | `OOA_AC4_AJOC_ADAPTIVE_CORE`，四路以上全频输入另加 `OOA_AC4_AJOC_QIN_ORDER` |

## 信号与时刻

按 [ETSI TS 103 190-2 V1.3.1 表 7](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=44)，单组、单个本地音频子流的动态属性有两种来源。

- 直接编码从同组的 `oamd_substream` 取得时序和 `oamd_dyndata_multi`。对象数量为 1、2、3 或 5。独立性由 `b_oamd_ndot` 指定。
- 自适应 Core 直接交付下混段的时间与属性，按下混信号序号绑定。
- A-JOC Full 从音频子流的上混部分取得 `oamd_dyndata_single`。上混可显式传送时序，自适应下混还可提供同一帧的时间表，位置和增益预测各自独立。全频对象数量为 1–17，受 [兼容级别](ac4-ajoc.md#码流选择与身份)限制。独立性由 `b_audio_ndot` 指定。音频和更新按 [QMF 时钟](ac4-ajoc.md#qmf-时钟与边界)一同交付。

按 [§§6.3.9.4–5](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=188)，属性顺序与对象信号顺序一致。直接编码采用[立体声与多声道处理后的输出次序](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=173)，A-JOC Full 全频对象采用重构矩阵行序。有独立 LFE 时，`channel_mode=OOA_AC4_OBJECT_SIGNALS_LFE_FIRST`，第 0 路为 LFE，全频对象从第 1 路开始。LFE 参与活动状态、增益、优先级和时序更新，位置仅适用于全频对象。`signal_index` 从 0 开始，指向 `pcm[t * channels + signal_index]`，其中 `t` 是块内采样点序号。对象编号只在当前流中标识信号，扬声器布局由渲染端选择。

码流依次存储每个对象的全部更新。[解析器](../../src/ac4/oamd.cpp)按更新时刻排序，同一时刻按 `signal_index` 递增。若本帧有 `n` 个更新时刻，`object_update_count = n × channels`，每个对象每次都给出完整的属性值。

按 [§5.9 图 10](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=98) 和 [§6.3.9.3 表 92–95](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=185) 换算时序。

- `sample_offset` 是共同偏移加 `32 × block_offset_factor`，绝对时刻为 `start_sample + sample_offset`。块内时刻严格递增且小于 `frames`。重采样使用[输出采样点数](ac4.md#每帧的基础采样点数)。例如 29.97 fps 时，偏移 1601 只落在长 1602 点的帧内。
- `ramp_samples` 给出过渡长度，可跨帧。例如，共同偏移为 24，偏移因子依次为 0 和 3，两次更新分别始于第 24 和 120 点。第一次更新携带的 512 点过渡仍按原值交付。
- 每条更新从标定时刻起生效。全局 I 帧要求至少一次更新。其他帧可以显式给出零次更新，此时宿主收到空数组并继续保存前值。对应子流的独立标志控制首个更新块能否引用前一个块的属性。

连续解码时，帧首到本帧第一次更新之前沿用上次状态。起播、重置和序号 0 的拼接点要求全局 I 帧和独立的 OAMD。若第一条更新晚于该段起点，之前的 PCM 缺少已知位置。需要从任意采样点恢复属性时，应从同一段更早的独立帧预卷，保留更新历史，只丢弃预卷 PCM。

## 增益与坐标

| 属性 | 换算和方向 |
| --- | --- |
| `active` | 来自对象活动标志。非活动时增益和优先级为 0，位置为 (0.5, 0.5, 0)。活动对象也能显式给出静音增益。 |
| `gain` | 线性幅度。默认 1，静音为 0。显式六位码值 `v` 的分贝值为 `15 − v`（0–14）或 `14 − v`（15–63），幅度为 `10^(dB/20)`。 |
| `priority` | 默认 1，显式五位码值除以 31。 |
| `x`、`y` | 左壁到右壁、前壁到后壁，范围均为 [0, 1]。六位码值封顶到 62 后除以 62。 |
| `z` | 地板 −1，屏幕中心高度 0，天花板 1。符号位 1 为正、0 为负，幅度为四位码值除以 15。 |

按 [§6.3.9.6–8](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=188)，基础属性和空间属性可分别复用同一对象的上次状态。增益码 `11` 则引用同一时刻前一个对象的增益，首对象缺少引用来源时报告错误。位置差分使用三位补码，范围为 −4 到 3。每轴在上一标准精度格点上加差分并按该轴范围限幅。屏幕中心对应 (0.5, 0, 0)。

## 支持边界与验证

当前支持显式时序、默认房间点对象、标准精度位置及完整或部分复用。对象从非活动状态重新激活时，需要重新指定区域，因为[表 99](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=189)的非活动默认值关闭了高度输出。

[V1.3.1 表 103](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=193)的 `group_zone_flag[]` 按发送顺序从 0 编号。三位依次表示吸附、关闭高度、附带区域码，与 [V1.2.1 表 137](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.02.01_60/ts_10319002v010201p.pdf#page=185)的整数掩码一致。`001` 后跟区域码 `000` 表示显式给出全区域。

省略时序、附加公共或逐对象数据、扩展精度、区域约束、吸附、宽度、屏幕锚定、距离和发散控制超出当前范围。绑定时返回 `OOA_UNSUPPORTED`。属性截断、时刻冲突和引用缺失由 `OOA_STAGE_OAMD` 报告损坏。独立 OAMD 子流末尾仅允许字节对齐，内嵌 OAMD 之后允许音频元素填充。单独选择 `OOA_AC4_DIRECT_OBJECTS` 只读取直接编码对象信号。

[位流向量](../../tests/ac4_oamd_tests.cpp)覆盖跨对象增益、时间复用、三轴差分、边界时刻和截断。[直接对象](../../tests/ac4_objects_host.py)与 [A-JOC 宿主测试](../../tests/ac4_ajoc_host.py)用自写 AC-4 帧核对 PCM、更新次序、预读和排空。[点对象渲染](ac4-scene.md)由独立的工作线程入口处理。商业编码器参考另行验证。
