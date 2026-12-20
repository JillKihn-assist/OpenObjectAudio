# AC-4 A-JOC 静态下混与对象重构

`ooa_streams` 可导出静态下混或重构后的对象信号。核心下混保留 5.0 或 5.1 的扬声器身份。对象解码按信号序号交付 PCM 和对应的对象属性。文件输出为对象增益、响度和对白增强处理前的交错 float32 小端 PCM。

```sh
ooa_streams decode ac4-ajoc-core input.ac4 bed.f32le
ooa_streams decode ac4-ajoc-objects input.ac4 objects.f32le
ooa_streams decode ac4-ajoc-wet input.ac4 objects.f32le
ooa_streams decode ac4-ajoc-wet input.mp4 objects.f32le --coded-stream 1 --timeline movie
```

| 项目 | 核心下混 | 纯干声重构 | 干湿声重构 |
| --- | --- | --- | --- |
| 文件工具 `profile` | `ac4_ajoc_core_asf` | `ac4_ajoc_dry_objects` | `ac4_ajoc_wet_objects` |
| 文件工具 `stage` | `imdct` 或 `resampled_imdct` | `ajoc_dry_qmf` | `ajoc_wet_qmf` |
| [C 接口](../HOST_API.md)能力查询 | `OOA_CAP_AC4_AJOC_CORE` | `OOA_CAP_AC4_AJOC_OBJECTS` | `OOA_CAP_AC4_AJOC_WET` |
| `required_flags`，单独使用 | `OOA_AC4_AJOC_CORE` | `OOA_AC4_AJOC_OBJECTS` | `OOA_AC4_AJOC_WET` |
| [Python 读取器](../PYTHON.md) | `ac4_reader(ajoc="core")` | `ac4_reader(ajoc="objects")` | `ac4_reader(ajoc="wet")` |
| 静态 SIMPLE/ASF 输入 | 5.0、5.1 | 5.0 | 5.0、5.1 |
| 去相关器数量 | 跳过上混数据 | 0 | 0–7 |
| 输出顺序 | L、R、C、Ls、Rs，5.1 追加 LFE | 动态对象 | 可选 LFE 在前，随后为动态对象 |

核心下混在帧率索引 0–12 时以 48 kHz 输出，预读 1 个访问单元。索引 13 支持 44.1 或 48 kHz，核心下混直接交付。两种对象入口均要求索引 13，每路每帧 2,048 个采样，预读 1 个访问单元。

[构建核心下混](../SDK_BUILD.md)需要 AC-4 ASF 码表和 KISS FFT。两个对象入口另需同一份 A-JOC 表，包含 QMF 窗、去相关滤波器系数和干湿声 Huffman 码表。

## 码流选择与身份

