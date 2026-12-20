# AC-4 A-JOC 静态下混与对象重构

`ooa_streams` 可从同一份 AC-4 码流导出两种信号。核心解码保留 5.0 或 5.1 的扬声器身份。对象解码读取上混矩阵和对象属性，按重构后的信号序号交付。两者均输出增益处理前的交错 float32 小端 PCM。

```sh
ooa_streams decode ac4-ajoc-core input.ac4 bed.f32le
ooa_streams decode ac4-ajoc-objects input.ac4 objects.f32le
ooa_streams decode ac4-ajoc-objects input.mp4 objects.f32le --coded-stream 1 --timeline movie
```

| 项目 | 核心下混 | 纯干声矩阵重构 |
| --- | --- | --- |
| 文件工具 `profile` | `ac4_ajoc_core_asf` | `ac4_ajoc_dry_objects` |
| [C 接口](../HOST_API.md)能力查询 | `OOA_CAP_AC4_AJOC_CORE` | `OOA_CAP_AC4_AJOC_OBJECTS` |
| `required_flags`，单独使用 | `OOA_AC4_AJOC_CORE` | `OOA_AC4_AJOC_OBJECTS` |
| [Python 读取器](../PYTHON.md) | `ac4_reader(ajoc="core")` | `ac4_reader(ajoc="objects")` |
| 输入元素 | SIMPLE/ASF 5.0、5.1 | SIMPLE/ASF 5.0 |
| 输出 `channel_mode` | 3 或 4 | `OOA_AC4_OBJECT_SIGNALS` |
| 输出顺序 | L、R、C、Ls、Rs，5.1 追加 LFE | 第 0 至第 `channels - 1` 个动态对象 |
| 采样率和帧率 | 索引 0–12 为 48 kHz，索引 13 为 44.1 或 48 kHz | 索引 13，44.1 或 48 kHz，每路每帧 2,048 点 |
| 预读 | 索引 13 为 0，其余为 1 个访问单元 | 1 个访问单元 |
| 构建依赖 | [AC-4 ASF 码表和 KISS FFT](../SDK_BUILD.md) | 另需 AC-4 QMF 窗和 A-JOC 干声 Huffman 表 |

## 码流选择与身份

