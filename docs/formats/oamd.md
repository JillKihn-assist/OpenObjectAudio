# OAMD 原生元数据与信号合同

文档版本：0.1 · 规范基线：ETSI TS 103 420 V1.2.1、TS 102 366 V1.4.1。

`OamdDecoder` 接收一个已定界的 EMDF payload，返回拥有型 OAMD v0 帧。原生帧保留节目组成、对象槽位、属性来源、更新时间、坐标、trim、扩展元素及原始比特。语法解析、PCM 身份绑定和目标布局渲染分别验收。[TS 103 420](https://www.etsi.org/deliver/etsi_ts/103400_103499/103420/01.02.01_60/ts_103420v010201p.pdf) · [TS 102 366](https://www.etsi.org/deliver/etsi_ts/102300_102399/102366/01.04.01_60/ts_102366v010401p.pdf)

## 1. 数据与生命周期

| 数据 | 语义 |
| --- | --- |
| `OamdProgram` | 总对象数、bed instance、ISF、dynamic ordinal、LFE 与原始分配掩码 |
| `OamdObjects` | 同一对象元素的 sample offset、更新块、全部槽位的属性和活跃状态 |
| `OamdValue<T>` | 数值及其来源：显式传输、默认、前一对象、前一更新或缺少前驱 |
| `OamdTrim` | warp、目标布局 trim、对象级覆盖 |
| `OamdExtension` | divergence 与位置精度细分，关联到对应对象元素 |
| `OamdElement` | 元素 ID、alternate ID、长度、转码 discard 标志、原始比特范围 |
| `OamdFrame::payload` | 从原载荷首位重新打包的独立存储；全部 `OamdSlice` 在该存储中寻址 |

输入 `BitRange` 可从任意位开始。失败报告相对于 payload 的位置，并保留上一成功帧的解码历史。seek、节目断点和适用序列缺失由宿主调用 `reset()`。已返回帧的生命周期独立于解码器和源缓冲。

`active` 与 slot 身份分别保存。停用对象保留其槽位；后续对象的编号保持稳定。缺少前驱时，依赖前驱的属性保留不可用状态。解析器保留用于后续求值的标准精度位置、差分操作数、同块前一对象增益引用以及当前细分量。完整位置的细分关联有歧义时，已知的粗位置和距离仍可独立保留。扩展位置细分按本次更新读取，当前未传的细分分量归零，粗精度位置可依规范复用。

### JOC 序号与检查模式

[会话检查](../../src/decoder_session.cpp)分别报告 JOC 参数和 OAMD 属性。连续两帧均有唯一配对时，JOC 序号连续且配置、对象数保持一致，OAMD 可以引用上一更新。序号从 1023 回到 1 属于连续播放。归零、跳号或重新进入配对状态时，当前帧从空的属性历史开始。此时首次引用前驱的字段标记为 `missing_predecessor`。

单独的 OAMD 载荷仍可在连续检查时复用属性。另一组的 JOC 序号只参与其自身的参数检查。[会话测试](../../tests/decoder_session_tests.cpp)用相同的动态槽位和发散属性核对连续、断点、跨组及损坏后的恢复。

## 2. 位序与节目槽位

实现保存 `raw = read_msb(W)`。新版表格的位数组 index 自物理左端起，对应 `array[i] = (raw >> (W - 1 - i)) & 1`。这一解释结合 TS 102 366 的位字段记法、TS 103 420 V1.1.1 的整数掩码和实际编码器字段验证。

| 字段 | 解释与依据 |
| --- | --- |
| `content_description` | 物理 `0001` 表示 bed；V1.2.1 Table 11a 的数组 index 3 对应数值 bit 0 |
| basic 属性选择 | gain 位对应物理 `01`，见 Table 30 及旧版同字段 |
| 标准 bed | 按数值 bit 0 起展开，配对组内依表中从左到右；V1.2.1 §5.6.1.1.4 使用的是 “bit 0”，Table 12 的行从 index 9 向 0 排列 |
| 非标准 bed | 按旧版共同声道顺序解释原始掩码；新版 §5.6.1.1.5 的 “index 0” 表述存在歧义，多标签结果携带 `unverified_nonstandard_order` |
| mixed render | 采用 V1.2.1 Table 31：物理 `0001` position、`0010` zone、`0100` size、`1000` screen。该表与 V1.1.1 一致；V1.2.1 §5.5.11 的数组下标顺序相反 |
| custom trim | 九组配置。S420 语法仅给 `NUM_TRIM_CONFIGS` 名称；同族 TS 103 190-2 §6.3.9.10.4 与 TS 103 448 Table 7 给出九组，并有实际载荷边界验证 |

标准 bed 的选中组依次为 L/R、C、LFE、Ls/Rs、Lb/Rb、Tfl/Tfr、Tsl/Tsr、Tbl/Tbr、Lw/Rw、LFE2。节目槽位按 bed instance、ISF、dynamic 的类别顺序组成。每个 bed instance 保持独立身份；ISF 保留 format 与 M/U/L/Z 分量标识。dynamic-only 的可选 LFE 占首槽，其余槽保持 dynamic ordinal。[TS 103 420 V1.1.1](https://www.etsi.org/deliver/etsi_ts/103400_103499/103420/01.01.01_60/ts_103420v010101p.pdf) · [TS 103 190-2 V1.2.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.02.01_60/ts_10319002v010201p.pdf) · [TS 103 448 V1.1.1](https://www.etsi.org/deliver/etsi_ts/103400_103499/103448/01.01.01_60/ts_103448v010101p.pdf)

alternate object ID 0 是默认数据集，1–15 在固定版本 Table 27 中保留。原生解析保留其元素边界和原始数据。discard 标志表达转码意图；完整场景的准入另外检查必需属性的可解释性。

## 3. JOC 行与原生槽位

JOC 的每个输出行是一条重构 essence。基础解码的 LFE 独立旁路。绑定器使用以下来源身份：

- `JocRow(j)`：按矩阵行索引取信号。
- `BaseLfe`：按基础声道身份取旁路信号。
- `OamdSlot`：按节目结构取 bed、ISF 或 dynamic 槽位。

对于全部非 LFE 槽位由 JOC 重构、且旁路来源完整的呈现，遍历原生 slot，LFE 消费对应旁路，其余依次消费 JOC 行。dynamic-only 无 LFE 时是 `slot[j] ← row[j]`；带单 LFE 时是 `slot[0] ← BaseLfe`、`slot[j+1] ← row[j]`。一般 bed 的 LFE 在该 bed 自身的位置消费旁路。

跨载荷的同序关联是由 S420 §§4.3–4.4 的对应接口、§6.4.2/§6.6.6 的逐对象输出、类别顺序和 LFE 旁路组成的联合推导。独立标准 bed 逐声道激励提供了行序证据。槽位数、PCM plane 数、原作者输入轨数分别记录；绑定检查每种来源是否准确用尽，并保持 inactive 槽位的索引。

绑定单位还包括呈现、载体 owner、关联组和适用样本区间。S420 §8.2 要求每个 codec frame 的同一容器承载相应 OAMD/JOC。候选重复或时间锚点冲突需要明确诊断。来自实际容器的 wrapper 字段与 Table 56 的差异单独记录。

## 4. 媒体时间、滤波时间与增益

设承载 syncframe 的媒体首样本为 `F`，EMDF 的显式 sample offset 为 `e`，则原生更新的起点为：

```text
event = F + e + sample_offset + 32 × block_offset_factor
ramp_end = event + ramp_duration
```

没有显式 offset 的帧首 profile 取 `e=0`。`payload_frame_aligned=false` 表示放宽帧对齐要求，本身没有数值时移。将此类载荷锚定到 owner 首样本属于该 profile 的时间选择。skip field 所在音频 block 提供比特来源位置，媒体原点仍取适用 syncframe。

原生更新可能越过当前 1536 样本帧。最大原生起点偏移为 `31 + 32×63 = 2047`；保存完整时间，按半开区间安排后续事件。ramp 从 event 开始，终点达到本次属性值；零长 ramp 在 event 生效。首帧缺少所需前驱值时，保留其可用性状态。

`JocSignalDecoder` 的输出携带实际 profile 与 `timing`。未移相路径的延迟/尾部为 577/1152 样本；48 kHz `ooa_phase_48k_v1` 为 1217/2432。物理样本 t 的输出标为 `t−delay_samples`，LFE 使用同一延迟和媒体轴。元数据继续使用原始媒体时间。EOF 保持最后编码矩阵端点并排空该 profile 的全部历史；真实下一帧缺少 side info 具有独立语义。[相位与时钟合同](../algorithms/joc-phase.md)

OAMD `object_gain` 在 renderer 或声明烘焙的导出器施加一次，幅值为 `10^(dB/20)`。JOC clip gain、基础解码的 dialnorm/DRC 与对象属性增益分别记录。

`JocSignalDecoder` 对可执行 profile 的非 LFE 输入在 QMF 分析前恢复 clip gain，对对象分支的 LFE 旁路在对齐延迟前应用相同幅度。基础声道呈现的 PCM 保持原幅度。默认使用 `encoded_downmix`，可通过 `JocSignalOptions::clip_gain_interpretation` 显式选择 ETSI 印刷公式 `etsi_103420`。连续帧的增益变化采用 256 样本线性过渡。[增益合同](eac3-joc.md#对象分支的-clip-gain)

## 5. 坐标与渲染边界

OAMD room 坐标 x 向右、y 向后、z 向上。标准坐标、可选距离因子、screen/depth factor、snap、zones、size、divergence 与 trim 保留原生表达。屏幕锚点依赖目标 screen/room；speaker 与 ISF 分量具有各自的引用语义。源参考、原生对象属性和目标安装几何分别保存。

S420 Annex B 为资料性 ADM 转换。Table B.3/B.5 的印刷裁剪式 `min(0,max(1,x))` 对有限输入恒为零，当前库保留原生坐标。后续转换采用具名、范围明确的规则，并以左右、前后、上下、室中心、室外距离与屏幕变化向量验证。

当前已知场景 renderer 消费 `SceneFrame` 的物理点对象、ADM polar 点对象和显式 DirectSpeakers。OAMD 完整属性的准入与执行独立于原生解析；绑定正确的音频仍需对应 renderer 完整消费其必需属性。

## 6. 验证范围

自写比特向量覆盖位边界、默认与继承、更新时序、unknown 元素范围、trim/扩展、失败后的状态与 reset。实际载荷涵盖 Apple 动态节目及独立作者公开的 DEE 合成 bed 素材。独立逐输入时隙测量确认标准 bed 顺序，包括 9.1.6 的 Lw/Rw 位于最后两行。该测量辨别声道对应，完整 config3/4 相位处理有单独的数值准入门槛。[Apple 官方素材入口](https://developer.apple.com/streaming/examples/advanced-stream-dv-atmos.html) · [固定合成素材及生成信息](https://github.com/iainchesworthlabs/iclforge/tree/5b4d9cd23663458b4d3b84d1666383eca310c957/testdata/object-fixture)

合成数值向量覆盖两种 clip gain 解释、连续帧过渡与 LFE 对齐，真实单位增益流用于兼容性回归。真实非单位增益节目仍待在本机使用配对的厂商 RAW 对象 PCM 逐路比对。

多标签非标准 bed、mixed-render 分支的真实编码器互操作、缺矩阵语义和全部目标渲染属性分别记录剩余覆盖。最终支持声明依据 [VALIDATION.md](../VALIDATION.md) 中语法、信号、绑定、渲染与运行时各阶段证据。