[目录](ac4.md#声道与对象声明)要求码流版本 2、一个已启用的版本 1 呈现、一个本地全速子流组和一个音频子流，`b_alternative=0`、`b_ajoc=1`、`b_static_dmx=1`。根据 [Part 2 §6.2.3.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=127)，静态下混使用 `audio_data_chan`。自适应下混使用 `var_channel_element`，即使同样包含 5 路全频信号也属于另一种编码。§5.7.2.1 的输入轮换适用于后者。

文件摘要中的 `ajoc_downmix_count` 和 `object_count` 分别是目录声明的核心下混数和完整对象数，都计入显式 LFE。实际导出的信号数以 `channels` 为准。只有对象导出提供 `objects`。例如 5.1 下混重构出 3 路动态对象和 1 路 LFE，核心和对象命令均报告 `ajoc_downmix_count=6`、`object_count=4`，分别导出 6 路和 4 路。宿主端核心下混的 `channel_mode` 为 3 或 4，对象数为零。

`ac4-ajoc-objects` 只接收纯干声 5.0 码流。`ac4-ajoc-wet` 支持干湿声重构，也可读取纯干声码流。对应的 C 接口从 ABI 1.66 起提供。`profile` 和 `stage` 表示所选解码路径。干湿声入口另报 `max_decorrelators`，表示所有输入帧声明的最大去相关器数量。该值为 0 表示纯干声，非零时湿声的实际贡献取决于启用标志、矩阵增益和输入信号。

[Part 2 表 55](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=157) 的兼容级别 1、2 允许最多 15 个全频重构对象，级别 3 允许 17 个，级别 7 解除级别限制。对象解码器接收 1–17 个全频对象，干湿声入口可另带 1 路 LFE。一条流的采样率、帧率、下混布局和完整对象数固定。第一帧和序号为 0 的拼接帧须为全局独立帧。

## 核心下混

[频谱解码](../../src/ac4/asf.cpp)按 5.X 声道元素处理 LFE、编组、M/S、SAP 和各轨变换，逐轨完成重叠相加。核心入口检查 A-JOC 控制头和必需字段的最短长度，按 `audio_size` 定位随后的音频元数据。上混数据的 Huffman 码字、差分预测与内嵌 OAMD 由对象入口检验。核心解码成功只证明下混路径。

[呈现元数据](../../src/ac4/asf_metadata.cpp)按 [Part 2 §§6.2.9、6.3.3.1.28](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=150) 使用 `pres_ch_mode=-1`，`pres_ch_mode_core=3` 或 `4`。解析时分别读取可选的立体声混合系数、对象响度校正和核心校正。对白响度和 DRC 来自呈现子流，`dialogue_present` 对应音频子流的 `b_de_data_present`。文件和宿主均保留处理前的电平。

## 干声矩阵和内嵌 OAMD

[矩阵解码](../../src/ac4/ajoc_matrix.cpp)对每个 QMF 时隙、每个子带计算五路全频复数输入与当前干声矩阵行的乘积之和。对象行按码流顺序保留，非活动行的目标系数为零。稀疏模式中省略的输入列也以零为目标。

- [Part 2 §§5.7.3.1–3](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=81) 将 64 个子带映射至 1、3、5、7、9、12、15 或 23 个参数带。干声粗、细量化分别有 51 和 101 级，湿声分别有 21 和 41 级。频率差分按相应级数取模，时间差分以上一目标值为预测量，要求量化精度和频带划分一致。独立音频子流重置预测状态。
- 依据 Part 2 §6.2.5.3 的 `b_dfonly` 条件，`ajoc_b_nodt` 仅在第一个参数点省略 `diff_type`。存在第二点时仍须读取该位。干声与湿声各自保存差分历史。
- 每帧可传 0、1 或 2 个参数点。零点帧沿用上次曲线及对应的对象活动状态。OOA 按 [§6.3.6.4.2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=176) 文字定义，将 `start_pos` 计为第一步。长度为 `L` 时，第 `k` 个参与时隙的进度为 `k/L`，其中 `k=1…L`。新的参数点从前一槽实际值重新起算。该约定明确了伪码 17 中先输出再修改增量所产生的首槽歧义。
- [解码器](../../src/ac4/asf_decoder.cpp)继续读取 `ajoc_dmx_de_data`，按表 82 定界对白系数，再按 `b_umx_timing=1` 解析 `oamd_timing_data` 和 `oamd_dyndata_single`。支持 `b_dyn_objects_only=1` 的动态点对象，位置、增益、优先级、差分和复用沿用 [AC-4 OAMD](ac4-oamd.md) 的逐对象规则。属性独立性取自音频子流的 `b_audio_ndot`。每次更新的 `sample_offset` 等于起始偏移加 32 倍的 `block_offset_factor`。

宿主按 `object_updates` 获取活动状态、增益和位置等属性，文件导出只写 PCM。对象重构的范围限于静态下混、内嵌 OAMD 和动态全频对象，可选独立 LFE。自适应下混、床或 ISF 分配、独立 OAMD 子流和 OAMD 扩展均在此范围之外。A-SPX、响度与对白增益处理、商业编码器对照另行验证。

## 湿声矩阵与去相关

[Part 2 §§5.7.3.5–6](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=88) 中，设五路全频输入为 `x`，干声矩阵为 `A`，湿声矩阵为 `W`。OOA 采用伪码 18 的顺序，先计算每个参数点的目标矩阵，再从前一时隙的实际值向目标插值。

1. 在每个参数点按各对象自己的分带展开到 64 个 QMF 子带。逐子带计算去相关输入矩阵 `D = |W|ᵀ A`，其中 `|W|` 为各元素的绝对值。
2. 分别插值 `A`、`W` 和 `D`。每个启用的去相关器处理 `D x` 的对应一路，产生经瞬态衰减后的湿声信号 `y`。
3. 每个对象的合成输入取 `A x + W y` 的对应行。湿声系数在输出求和时保留符号。

[去相关器](../../src/ac4/ajoc_decorr.cpp)按去相关器在码流中的索引循环选择 D0、D2、D1，分别保留滤波和能量历史。[Part 1 表 197–201 和伪码 111–114](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=233) 将 0–6、7–22、23–63 号子带分别延迟 7、10、12 个时隙，再通过 7、4、2 阶全通滤波器。每个时隙按固定的 15 个参数带统计去相关器输入能量，用衰减峰值与平滑能量计算增益，作用于滤波器输出。伪码 112 中的 `prev` 取前一个 QMF 时隙的状态，跨访问单元连续传递。这些延迟只作用于湿声分量，交付时钟沿用同一套 QMF 裁剪规则。

从段首到下一次拼接，去相关器数量和启用掩码固定。[Part 2 §6.2.5](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=131) 的稀疏模式只为启用的去相关器传输列掩码。稠密模式传输全部列。掩码固定和禁用列解码为零增益是 OOA 当前的接收条件。

## LFE 信号顺序

仅含全频对象时，`channel_mode` 为 `OOA_AC4_OBJECT_SIGNALS`。带 LFE 的对象输出使用 `OOA_AC4_OBJECT_SIGNALS_LFE_FIRST`，文件摘要提供 `lfe_signal_index=0`。依据 [Part 2 §5.7.2 和伪码 15](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=80)，LFE 经过同样的 QMF 分析与合成，以单位增益旁通矩阵和去相关器。伪码 15 按上混分配中的 L、R、C 床声道数量确定 LFE 序号。纯动态对象分配下这个数量为 0，LFE 占据第 0 路，动态对象从第 1 路开始。

[Part 2 §6.2.3.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=127) 的上混矩阵和对白增强参数只计全频信号。内嵌 OAMD 则包含 LFE 的活动状态、增益与优先级。宿主按时间应用该路的活动状态和增益并送往 LFE 输出，坐标只用于动态对象。

## QMF 时钟与边界

[QMF 处理](../../src/ac4/ajoc_qmf.cpp)采用 [Part 1 表 188 和 §§5.7.1–4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=192) 的 352 点 PCM 延迟、6 个历史时隙和一帧控制延迟。每槽 64 点。首个矩阵时隙的分析输入从原始 IMDCT 序列的第 `2048 − 352 − 6 × 64 = 1312` 点开始，之前的输入用于预热分析滤波器。

OOA 将每个对象块的时钟原点放在对应 IMDCT 帧的半帧位置。恒定全带矩阵下，分析与合成滤波器组的冲激峰值合计延后 577 点。合成后裁去 `352 + 6 × 64 + 577 − 1024 = 289` 点。每次多处理 5 个时隙，31 个剩余采样点保留给下一块。核心下混按原始 IMDCT 时钟交付，比较两种输出时须计入这 1,024 点原点差和滤波器响应。

首帧进入后先缓存，下一帧提供前瞻，`finish` 交付最后一帧。结尾用全长零频谱变换为最后一个 IMDCT 右半窗提供相邻窗口，并将最后一个参数斜坡延续至合成裁剪结束。拼接先排空前一段，再重新建立滤波器与控制历史。正常的独立帧保留连续音频的重叠和滤波器历史。每个输入访问单元仍对应一个输出块，宿主随块交付该单元的时钟、来源和属性。

## 可重复验证

[核心向量](../../tests/ac4_ajoc_cli.py)用手算频谱、直接余弦和及卷积核对真实 5.0 和 5.1 采样值。[矩阵测试](../../tests/ac4_matrix_tests.cpp)覆盖码字、参数预测、跨帧插值和 64 个冲激相位。[干声向量](../../tests/ac4_ajoc_objects_cli.py)在独立 IMDCT 结果上计算恒定全频增益下的调制矩阵乘积及十个合成支路，核对连续五帧、六个信号的全部 61,440 个样本，并测试 64 槽增益变化、拼接、预卷和 MP4 裁剪。[宿主测试](../../tests/ac4_ajoc_host.py)核对分块、时间偏移、末块排空与错误后的重置。以上向量均由测试程序自行生成。

[干湿声向量](../../tests/ac4_ajoc_wet_cli.py)使用[自写的 5.0 和 5.1 码流](../../tests/fixtures/ac4_wet.py)，各含五帧。测试直接求和计算 IMDCT 和 QMF，用全通传递函数的冲激响应做卷积，再按 15 带计算瞬态衰减。两路干湿混合对象和一路纯湿声对象共核对 30,720 个采样。纯湿声行的首个非零样本索引为 `7 × 64 − 289 + 1 = 160`，其中首个合成窗系数为零。5.1 另核对 10,240 个 LFE 采样，并逐字节比较加入 LFE 前后的三路全频对象。测试还覆盖跨帧时间差分、44.1 kHz、7 个去相关器中的稀疏启用、17 个全频对象加 LFE 的输出上限和 MP4 裁剪。
