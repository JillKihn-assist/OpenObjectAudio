# OpenObjectAudio

Open-source object audio decoding, scene representation and spatial rendering.

OpenObjectAudio（OOA）为播放器、音频工具和研究应用提供对象音频处理库 `libooa`。宿主可以读取每条源信号的 PCM、声道或对象身份、空间位置和增益变化，也可以将场景渲染到扬声器或耳机。音频设备、播放队列和用户界面由宿主管理。

**0.2.0 开发预览 · C ABI 1.100 · C++20**

[支持矩阵](docs/SUPPORT.md) · [构建 SDK](docs/SDK_BUILD.md) · [C 接口与 CLI](docs/HOST_API.md) · [Python](docs/PYTHON.md) · [宿主示例](examples/README.md)

## 快速开始

默认核心使用 C++ 标准库，包含 TrueHD 裸流读取、DTS-UHD XLL 解码、场景模型和版本化 C 函数表。构建需要 CMake 3.20 以上和支持 C++20 的编译器。测试使用 Python 3.9 以上，全程离线、无声。

```sh
cmake -S . -B ../ooa-build -DCMAKE_BUILD_TYPE=Release
cmake --build ../ooa-build --config Release --parallel
ctest --test-dir ../ooa-build -C Release --output-on-failure
cmake --install ../ooa-build --config Release --prefix ../ooa-sdk
```

在仓库根目录运行以上命令。安装后可从 [C11 能力查询示例](examples/c_capabilities.c) 入手。只构建库和工具时可加 `-DBUILD_TESTING=OFF`。Clang 和 GCC 的调试构建可加 `-DOOA_ENABLE_SANITIZERS=ON`。

### 用完整 CLI 渲染第一段音频

完整配置提供文件工具 `ooa`、容器读取和空间渲染。按 [SDK 构建说明](docs/SDK_BUILD.md) 准备固定版本的依赖材料并构建 `full`，将安装目录中的 `bin` 加入 `PATH`。下面的例子使用仓库自带的[合成 E-AC-3 输入](tests/c_api_room.ec3)。

```sh
ooa capabilities --library-path
ooa inspect tests/c_api_room.ec3
ooa render tests/c_api_room.ec3 --target 5.1 --output room.wav
```

`room.wav` 是六声道 PCM。`room.wav.jsonl` 记录输入、声道顺序、逐帧时间与处理结果。处理多轨文件时，先用 `ooa tracks input.mkv` 查找轨号，再把 `--stream N` 传给 `inspect` 或 `render`。

## 当前实现