[目录](ac4.md#声道与对象声明)要求码流版本 2、一个已启用的版本 1 呈现、一个本地全速子流组和一个音频子流，`b_alternative=0`、`b_ajoc=1`、`b_static_dmx=1`。根据 [Part 2 §6.2.3.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=127)，静态下混使用 `audio_data_chan`。自适应下混使用 `var_channel_element`，即使同样包含 5 路全频信号也属于另一种编码。§5.7.2.1 的输入轮换适用于后者。

文件摘要中的 `ajoc_downmix_count` 和 `object_count` 分别是目录声明的核心下混数和完整对象数，都计入显式 LFE。实际导出的信号数以 `channels` 为准。只有对象导出提供 `objects`。例如 6 路动态对象从 5.0 下混重构，两个命令均报告 `ajoc_downmix_count=5`、`object_count=6`，分别导出 5 路和 6 路。宿主按 `channel_mode` 分辨身份，核心输出的对象数为零。

[Part 2 表 55](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=157) 的兼容级别 1、2 允许最多 15 个全频重构对象，级别 3 允许 17 个，级别 7 解除级别限制。对象解码器接收 1–17 个全频对象。一条流的采样率、帧率、下混布局和完整对象数固定。第一帧和序号为 0 的拼接帧须为全局独立帧。

## 核心下混

[频谱解码](../../src/ac4/asf.cpp)按 5.X 声道元素处理 LFE、编组、M/S、SAP 和各轨变换，逐轨完成重叠相加。核心入口检查 A-JOC 控制头和必需字段的最短长度，按 `audio_size` 定位随后的音频元数据。上混数据的 Huffman 码字、差分预测与内嵌 OAMD 由对象入口检验。核心解码成功只证明下混路径。

[呈现元数据](../../src/ac4/asf_metadata.cpp)按 [Part 2 §§6.2.9、6.3.3.1.28](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=150) 使用 `pres_ch_mode=-1`，`pres_ch_mode_core=3` 或 `4`。解析时分别读取可选的立体声混合系数、对象响度校正和核心校正。对白响度和 DRC 来自呈现子流，`dialogue_present` 对应音频子流的 `b_de_data_present`。文件和宿主均保留处理前的电平。

## 干声矩阵和内嵌 OAMD

[矩阵解码](../../src/ac4/ajoc_matrix.cpp)限 `ajoc_num_decorr=0`，即每个对象只由全频输入及其干声系数确定。对每个 QMF 时隙、每个子带，计算五路复数输入与当前矩阵行的乘积之和。对象行按码流顺序保留，非活动行的目标系数为零。稀疏模式中省略的输入列也以零为目标。

- [Part 2 §§5.7.3.1–3](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=81) 将 64 个子带映射至 1、3、5、7、9、12、15 或 23 个参数带。粗、细量化分别有 51 和 101 级。频率差分按相应级数取模，时间差分以上一目标值为预测量，要求量化精度和频带划分一致。独立音频子流重置预测状态。
- 每帧可传 0、1 或 2 个参数点。零点帧沿用上次曲线及对应的对象活动状态。OOA 按 [§6.3.6.4.2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=176) 文字定义，将 `start_pos` 计为第一步。长度为 `L` 时，第 `k` 个参与时隙的进度为 `k/L`，其中 `k=1…L`。新的参数点从前一槽实际值重新起算。该约定明确了伪码 17 中先输出再修改增量所产生的首槽歧义。
- [解码器](../../src/ac4/asf_decoder.cpp)继续读取 `ajoc_dmx_de_data`，按表 82 定界对白系数，再按 `b_umx_timing=1` 解析 `oamd_timing_data` 和 `oamd_dyndata_single`。支持 `b_dyn_objects_only=1` 的动态点对象，位置、增益、优先级、差分和复用沿用 [AC-4 OAMD](ac4-oamd.md) 的逐对象规则。属性独立性取自音频子流的 `b_audio_ndot`。每次更新的 `sample_offset` 等于起始偏移加 32 倍的 `block_offset_factor`。

对象输出保留每个信号独立的 PCM 和属性。宿主按 `object_updates` 获取位置与增益，文件导出只写 PCM。湿声去相关、自适应下混、含 LFE 的完整重构、床或 ISF 分配、独立 OAMD 子流和 OAMD 扩展均在此对象解码范围之外。A-SPX、响度与对白增益处理、商业编码器对照另行验证。

## QMF 时钟与边界

[QMF 处理](../../src/ac4/ajoc_qmf.cpp)采用 [Part 1 表 188 和 §§5.7.1–4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=192) 的 352 点 PCM 延迟、6 个历史时隙和一帧控制延迟。每槽 64 点。首个矩阵时隙的分析输入从原始 IMDCT 序列的第 `2048 − 352 − 6 × 64 = 1312` 点开始，之前的输入用于预热分析滤波器。

OOA 将每个对象块的时钟原点放在对应 IMDCT 帧的半帧位置。恒定全带矩阵下，分析与合成滤波器组的冲激峰值合计延后 577 点。合成后裁去 `352 + 6 × 64 + 577 − 1024 = 289` 点。每次多处理 5 个时隙，31 个剩余采样点保留给下一块。核心下混按原始 IMDCT 时钟交付，比较两种输出时须计入这 1,024 点原点差和滤波器响应。

首帧进入后先缓存，下一帧提供前瞻，`finish` 交付最后一帧。结尾用全长零频谱变换为最后一个 IMDCT 右半窗提供相邻窗口，并将最后一个参数斜坡延续至合成裁剪结束。拼接先排空前一段，再重新建立滤波器与控制历史。正常的独立帧保留连续音频的重叠和滤波器历史。每个输入访问单元仍对应一个输出块，宿主随块交付该单元的时钟、来源和属性。

## 可重复验证

[核心向量](../../tests/ac4_ajoc_cli.py)用手算频谱、直接余弦和及卷积核对真实 5.0 和 5.1 采样值。[矩阵测试](../../tests/ac4_matrix_tests.cpp)覆盖码字、参数预测、跨帧插值和 64 个冲激相位。[对象向量](../../tests/ac4_ajoc_objects_cli.py)在独立 IMDCT 结果上计算恒定全频增益下的调制矩阵乘积及十个合成支路，核对连续五帧、六个信号的全部 61,440 个样本，并测试 64 槽增益变化、拼接、预卷和 MP4 裁剪。[宿主测试](../../tests/ac4_ajoc_host.py)核对分块、时间偏移、末块排空与错误后的重置。以上向量均由测试程序自行生成。
