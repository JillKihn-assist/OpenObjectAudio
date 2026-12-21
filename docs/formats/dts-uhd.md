# DTS-UHD 声道混合与 ACE

[ETSI TS 103 491 V1.2.1 附录 F.2](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=269) 的 Profile 2 使用一个完整声道混合，最多九路全频和一路 LFE。声道位置由掩码声明。通用混合中的独立信号与运动轨迹见 [XLL 点对象](dts-uhd-objects.md)。

## 码流工具

`ooa_streams inspect dts-uhd INPUT` 检查帧目录（FTOC）和时钟，按声明长度跳过元数据及音频。此命令可在默认构建中使用。实验性 [IEC 61937 多突发封装](../TRANSPORT_API.md#dts-uhd-多突发)也可直接读取完整混音及 MP4 的 `dtsx`、`dtsy` 轨。

[SDK 配方](../SDK_BUILD.md#dts-uhd-ace)的 `--config core --with-dts-ace` 启用实验性 ACE 解码。也可通过 CMake 单独构建，提供[第 10 章数值表](../../third_party/etsi/README.md#ts-103-491-的-ace-解码表)和双精度 KISS FFT。独立解码只依赖这两项和 OOA 自身模块。[C ABI 1.23](../HOST_API.md#dts-uhd-ace-声道混合) 和 [Python](../PYTHON.md#dts-uhd-ace-声道混音) 使用相同的原生解码器，容器选轨由宿主负责。

```sh
ooa_streams inspect dts-ace input.dtsx
ooa_streams decode dts-ace input.dtsx audio.f32le
ooa_streams decode dts-ace input.dtsx tail.f32le --preroll 93
ooa_streams inspect dts-ace input.mp4 --coded-stream 1
ooa_streams decode dts-ace input.mp4 track.f32le --coded-stream 1
```

`inspect dts-ace` 在 FTOC 之后继续核对元数据、流组成、带宽、各段长度和填充。同步帧列出布局。预测帧继承最近的配置。频谱、低频和时域信号由 `decode` 检查和恢复。输入须从同步帧开始。解码错误会报告当前 AU 的字节偏移，撤销本次创建的文件。

普通 MP4 和分片 MP4 用 `--coded-stream N` 选择从零开始的文件轨道序号，计入视频及其他音轨。[原生索引](../../src/dts/uhd_mp4.cpp)核对样本条目、`udts`、本地媒体范围与连续解码时间。接受单呈现主流、表示类型 0、一个类型 1 的 ACE 音频块和每样本 1,024 个采样点。Profile 2 的 `dtsx` 限 48 kHz，Profile 3 的 `dtsy` 支持 44.1 和 48 kHz。呈现数按附录 B 的编码值加一解释。每个 MP4 样本应恰好包含一个 AU，样本表或分片标志应与同步字一致。每个同步帧的声道掩码按角色和仰角核对。检查结果中 `offset` 按选定轨道的裸流字节计，`source_byte` 为文件内的样本起点。输出保留全部编码样本，含编辑列表以外的预卷。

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

## 文件检查和渲染

启用 ACE 的完整 CLI 支持 44.1、48 kHz 裸流。普通和分片 MP4 的完整混音解码要求 ABI 1.81。按 [TS 103 491 §6.4.6.1](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=54)，`dtsy` 的声道声明相同时，索引读取首个同步 FTOC 并核对 CRC，用混音标志区分完整混音和 XLL 通用混合。后续解码继续验证音频块类型。用 `ooa capabilities` 核对 `dts_native_ace` 和 `dts_native_ace_channel_mask`。渲染还需 `scene_render`。

```sh
ooa tracks movie.mp4
ooa inspect movie.mp4 --stream 1 --dts-native-ace
ooa render movie.mp4 --stream 1 --target 2.0 --output stereo.wav
ooa render mix.dtsx --target 2.0 --ranges cuts.tsv --output cuts.wav
```

`--stream` 按文件中的轨道次序从零计数，包含其他类型的轨道。混合文件可用 `--dts-native-ace` 指定 ACE，或用 `--dts-uhd` 指定 XLL。目标响度和动态范围选项由两条路径共用。`tracks` 只试解首个 AU，`codec_supported` 报告解码结果，`scene_bound` 报告声道绑定。用 `inspect` 核对后续 AU 的采样率、角色、增益和偏移。空轨保留在目录中，选轨时跳过。若多个候选轨的目录和 FTOC 均有效，须指定 `--stream`，即使某一轨的音频载荷随后试解失败。

每帧的 `ace_binding`、`ace_coded_roles` 与 `ace_declared_speakers` 分别表示绑定状态、编码顺序和掩码声明。状态为 `partial` 时只能检查。若已知编码顺序，可用 `--dts-ace-order` 提交完整角色列表。例如下列 5.1 输入先编码低频与中置，再编码环绕对和前置对。

```sh
ooa render mix.dtsx --target 5.1 --output surround.wav \
  --dts-ace-order lfe,centre,surround_left,surround_right,front_left,front_right
```

`--dts-bed-order mask` 只在已知 [REM 行序](#渲染例外矩阵)时使用。`--dts-ace-prediction` 可选 `uniform11`（默认）或 `unary21`，见[位分配预测](#位分配预测)。

[电影剪辑](dts-uhd-objects.md#电影剪辑与空段)支持重复、重排、交叠与空段。将 5.1.4 轨渲染到 2.0、5.1 或 7.1 等缺少原始扬声器的目标时需显式指定 `--adapt-bed`。

`--ranges` 每行填写起始样本和样本数，以制表符分隔。时间轴按编辑后顺序计，允许重复和乱序，详见[区间读取](#按区间读取)。`ace_lookahead_samples` 报告合成所需的 1,024 点前瞻。包括最后一次排空在内，`source_byte` 与 `start_sample` 始终指向实际交付的 AU。渲染器延迟由输出段单独报告。

## 内联响度与动态范围参数

[ETSI TS 103 491 表 7-7 至 7-9](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=74) 规定完整声道混合直接在同步帧中传输一组完整节目的响度测量和三档 DRC 参数。读取到最后一档参数后紧接对象表示和声道掩码，按位衔接。字段换算与 [XLL 呈现参数](dts-uhd-objects.md#呈现响度与动态范围参数)共用。预测帧继承当前设置，下一同步帧可更新或清空。默认 PCM 保留原始电平。声道绑定完整时，[宿主渲染器](../HOST_API.md#dts-uhd-播放电平)可按[播放电平策略](dts-uhd-objects.md#播放电平)应用目标响度和显式压缩曲线。`ooa_streams decode dts-ace` 仍交付解码电平。

`ooa_streams inspect dts-ace`、[C 接口](../HOST_API.md#dts-uhd-呈现响度与动态范围参数)及 [Python](../PYTHON.md#dts-uhd-呈现响度与动态范围参数)以 `uhd_static_metadata` 输出 0 或 1 条记录。内联数据以 `packet_bytes=0` 标记，`packet_count` 和 `packets_received` 均为 1。C 读取器在预读和末尾排空时，按实际交付 PCM 的访问单元返回对应参数。

§7.5.2.1 规定完整声道混合省略四个呈现增益标志。读取器也兼容表 7-5 的四个零标志前缀。若同一组位可以解作带显式掩码的短头，亦可解作含内联响度的长头，先核对两种解释的声道组成和对齐。两者均成立时，使用 MP4 的 `udts` 掩码和显式提供的完整编码顺序筛选，只有唯一匹配的布局可以继续。证据不足或冲突时返回 `unsupported_ace_metadata_prefix`。例如 `01 07 20 00 00` 的两种解释分别指向后上中置和前中置。

[自写码流](../../tests/dts_ace.py)覆盖两种前缀、预测继承和新同步帧清空参数，使用相同音频载荷对比携带与省略参数时的解码结果。下文 AndroidX 样本的静态参数为空，适用于既有路径回归。

左右声道分别编码后，部分短头同时满足长头的声道数约束。例如 `01 07 80 01 c0 c8 a0` 在五条单声道流和两条立体声流下，既可声明五个独立位置和两对扬声器，也可声明一个独立位置和四对扬声器。后者将其中两对拆成四条单声道流。此时短头对应 `udts` 掩码 `0x0f884041`，长头为 `0x00061999`。先选头，再核对表示类型和增益码。[表 7-26](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=102)规定双耳表示隐含立体声布局。当前播放路径只接收普通声道表示。

## 完整混音对象增益

[§7.8.11.22](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=114) 规定对象 256 的增益作用于完整混音的全部波形，含 LFE。同步帧首个元数据采样点按[表 5-3](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=40)读取更新标志，省略增益或更新标志为零时取单位值。预测帧继承到下一个同步帧。六位索引按[§5.2.2.1](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=37)换算成 Q15 线性乘数。码 0 为静音，54 为 23170/32768，60 为单位增益。码 61 至 63 返回 `invalid_ace_object_gain`。

`ooa_streams inspect dts-ace` 的 `object_gain` 逐 AU 给出线性乘数。`decode dts-ace` 与 `frame_signal` 交付增益前的 PCM。ABI 1.66 起，非单位值通过[场景输出增益](../HOST_API.md#场景输出增益)交付，唯一表项的 `full_band_channels` 为 `UINT32_MAX`。声道绑定完整时，渲染器在混音后、响度调整和动态范围压缩前应用一次。增益随所交付的 PCM 对齐，跨同步帧的前瞻保留前一帧的值。

两条独立单声道流的元数据 `01 07 40 00 3f 00` 可作两种解释。[普通和分片 MP4 测试](../../tests/dts_ace_mp4.py)用 `udts` 掩码 `0x01800000` 选出后上左右声道和单位增益，用 `0x00000006` 选出前方左右声道和增益 26029/32768。两种解释的原始波形相同。

候选头含[表 7-36](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=120)的渲染例外矩阵（REM）时，[读取器](../../src/dts/uhd_rem.hpp)还核对目标掩码、各全频输入的系数行和随后平滑字段的长度。头部消歧先于[矩阵绑定](#渲染例外矩阵)。例如 `01 05 c2 00 16 f0` 的两种解释都指向前方三声道，一种含带符号的 REM，另一种含响度和增益码 48。即使提供完整来源顺序，仍返回 `unsupported_ace_metadata_prefix`。

## 渲染例外矩阵

ABI 1.67 在完整混音对象 256 上支持 1–4 组候选矩阵。每个矩阵指定目标扬声器和每条全频波形到这些扬声器的有符号或无符号系数。检查工具 `ooa_streams inspect dts-ace` 对含矩阵的 AU 报告 `rem_matrix_count` 和 `smoothing_code`。文件解码工具始终输出原始波形。

[表 7-36 和 §7.8.11.30.9](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=120)规定按全频波形读取输入行，输出列从目标掩码的低位起展开，同一对左先右后。ACE 多流与输入行的对应关系需由制作记录确认。两种顺序在宿主中分别声明。

| 顺序 | C 宿主 | Python | 含义 |
| --- | --- | --- | --- |
| 来源信号 | `ace.source_roles` 和 `ace.source_count` | `ace_source_order` | 实际编码顺序，声音身份由码流唯一确定时可省略 |
| 矩阵行 | `OOA_DTS_UHD_BED_MASK_ORDER` | `uhd_bed_order="mask"` | 按表 7-28 从源掩码低位起展开，左右成对，跳过 LFE |

例如 5.1 的编码顺序可以是 LFE、R、C、L、Ls、Rs。选择上述行序时，矩阵五行依次引用 C、L、R、Ls、Rs 的信号 ID。宿主未指定行序时，含矩阵的帧在绑定阶段返回 `unsupported_ace_rem_row_order`。指定行序但缺少分辨编码顺序的依据时，仍只交付部分绑定的原始波形。

[§7.8.11.22.2](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=114)将完整混音的更新限定在对象起始帧的第一个元数据采样点。每个 AU 的候选覆盖整段 1,024 点。预测帧继承，后续同步帧可重新声明或移除矩阵。只接收显式平滑码 0–31，缺省系数的数值待确认。未传显式码时返回 `unsupported_ace_rendering_exception`。

[场景混音](../rendering.md#按布局替换混音)优先匹配目标布局，允许扩展的矩阵还可用于包含全部指定方向的布局。失配时保留声道床。OOA 对连续选中的矩阵按信号和目标扬声器保留平滑历史。每点用 `g = λ × g_prev + (1 − λ) × target` 更新系数，码 0 即时切换。新路径从零开始，旧路径的目标缺省为零。LFE 沿用独立路由。全混音增益在平滑和混音完成后统一施加一次，静音期间仍更新矩阵历史。这是 OOA 的时序约定，商业渲染器的更新行为待独立比对。

[自写 5.1 信号](../../tests/fixtures/dts_ace_rem.py)用两种单声道拆分顺序对照立体声和 5.1 播放，覆盖负系数、LFE、静音、跨同步帧的增益切换与恢复。[C 宿主](../../tests/dts_ace_host_tests.c)另检查半包快照、预卷、重置、前瞻期更换候选和取帧后的数据所有权。

## 声道顺序

[表 7-28 和 7-29](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=102)用掩码声明扬声器位置，一个掩码位可代表左右两个扬声器。[表 9-17 和 9-23](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=146)规定低频、单声道与立体声流的数量和解码顺序。组成码 10 可显式列出三类流的数量。[§7.8.11.30.9](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=122)的低位优先顺序适用于渲染例外矩阵的混音总线。

OOA 核对低频数与全频波形总数，每条立体声流须能分配到一对完整的左右扬声器。其余位置由独立单声道流承载，可包括同一对的两个成员。默认按编码顺序交付 PCM。低频角色由掩码确定。仅有一条单声道流时可确定其角色。立体声流与掩码中的左右对都只有一组时，可确定这对角色。其余位置在 `coded_speakers` 中为 `null`。

| 声道声明 | 编码组成 | 默认可确定的角色 | 自写码流的编码顺序示例 |
|---|---|---|---|
| 2.0 | 两条单声道 | 无 | `FR,FL` |
| 5.1 | 低频、三条单声道、一条立体声 | LFE | `LFE,Rs,FC,Ls,FL,FR` |
| 5.1.4 | 低频、一条单声道、四条立体声 | LFE、FC | `LFE,FC,TBL,TBR,TFL,TFR,Ls,Rs,FL,FR` |
| 5.1.4 | 低频、三条单声道、三条立体声 | LFE | `LFE,TBR,FC,TBL,Ls,Rs,TFL,TFR,FL,FR` |

若编码器记录了源顺序，可用 `--ace-source-order` 按编码顺序给出全部角色名，用逗号分隔。独立单声道按各自实际位置列出，每条立体声流按左、右相邻排列。通过后 PCM 按 `declared_speakers` 顺序输出。

[C 接口](../HOST_API.md#dts-uhd-ace-声道混合)使用 `ace.source_roles` 提交同一顺序。缺少完整绑定时，`OOA_DTS_ACE_PARTIAL` 只交付编码平面，`coded_known_mask` 标识已知角色，`scene_bound` 为零。同步帧改变流分组时应分段解码。`dts_reset` 保留现有外部顺序，更新顺序需新建读取器。

后中置高度 `TBC` 位于方位 180°、仰角 45°。下层前方 `BFC`、`BFL`、`BFR` 的方位依次为 0°、+45°、−45°，仰角均为 −30°。这四个角色按[表 B-5](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=253)映射到 MP4 中各自的扬声器位。声明层可识别 10.1 和 22.2 预设。上述两种样本条目的 ACE 波形解码均限于最多 9 条全频和 1 条低频。

下例的 5.1 测试流先编码环绕对，后编码前置对。输出顺序为 `FC,FL,FR,Ls,Rs,LFE`。

```sh
ooa_streams decode dts-ace surround.dtsx mapped.f32le --ace-source-order LFE,FC,Ls,Rs,FL,FR
```

## 位分配预测

`decode dts-ace` 默认按 [表 9-56](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=170)读取 11 个符号的均匀码（`uniform11`）。`--ace-prediction unary21` 仅改变预测帧的曲线参数。它将截断一元码解出的差值围绕上帧参数作中心映射，覆盖表 9-62 的 21 档斜率。第 21 个符号由连续 20 个零组成。同步帧仍按表 9-56 读取，两种模式都由调用方选择，解码过程中保持固定。

`unary21` 是从外部测试流推导的实验规则。按 AU 从 0 计数，在 AU 138 与 185，两个相邻立体声流的分配模型不同，曲线参数位置均有连续 20 个零。按此规则定位后，两组事件中各自的前 16 个显式调整步数逐一相同。该样本覆盖模型 0、1、2 和 4。模型 3、5 的跨帧验证来自自写码流，外部互通仍待验证。

按[表 9-52 至 9-69](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=166)，模型 3 用本帧的初始频带能量构造参考曲线，再解码带符号的步数。模型 4 从上帧首轮精化前的预算恢复差分，并将下次预测的斜率索引重置为 10。模型 5 支持直接从零编码，以及在基础曲线上作模加法。三带[位串测试](../../tests/dts_ace_allocation_tests.cpp)覆盖 3→5→4→3 的切换、量化回绕及上下界的中心映射。

## 实验性解码规则

- [流头与布局](../../src/dts/ace.cpp)支持一个流集、静态声道掩码和[完整混音对象增益](#完整混音对象增益)。每条流在自己的字节范围内解析。[表 9-12、9-15 和 9-16](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=143)分别编码流集数量和跨帧标识。单流集数量码为 0，填充标志后的 `streamset_id` 按[表 8-16](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=130)读取，范围为 0–65,576。实测 TS 另有两个一位标记均为 1 的紧凑形式，OOA 将其视为 ID 0，填充长度存于尾段首部且计入尾段总长。
- [表 4-2](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=32)和 [§7.8.11.7](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=97)规定完整混音对象 256 选择索引 0 的流集。连续解码要求 ID 固定。相同 ID 的预测帧继承组成与带宽，同一声道配置跨同步帧保留合成历史。切换 ID 时，前一个流集的窗重叠与低频插值缺少衔接依据，检查和解码均返回 `unsupported_ace_streamset_change`。新段应从同步帧单独解码。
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

## 按区间读取

启用 ACE 解码和场景渲染后，C++20 宿主可为完整绑定的混音建立[随机访问索引](../HOST_API.md#dts-uhd-随机访问)。1.80 的索引头文件使用 ABI 1.23 起的读取器快照和可复制的渲染器，按[声道顺序](#声道顺序)设置来源。完整混音对象增益要求 ABI 1.66，带 REM 时还需 ABI 1.67 及已知的[矩阵行序](#渲染例外矩阵)。

```cpp
ooa_dts_config reader{};
reader.struct_size = sizeof(reader);
reader.presentation = OOA_DTS_NATIVE_ACE_V1;
reader.input_mode = OOA_ACCESS_UNIT;
ooa::DtsUhdSeekIndex index(render_config, reader, 24000, 128);
for (const auto& au : track) index.append(au.file_offset, au.bytes);
index.finish();
index.read(start, count, epoch, read_at, visit);
```

[窗重叠](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=205)与[低频插值](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=219)需要下一帧。首个正式 AU 的 `append` 返回零计数，后续每次交付前一个 AU 的 1,024 个样本。可读前缀按实际交付量计算。最后一个 AU 在 `finish` 交付。容器校验回调应同时传给 `append` 和 `finish`，按 `frame.access_unit` 查找对应包。`last_uhd_info()` 保留最近交付的元数据。

检查点记录输出位置。除原点外，快照已包含该位置待交付的 AU，`read_at` 从后继包复读。宿主按回调收到的文件偏移提供完整包。`preroll` 只预热解码器，正式区间从第一包的 PCM 起点计数。[C++ 宿主测试](../../tests/dts_uhd_seek_host.cpp)核对跨同步帧的静音与恢复、末帧响度更新、单包排空和校验失败后的可读前缀。

## 离线验证

[`ooa.dts_uhd`](../../tests/dts_uhd_tests.cpp) 使用自写 FTOC 和占位载荷，覆盖四档变长码、时间码、逐字节截断、CRC 损坏、嵌入同步字、跨帧继承与重置。

外部对照使用 AndroidX Media 的 [TS 样本](https://github.com/androidx/media/blob/8c6678b657ede1e7883fc164ef73ed483c7796c3/libraries/test_data/src/test/assets/media/ts/sample_dts_uhd.ts) 和[逐帧记录](https://github.com/androidx/media/blob/8c6678b657ede1e7883fc164ef73ed483c7796c3/libraries/test_data/src/test/assets/extractordumps/ts/sample_dts_uhd.ts.0.dump)。提取出的 179,682 字节裸流共 234 帧，3 个同步帧的 11 字节 FTOC 均在音频块长度字段后直接进入 CRC。231 个预测帧中，27 个 FTOC 长 6 字节，204 个长 7 字节。逐帧长度、同步标志与 Java `Arrays.hashCode(byte[])` 均吻合。按 48,000 Hz 累计的帧起点向下取整到微秒后与参考逐帧相同。此对照验证分帧与标称时间，PCM 和声道身份需单独验证。

[自写音频测试](../../tests/dts_ace.py)使用单带及多带脉冲、独立左右向量和低频直流，按完整 2N 窗余弦和计算参考 PCM。覆盖 44.1/48 kHz、1/2/6/8/9/10 路、预卷、尾窗、两种填充、几何变化与错误回滚。单独的[合成测试](../../tests/dts_ace_synthesis_tests.cpp)覆盖长短窗切换和长时预测。

- 立体声信号分别使用流集 ID 1、10、65,536 和 65,576，核对两组同步帧与预测帧的逐样本输出及三个预卷位置。C 宿主还将 ID 65,576 的 5.1 信号与 ID 0 的同载荷输出逐样本比较，覆盖半包快照、声道绑定和末帧排空。
- 44.1 kHz 模型 3 信号在第 48 位开始传送频谱，11 个频带的初始预算为 `7,6,5,5,4,3,6,5,6,1,1`，逐带结算后使用 47 位编码 8 条谱线，最后一位精化首带。此向量验证 OOA 的掩蔽公式。
- 8.1 信号含一路低频、两条单声道和三对立体声。后中置按模型 5→3→4→5 切换，四个 AU 的脉冲分别从流内第 52、36、36、44 位开始（从零起算），频点为 1、3、5、7。默认仅低频已绑定。指定制作顺序后逐声道核对排列，C11 宿主按交付的 AU 核对模型和预算差额。
- 自写 5.1.4 的四对立体声各编码两个频带。同步 AU 分别使用模型 1、0、2、3，随后三个 AU 交错使用模型 4 和 5。首带预算在 14 与 20 位之间切换，次带固定 12 位。逐路累加两条谱线的加窗余弦，核对 8 路共 32,768 个样本及三处预卷。同步调整编码顺序和外部来源记录后，四对声道的 24 种排列都还原出相同的十路 PCM。该对照验证 OOA 的掩蔽估算、逐流预测和显式绑定。发行流的实际编码顺序仍需独立参照。
- 2.0、5.1 和 5.1.4 的显式组成使用两条独立单声道传送同一对左右信号。右、左两路脉冲在同步 AU 分别位于频点 7、1，下一 AU 移至 2、6 并反转极性。逐路核对全频 PCM、外部映射、预卷和末尾排空。5.1 的同一组位串可按两种外部记录把立体声流指派给前置或环绕，默认只绑定低频。

```sh
ffmpeg -i sample_dts_uhd.ts -map 0:0 -c copy -f data input.dtsx
python3 -B tests/dts_ace.py build/ooa_streams --androidx input.dtsx
python3 -B tests/dts_ace_mp4.py build/ooa_streams --androidx input.dtsx
python3 -B tests/dts_ace_file_cli.py build/ooa --androidx input.dtsx sample_dts_uhd.ts.0.dump build/ooa_streams
python3 -B tests/dts_ace_host.py build/ooa_dts_ace_host_tests build/ooa_streams --androidx input.dtsx
PYTHONPATH=python python3 -B tests/dts_ace_host.py build/ooa_dts_ace_host_tests build/ooa_streams --androidx input.dtsx --library build/libooa.dylib
```

[C11 宿主](../../tests/dts_ace_host_tests.c)用同一组信号核对整包与字节流输出、前瞻、末尾排空、读到半包时克隆、预卷及错误诊断。具有扬声器渲染能力的构建还核对立体声从静音到衰减再到单位增益的逐样本输出，以及按外部顺序绑定的 5.1 全部六路增益。未确认的声道对仅交付 PCM 和元数据。

[容器测试](../../tests/dts_ace_mp4.py)将自写信号和可选的 AndroidX 裸流分别封入普通与分片 MP4，比对完整解码及预卷后的 PCM 字节。覆盖多轨交织、错误同级轨、单字节样本边界偏移、错误同步标志、解码时间跳变与仰角冲突。

AndroidX 裸流中 3 个同步帧均声明 5.1.4，与 TS 描述符中的掩码一致。解码交付 239,616 帧 48 kHz PCM，10 条信号均非静音。第 1、93、187、233 个 AU 起的预卷结果与顺序解码逐字节相同。0.2 至 1.7 秒内的 LFE 以 30 Hz 为主，投影峰值约 0.0993。

[文件测试](../../tests/dts_ace_file_cli.py)按 Media3 的 234 条记录检查各 AU 的长度、内容摘要、同步标志和时刻。仅低频和中置可确定。测试注入固定的 5.1.4 排列以比较两种预测模式，分别渲染到 5.1.4、2.0、5.1、7.1 和双耳。普通 MP4 的 239,616 帧及分片 MP4 四段剪辑的 6,018 帧都与裸流相应区间逐字节相同。该排列用于验证路由、检查点和时间轴，四对立体声的实际制作顺序仍需外部记录。

AndroidX 样本的 1,170 条全频流中，模型 0 至 5 分别出现 481、17、2、0、670、0 次，483 条直接使用掩蔽估算。

| 预测读法 | 余量 ≥ 8 位 | 其中含非零位 | 最大余量 | 首轮超预算流数 | 最大差额 |
|---|---:|---:|---:|---:|---:|
| `uniform11` | 29 | 21 | 131 位 | 208 | 1,913 位 |
| `unary21` | 20 | 14 | 156 位 | 143 | 1,904 位 |

### 模型 4 的参考来源

给[宿主测试](../../tests/dts_ace_host.py)加 `--library` 并指定本机构建的 libooa 可逐流追踪。测试将 AndroidX 的五条全频流分别重新封装，每条流保留各 AU 的原始载荷、同步点和 21 带配置。每个 AU 核对五条流合计的模型次数、超支流数以及最大差额与原混音一致。连续使用模型 4 时，按同一条流最近一次使用的其他模型分组。同步帧直接使用模型 4 时从零参考开始。

| 模型 4 的起始参考 | 流数 | `uniform11` 超支流数 / 累计差额（位） | `unary21` 超支流数 / 累计差额（位） |
|---|---:|---:|---:|
| 同步帧零参考 | 450 | 0 / 0 | 0 / 0 |
| 模型 0 | 168 | 159 / 83,691 | 141 / 66,390 |
| 模型 1 | 50 | 47 / 19,321 | 0 / 0 |
| 模型 2 | 2 | 2 / 238 | 2 / 4 |

`unary21` 下的差额集中于从模型 0 继承的预算。重封装沿用同一解码器，只对照频带预算。拆分流会改变噪声种子，单流头的声道位置只用于独立解码。

余量和差额用于定位频带边界，均无法直接衡量波形误差。该样本可验证时序、读数和重复性。缺少原始母带及独立解码 PCM，主声道保真度、多个立体声对的实际分配和完整 Profile 2 互通仍待验证。

### 从模型 4 约束上帧配额

[`dts_ace_budget.py`](../../tools/dts_ace_budget.py) 检查上述 AndroidX 裸流的第一条立体声流。AU 和频带均从 0 计数。工具用 `ooa_streams inspect` 定位载荷，从同步 AU 93 起独立读取流头、`unary21` 曲线参数及差分码。

```sh
python3 -B tools/dts_ace_budget.py build/ooa_streams --androidx input.dtsx
```

这里以**首轮精化后余额非负**筛选候选配额。余额等于读完分配字段后的剩余位数减去各带精化前配额之和。该条件用于比较掩蔽估算。[表 9-80](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=184)允许逐带结算时出现负余额，码流有效性仍按解码语法判断。

AU 138 和 164 均用模型 0 编码 20 个带。工具逐带枚举 2 位至各带上限，两个起点各有 9,884 个单带候选值。按[表 9-65 至 9-68](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=176)沿用上帧精化前配额，分别重读至 AU 160、184。两段中，改变任一带的初始配额都保持每个后继差分码的结束位置。因此可以独立求各带在选定区间的最小开销，以其总和作为下界。

- AU 140–155 共剩 19,676 位，各带最小配额之和为 17,770 位。第 17 带的累计配额上限为 3,173 位，对应 AU 138 的初始配额至多 362 位。当前局部峰值估算给该带分配 456 位，推得 AU 140–155 首轮配额共 9,380 位。
- AU 182 剩 973 位，各带最小开销之和为 962 位。每个带至多比自身最小值多用 11 位。回推至 AU 164，该帧没有显式调整，斜率索引为 6，预算为 2,229 位。[表 9-61 至 9-63](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=173)给出调整总上限 1,166 位，Q10 截距范围为 2,728–3,614。下表列出各带独立的必要条件。

| AU 164 频带 | 基础曲线（位） | 满足 AU 182 下界约束的配额（位） | 至少需调整（位） |
|---|---:|---|---:|
| 5 | 32–46 | 69–71、78–80、84–85 | 23 |
| 6 | 30–44 | 66–68、72–77、81–83 | 22 |
| 7 | 28–42 | 81–83、87–89、93–95 | 39 |

按 OOA 对[表 9-46](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=163)的解释累加频率预测项，允许上帧两轮精化的合计修正落在 −½ 至 +½。逐帧传播该区间后，AU 164 左右声道从第 4 到第 8 带的对数均方根均严格递增。四次增量的保守下界依次为 1,592、334、103、584 个 Q10 单位。仅给局部峰值加位会漏掉第 5–7 带。即使遍历全部 21 档斜率，第 5、6 带的基础曲线上限也只有 63、59 位。

**相同的余额可以对应不同的波形。** 工具还复算两组候选调整。AU 164 前九带分别取 `25,0,0,7,0,26,25,43,84` 和 `24,0,0,8,0,26,25,43,84`，其余带均为 0。两组均用满预算，Q10 截距同为 3,457。AU 165 前四带配额分别为 `7,3,2,6` 和 `6,3,2,7`，随后整段 AU 165–184 的逐帧余额完全相同。

另一次离线波形对照只在 AU 164 替换上述调整，保持原流的噪声种子、预测历史和后续解码规则。AU 164–184 的末轮余量均为 0 或 1 位，长度和值逐帧一致。计入一帧窗重叠，交付的 AU 163–183 两路共 43,008 个 PCM 值，其中 27,366 个不同，最大绝对差约 0.725。脚本复算到逐带配额，波形对照使用单独的合成探针。两组调整仅用于说明预算的辨识范围，实际掩蔽函数仍需独立参考。