| 输入 | 可用能力 | 适用范围 |
| --- | --- | --- |
| [AC-3 / E-AC-3 / JOC](docs/formats/eac3-joc.md) | 分帧、独立节目选择、基础声道解码、JOC 信号重构与 [OAMD 场景绑定](docs/formats/joc-scene-binding.md) | 基础 PCM、对象信号和空间渲染分别查询。支持的配置、相位模型和排除项见[首个稳定版本的候选范围](docs/PROFILE.md) |
| [TrueHD](docs/formats/truehd.md) | 六档采样率的[兼容呈现](docs/formats/truehd.md#选择兼容呈现)，最高 192 kHz，支持非满配高度布局。支持带 SMPTE 头的裸文件、MKV、普通与分片 MP4，含[本地拼接的 DASH 媒体段](docs/formats/truehd.md#文件工具与容器)。编辑列表支持首尾及段间静音、区间重复和重排 | 第四呈现的对象重构与渲染处于实验阶段，限 48 kHz。床、ISF、动态对象按来源绑定 |
| [DTS Core、ES、96/24、Express、HD HRA / MA](docs/formats/dts.md) | [.dtshd 多节目选择与裁剪](docs/formats/dts.md#dtshd-文件)、[选轨与跳转](docs/formats/dts.md#core-文件选轨和跳转)、[双单声道](docs/formats/dts.md#双单声道和终止帧)、[Express 内嵌立体声](docs/formats/dts.md#express-内嵌立体声)、独立 XLL、[MA 声道床与固定 7.1.4](docs/formats/dts.md#带-core-的无损声道床与固定高度)、[母带对照](docs/formats/dts-independent.md) | 各路径依赖不同的标准表和构建选项。[固定高度](docs/formats/dts.md#固定-714-的数值规则)与 [DTS-HD 动态对象](docs/formats/dts.md#dts-hd-objects-v1)分别验证 |
| [DTS-HD 多子流节目](docs/formats/dts.md#跨子流节目) | [跨 AU 的 Core、XLL、XXCH、固定高度和动态对象](docs/formats/dts.md#内嵌-core-分片)、[多资产混音](docs/formats/dts.md#exss-0-多资产混音)、[动态范围压缩](docs/formats/dts.md#混音前动态范围压缩)、[逐资产 XLL 缓冲与切流](docs/formats/dts.md#混音中的-xll-延迟) | 最多四个 ExSS 子流、八份资产描述符。C、Python 和 CLI 支持[在同一时钟族内混合多种采样率，最高 16 倍转换](docs/formats/dts.md#异频资产)，输出沿用主资产时钟。兼容 Core 与主床时钟或布局冲突时[从首个完整帧起播](docs/formats/dts.md#从首个无损帧起播) |
| [DTS-UHD XLL](docs/formats/dts-uhd-objects.md) | 多呈现、声道床、点对象、Ambisonics 声场、交互调节与随机访问。[PSR 近场和扩散](docs/formats/dts-uhd-objects.md#近场与扩散)支持 5.1、7.1、5.1.4 和 7.1.4 | [双频带](docs/formats/dts-uhd-objects.md#双频带波形重构)支持 128、176.4、192 kHz。普通和分片 MP4 的 `dtsy` 轨可用后两档。双耳限 48 kHz |
| [DTS-UHD ACE](docs/formats/dts-uhd.md) | 实验性完整声道混合解码，支持[部分声道提示](docs/formats/dts-uhd.md#部分声道提示)与绑定状态查询 | 启用 `--with-dts-ace`。[文件工具](docs/formats/dts-uhd.md#文件检查和渲染)支持裸流和普通、分片 MP4 中的 `dtsx`、`dtsy` 完整混音。完整绑定后支持渲染和 [C++ 区间读取](docs/formats/dts-uhd.md#按区间读取)。输入行序明确时可启用[渲染例外矩阵](docs/formats/dts-uhd.md#渲染例外矩阵)。C、Python 和文件工具可选用[实验频谱配置](docs/formats/dts-uhd.md#宿主频谱配置)。原始波形保持增益前电平 |
| [ADM / BW64](docs/formats/adm-bw64.md) | 节目与轨道选择、极坐标和 [Cartesian 对象与 DirectSpeakers](docs/formats/adm-bw64.md#cartesian-坐标)、直接矩阵及[双级时变矩阵链](docs/formats/adm-bw64.md#编码与解码矩阵链)、[矩阵变量和极性](docs/formats/adm-bw64.md#矩阵变量和极性)、[离线相移](docs/formats/adm-bw64.md#文件矩阵相移)、静态 HOA 与[近场补偿](docs/rendering.md#hoa-近场补偿)、分数采样时序、随机读取 | C、Python 和 CLI 读取 AXML、BXML 与 SXML。实验性 C++ SDK 另提供 AXML 写出 |
| [S-ADM](docs/formats/adm-bw64.md#s-adm-帧序列) | 逐帧接收 XML 和交错 PCM，支持局部时间、分段、增量更新、断流重同步与[直播矩阵相移](docs/formats/adm-bw64.md#直播矩阵相移) | [帧接口](docs/HOST_API.md#s-adm-的-c-接口)由宿主交付数据。[文件接口](docs/formats/adm-bw64.md#bxml-与-sxml)支持连续节目、gzip、传输映射、[多接口同步输入](docs/formats/adm-bw64.md#多接口同步输入)和样本定位 |
| [IAMF / OAR](docs/formats/iamf-oar.md) | 选择混音呈现，解码 LPCM、Opus、FLAC、AAC-LC，交付元素 PCM 或渲染扬声器、双耳输出 | 原始 IAMF 和 MP4 可用。支持[单层 9.1.6 扩展布局](docs/formats/iamf-oar.md#扩展扬声器布局)的场景绑定与渲染 |
| [AC-4](docs/formats/ac4.md) | `ooa_streams inspect ac4-toc` 列出节目和对象声明，解码时可[按 ID 或序号选择呈现](docs/formats/ac4.md#选择呈现)，C 与 Python 支持[播放中切换节目](docs/formats/ac4.md#播放中切换节目) | 裸流及 [MP4 / fMP4](docs/formats/ac4-mp4.md)。[SIMPLE/ASF](docs/formats/ac4.md#simpleasf-解码) 支持单声道、立体声、5.0、5.1 及[六种 7.0、7.1 布局](docs/formats/ac4.md#70-与-71)。文件工具可按[电影时间轴](docs/formats/ac4-mp4.md#按电影时间轴导出)裁剪。[Part 2 声道组](docs/formats/ac4.md#part-2-声道组)、直接对象与 A-JOC 支持[内嵌呈现](docs/formats/ac4.md#内嵌呈现)及[两片和四片编码帧](docs/formats/ac4.md#分片对象解码)。[直接动态对象](docs/formats/ac4.md#多子流直接对象)支持同组多子流，文件工具还可导出[独立 LFE](docs/formats/ac4.md#直接对象的独立-lfe)。支持[与自适应 Core 对齐的 QMF 输出](docs/formats/ac4.md#直接对象的-qmf-时钟)、[OAMD 绑定](docs/formats/ac4-oamd.md)、[五分格位置](docs/formats/ac4-oamd.md#扩展精度位置)、[扬声器分区与吸附](docs/formats/ac4-scene.md#扬声器分区与吸附)、[对象发散](docs/formats/ac4-scene.md#水平发散)、[三轴宽度](docs/formats/ac4-scene.md#对象宽度)、[屏幕锚定](docs/formats/ac4-scene.md#屏幕锚定)和 [OOA 扬声器渲染](docs/formats/ac4-scene.md)。[A-JOC](docs/formats/ac4-ajoc.md)支持静态 5.0/5.1 下混和 [1–16 路自适应下混](docs/formats/ac4-ajoc.md#自适应下混)，在[帧率索引 0–13](docs/formats/ac4-ajoc.md#qmf-时钟与边界)上按干湿声矩阵重构 1–17 路全频动态对象和可选的 LFE 信号，并将内嵌对象属性与段内时序或[组时序](docs/formats/ac4-oamd.md#a-joc-组时序)绑定。也可[直接交付自适应下混对象](docs/formats/ac4-ajoc.md#自适应-core)。[C 接口](docs/HOST_API.md#ac-4-的-c-接口)、Python 与码流工具交付增益处理前的 PCM |
| [MPEG-H MHAS](docs/formats/mpegh.md) | `ooa_streams inspect mpegh` 关联配置、场景、裁剪和预卷，支持 [mhm1 和 mha1 轨](docs/formats/mpegh-mp4.md)。[提取提示音 PCM](docs/formats/mpegh-earcon.md) | [主节目解码](docs/formats/mpegh-main.md)经 C、Python 和 `ooa_streams decode mpegh-fd` 输出 48 kHz 交错 PCM。支持[单个声道组](docs/formats/mpegh-main.md#声道组和扬声器顺序)的 16 种预设及显式扬声器列表，已验证 5.1、7.1.4 和 9.1.6 等布局。相依长窗可选用[频域预测](docs/formats/mpegh-main.md#频域预测)，需要本地系数表。声道对可[分别选用](docs/formats/mpegh-main.md#左右声道独立选窗)长窗或分组短窗。支持 LC 频域的正弦窗、KBD 窗、时域噪声整形（TNS）、共窗 M/S、[实数与复数立体声预测](docs/formats/mpegh-main.md#预测立体声)、相依帧与随机访问点预卷。[`mpegh-oam`](docs/formats/mpegh-main.md#低延迟对象元数据)解码一组动态点对象及可选声床。C 和 Python 交付对象信号及增益、位置和时序。可选[对象扩散](docs/formats/mpegh-main.md#对象扩散)，Python 将宽度、高度和深度送入场景渲染器。[`mpegh-hoa`](docs/formats/mpegh-main.md#固定环境声场) 还原一至三阶固定环境声场，支持二、三阶[可变环境分配](docs/formats/mpegh-main.md#可变环境分配)，输出 4、9 或 16 路 ACN/N3D。指定本地节点表的构建还可重构[方向信号](docs/formats/mpegh-main.md#方向与环境混合声场)，支持[全带空间预测](docs/formats/mpegh-main.md#全带空间预测)和[同槽方向与向量切换](docs/formats/mpegh-main.md#同槽方向与向量切换)。支持按位标长的声道元素。可选 [MAE 控制](docs/formats/mpegh-main.md#场景交互)支持组开关、节目切换、增益、[对象位置与下混条件](docs/formats/mpegh-main.md#对象位置和下混条件)。提示音限裸流标签 2049。支持[8 位标量量化向量](docs/formats/mpegh-main.md#标量量化向量)及无固定槽的声场。本地码表构建还支持 [Huffman 标量向量](docs/formats/mpegh-main.md#huffman-标量向量)和[码本量化向量](docs/formats/mpegh-main.md#码本量化向量) |

[扬声器布局表](docs/SUPPORT.md#扬声器布局)按渲染路径列出目标。7.1.6 在 7.1.4 上增加顶侧，9.1.4 增加前宽。对带活动 ISF 的 JOC 和 TrueHD 第四呈现，ABI 1.93 可显式选择 [OOA 有符号重叠算法](docs/rendering-isf-reference.md#有符号重叠算法-id-5)，近似渲染至这两种布局或 9.1.6。查看[渲染规则](docs/rendering.md)、[原生房间模型](docs/rendering-oamd.md)和 [OOA 房间模型](docs/rendering-ooa-room.md)了解扬声器身份、坐标与增益语义。商业编码器互通和厂商渲染一致性按格式单独记录。

### DTS-UHD 跨包解码

从裸流中途接入时，`ooa_streams inspect dts-uhd-sync INPUT` 列出同步帧的物理偏移、时长和跳过的字节数。[C 接口](docs/HOST_API.md#dts-uhd-裸流同步定位)和 [Python](docs/PYTHON.md#dts-uhd-裸流同步定位)支持分块定位。

XLL [峰值码率缓冲](docs/formats/dts-uhd-objects.md#峰值码率缓冲)按播放时钟重组提前发送的音频。读取器和 CLI 自动识别分包，等待期间保留对象元数据和时间位置。`ooa inspect` 的 `uhd_pbr` 字段标出等待状态、同步位置和剩余字节数。宿主可[预卷前序包](docs/HOST_API.md#dts-uhd-对象预卷)，从目标包开始接收场景。

### DTS-UHD 播放电平

`ooa_dts_uhd_v1` 为完整节目提供可选的目标响度和动态范围压缩。默认保持原始电平。以下命令将 XLL 节目渲染为 5.1，按节目测量调整响度，并在低档携带显式曲线时应用压缩。

```sh
ooa render input.dtsuhd --target 5.1 --dts-target-loudness -27 --dts-drc low --output mix.wav
```

逐帧报告给出实际增益和旁路原因。预设曲线和缺省曲线保持旁路。[算法说明](docs/formats/dts-uhd-objects.md#播放电平)列出了曲线来源、检测方式与验证范围。

## 宿主集成

1. 通过 [`ooa_get_api`](include/ooa/ooa.h) 协商函数表，按实际加载的库查询能力。C++、Rust 及其他宿主可通过同一 C ABI 集成。
2. 在工作线程读取访问单元、解码并取得拥有独立存储的场景帧。按帧的采样率、起始样本、有效区间和信号身份处理 PCM。
3. 选择目标布局，渲染并在输入结束时排空滤波尾部。支持实时扬声器计划的路径可在工作线程提前准备，回调中只执行[已准备的计划](docs/HOST_API.md#工作线程准备与回调执行)。

| 任务 | 示例与接口 |
| --- | --- |
| 解码或渲染 | [C11 解码](examples/c_decode.c) · [场景渲染](examples/c_render.c) · [Python](docs/PYTHON.md) |
| 读取 TrueHD 或 DTS | [TrueHD](examples/c_truehd.c) · [DTS](examples/c_dts.c) · [DTS-UHD 随机读取](docs/HOST_API.md#dts-uhd-随机访问) |
| 播放 ADM 或 IAMF | [ADM C11](examples/c_adm_player.c) · [IAMF C11](examples/c_iamf_player.c) · [ADM C++](tests/installed_adm/README.md) · [IAMF C++](tests/installed_iamf/README.md) |
| 保留头部运动并从中途恢复双耳渲染 | [场景快照与 DTS 索引](docs/HOST_API.md#双耳头姿快照) · [Python](docs/PYTHON.md#双耳快照) |
| 验证安装与兼容性 | [独立 C11 和 ctypes 工程](tests/installed/README.md) · [ABI 验收](docs/ABI_ACCEPTANCE.md) |

Moonwake 是首个集成客户端。OOA 独立维护源码、接口、测试与发布节奏。

## 传输与设备

独立的 [`ooa_transport_host`](docs/TRANSPORT_API.md) 使用 C ABI 1.8，将已有的 AC-3、E-AC-3/JOC、DTS Core、DTS-HD 和 TrueHD 压缩数据封装为 IEC 61937 载波。[DTS-HD Type IV](docs/TRANSPORT_API.md#dts-hd-type-iv) 可选择八通道或双通道载波，支持 32、44.1、48 kHz 基础时钟。旧接收机可按节目[提取兼容 Core](docs/TRANSPORT_API.md#提取兼容-core)。TrueHD 使用 MAT 1.0。[`ooa_hdmi --edid`](docs/formats/hdmi.md) 可从 EDID 文件检查接收端音频声明。Windows 的 MAT 子格式选择只影响设备描述符。宿主可按完整周期或指定帧数取数据。

[DTS-UHD 多突发](docs/TRANSPORT_API.md#dts-uhd-多突发)提供实验性离线封装。工具可从裸流、普通 MP4 或分片 MP4 读取压缩帧，每帧拆为 1、2、4 或 8 个突发。`ooa_streams unpack dts-iv capture.iec output.dts` 可从文件或标准输入[恢复物理 AU](docs/TRANSPORT_API.md#接收-dts-type-iv)，逐帧报告起点、时长、暂停和名义延迟。录制从半帧开始或中途丢失数据时，可加 [`--resync`](docs/TRANSPORT_API.md#从任意字节恢复) 查找下一处同步起点。带有逐块采集时钟的录制可用 [`--clock`](docs/TRANSPORT_API.md#用采集时钟检测整帧丢失) 检测完整 AU 丢失，分别报告缺失帧数和丢弃字节数。[软件接收测试](docs/formats/dts-transport-reference.md)核对停送、恢复和常规裸流时间戳。硬件接收机互通待验证。

[DTS-UHD 接收对照](docs/TRANSPORT_API.md#dts-uhd-的-iec-软件接收)中，通用 IEC 解析器能提取分片。选择 `--uhd-payload fefe` 后，Amlogic 扫描器也能提取音频块。[Media3](docs/TRANSPORT_API.md#连续-fefe-输入与时钟)能从这些分片还原 Profile 2 音频帧，时间戳由接收适配器按每帧首片提供。

[`ooa_hdmi`](docs/formats/hdmi.md) 提供离线载波检查、macOS Core Audio 和 Windows WASAPI 格式查询。已协商的 macOS HDMI 或 DisplayPort 路由可显式接入 [Core Audio 输出适配器](docs/formats/hdmi.md#macos-iec-输出适配器)，交付 AC-3 或实验性的 E-AC-3、TrueHD MAT 1.0。[Windows 独占输出适配器](docs/formats/wasapi.md)支持五类载波。回调、按包交付和中断恢复通过模拟端点验证。设备协商、实际直通和接收端解码仍需硬件验收。实时 PCM 转 MAT 2.0 编码尚未提供。

## 构建选项与验证

[SDK 构建工具](tools/build_sdk.py) 提供 `core`、`read`、`adm-read` 和 `full` 四种配置。按[依赖清单](docs/SDK_BUILD.md)准备材料后，可在本地构建、安装并验证迁移后的 SDK。

```sh
python3 tools/build_sdk.py materials --check /path/to/materials
python3 tools/build_sdk.py build --config full --materials /path/to/materials \
  --cache ../ooa-cache --build ../ooa-build-sdk --install ../ooa-install
```

- 原生 DTS 可按需启用 `--with-dts-core`、`--with-dts-vq` 和 `--with-dts-ace`。[ETSI 表与测量文件](third_party/etsi/README.md)单独准备。
- 文件后端和 CLI 共用一套 [FFmpeg](third_party/ffmpeg/README.md) 构建。其他可选依赖包括 [KISS FFT](third_party/kissfft/README.md)、[libear](third_party/libear/README.md)、[libadm](third_party/adm/README.md)、[zlib](third_party/zlib/README.md) 和 [OAR](third_party/oar/README.md)。
- [音频结果校验](docs/VERIFY_AUDIO.md)支持按声道逐样本对照。合成向量、独立参考输出、商业码流和设备实测的证据范围见[验证记录](docs/VALIDATION.md)。

## 设计文档

[架构](docs/ARCHITECTURE.md) · [C ABI 设计](docs/API_DESIGN.md) · [解码器集成](docs/DECODER_INTEGRATION.md) · [OAMD](docs/formats/oamd.md) · [ISF](docs/formats/isf.md) · [JOC 相位模型](docs/algorithms/joc-phase.md) · [格式生态](docs/ECOSYSTEM.md) · [路线图](docs/ROADMAP.md)

## License

Project-authored code is licensed under [Apache-2.0](LICENSE). Third-party dependencies and test materials retain their own licenses. Codec patent and trademark rights are separate from the source-code license.
