# 格式生态与实施优先级

核对日期：2026-12-15。本文按可取得的输入、接口与独立验证条件安排实施顺序。库的实际能力见[支持矩阵](SUPPORT.md)。候选依赖在纳入交付前须完成固定构建、许可归档和端到端验收。

## 底层库的职责

对象音频的基本输入是独立信号、信号身份和随时间变化的空间元数据。OOA 的核心链路为：

```mermaid
flowchart LR
    A[文件或压缩码流] --> B[格式适配器与信号解码]
    A --> K[完整压缩访问单元]
    K --> L[IEC 61937 与 TrueHD MAT 封装]
    L --> M[宿主检查并配置设备]
    B --> N[DTS 兼容床与固定高度]
    N --> D
    B --> O[DTS-UHD XLL 声道床、点对象、Ambisonics 与定时元数据]
    O --> D
    B --> C[源信号与原生元数据绑定]
    C --> D[拥有型场景帧与精确时间]
    D --> E[扬声器或双耳渲染器]
    E --> F[宿主消费 PCM]
    G[制作工具直接提供信号与场景] --> D
    B --> H[IAMF 元素 PCM 与原生参数]
    H --> I[OAR 扬声器或双耳渲染]
    I --> F
```

制作软件、DAW 插件、编码器、网络传输和设备引擎可以分别消费这些接口。它们各自具有产品与实时要求，核心库保持独立的解码、场景和渲染合同。每种来源保留原生字段及映射范围；无法表达的处理语义需要具名扩展或明确诊断。

## 技术分工

| 技术 | 主要职责 | 对 OOA 的价值 |
| --- | --- | --- |
| ADM | 音频节目、对象、轨道与空间元数据模型 | 提供可直接核对源 PCM 与对象身份的制作交换入口 |
| BW64 | 大型音频文件及 XML、轨道关联区块 | 承载 ADM 与多轨 PCM，并支持 64 位定位 |
| S-ADM | 带帧时间的 ADM 串行表示 | 适合直播和流式元数据；音频同步与运输协议另行定义 |
| IAMF | 音频元素、编码配置、参数与 mix presentation | 提供开放分发格式；v2 包含对象元素 |
| OAR | Open Audio Renderer，规定空间音频渲染算法 | 可直接消费元素 PCM 与元数据，连接扬声器和耳机输出 |
| Ambisonics | 按球谐系数表示声场 | 需要系数顺序、归一化、坐标和阶数合同 |
| Dolby Atmos | 由多种载体、元数据和制作/播放组件组成的生态 | E-AC-3/JOC、TrueHD 等载体分别建立解码和渲染证据 |
| MPEG-H 3D Audio | 编码、交互与沉浸式呈现标准 | 对象、声道、声场及交互需要相应的渲染前接口 |
| DTS:X | 多种 DTS 载体上的空间音频技术 | DTS-HD 固定高度、DTS-UHD 与动态对象逐项适配 |
| AC-4 | 节目呈现、子流与音频编码 | 从同步帧、公共 TOC 到节目选择与声道解码 |
| IEC 61937 / MAT | 数字音频链路的压缩数据传输 | 完整保留已有编码，供宿主选择直通路径 |

ADM/S-ADM 的范围由 [BS.2076](https://www.itu.int/rec/R-REC-BS.2076/en) 和 [BS.2125](https://www.itu.int/rec/R-REC-BS.2125/en) 定义；BW64 见 [BS.2088-2](https://www.itu.int/rec/R-REC-BS.2088-2-202511-I/en)。IAMF 与 OAR 的规范分别见 [IAMF v2.0.0](https://aomediacodec.github.io/iamf/v2.0.0.html) 和 [OAR v1.0.0](https://aomedia.org/specifications/oar/1.0.0/)。

## 实施顺序

| 顺序 | 首个交付范围 | 完成门槛 |
| --- | --- | --- |
| P0 | DTS 基础声道和固定高度 | Core、MA 与一种固定 7.1.4 路径已有逐样本验证。继续补有损分支的独立参考、随机定位、预卷与实际文件。[DTS-HD 对象](formats/dts.md#dts-hd-objects-v1)已有具名呈现的绑定与区间输出测试，发行流和连续轨迹仍需独立校验 |
| P0 | [DTS-UHD XLL 声道床、点对象与声场](formats/dts-uhd-objects.md) | 九种采样率的单呈现合成流已核对源波形、移动轨迹与目标 PCM。48 kHz 样本覆盖多呈现、元数据分块、预测帧首次匹配、共享波形、依赖对象掩码、独立增益与区间渲染。[类型 4 声场](formats/dts-uhd-objects.md#ambisonics-声场)已核对七种适配器和混合输出。[类型 0 声道床](formats/dts-uhd-objects.md#声道床与波形顺序)和声场已核对矩阵的逐样本平滑和输入换绑，[点对象矩阵](formats/dts-uhd-objects.md#三维点对象的矩阵)已核对共享波形与位置回退，声道床的多声道输入顺序由宿主指定。已验证录音棚参考参数、逐扬声器增益平滑、组切换和已登记点的停用与恢复。[帧中途新增点](formats/dts-uhd-objects.md#新点的首次登记)限已知编码约定。[显式呈现增益](formats/dts-uhd-objects.md#呈现增益)支持两种码值起点和布局选档。缺省增益推导、商业码流及厂商互通待验证 |
| P0 | 压缩流直通 | 分离原始载荷、IEC 61937 周期和设备协商。已有离线封装与 macOS 只读查询，后续以硬件接收与回读验收 |
| P0 | ADM/BW64 点对象与 DirectSpeakers 子集 | programme 选择、TrackUID 到实际 PCM 的绑定、精确 block 时间、分块与 seek 一致、独立渲染对照、可迁移 C11 与 C++ SDK |
| P0 | 既有 JOC 与公共接口稳定性 | 新格式构建保留旧 C ABI、旧算法与布局行为；独立宿主和安装消费通过 |
| P1.1 | IAMF v2 与 OAR 的宿主消费 | C ABI 1.3 可读取原始码流、选择 mix presentation 并渲染，Linux、macOS 与 Windows 已验证独立安装消费。ABI 1.5 加入描述符目录与 MP4 轨道的样本表，C++ SDK 与 CLI 同样支持 MP4 |
| P1.2 | 耳机输出 profile | IAMF 经 OAR、通用场景经 libear 虚拟扬声器接到同一双耳渲染器，滤波器按名称选择，头部姿态由宿主给出；后续验证外部 HRTF/BRIR 数据 |
| P1.3 | 通用 HOA 场景绑定 | 从一阶 ACN/SN3D 开始，验证系数身份、极性、归一化、旋转及扬声器和耳机输出 |
| P1 | S-ADM 帧序列 | 元数据帧和 PCM 同步、状态保持、重同步及 [BW64 文件读取](formats/adm-bw64.md#bxml-与-sxml)。网络传输单独验收 |
| P1 | TrueHD 对象适配 | 扩展第四呈现的编码工具覆盖与分片形式，验证商业参考节目 |
| P1 | DTS-UHD、MPEG-H、AC-4 | 从分帧扩展到呈现选择、ACE、音频帧与子流解码，分别核对源信号、元数据和目标 PCM |
| P2 | 实时 MAT 与空间处理 | 建立对象元数据、PCM、链路时钟和接收端对照。上混、虚拟化、耳机输出分别定义算法和测量条件 |

ADM/BW64 读取提供可选的 [C ABI 1.4 接口](HOST_API.md#admbw64-的-c-接口)和独立的实验性 C++ SDK。IAMF/OAR 同时提供 C++ SDK 与 `libooa` 的可选 [C ABI 1.3 接口](HOST_API.md#iamfoar-的-c-接口)，其输入为原始 IAMF 描述符和时间单元；ABI 1.5 加入描述符目录和 MP4 中 IAMF 轨的样本表。

## 各方向的实现接点

### ADM/BW64

固定 EBU libadm 负责定义与引用图，libbw64 负责容器和整数与浮点 PCM。支持命名空间的 XML 前端与精确源时间投影补足读取需求。OOA 按选中对象的路径与 pack 实例绑定信号，交付含点对象或块内固定 `AdmDirectSpeaker` 的 `SceneFrame`。通用场景渲染器支持将两类元素渲染至 7.1.4 和 9.1.6，具名通用 `DirectSpeakers` 床也可按身份直送至这两个布局。见 [ADM/BW64 合同](formats/adm-bw64.md)和[通用渲染合同](rendering.md)。

验收同时观察原始 PCM、TrackUID/CHNA 身份、对象活动区间和逐扬声器输出。相同 channel 定义可以由不同轨道实例使用，源时间也可能落在两个采样之间。单独解析出字段只能证明模型读取，实际播放需要把这些关系接通。[libadm](https://github.com/ebu/libadm/tree/1f3e87dc37736ed42104969f00b6c4cbd43221e6) · [libbw64 候选快照](https://github.com/ebu/libbw64/tree/d3dae5c74deada286994c8a4c2a03edd82d65589) · [ADM renderer 规范](https://www.itu.int/rec/R-REC-BS.2127-1-202311-I/en)

### IAMF 与 OAR

OOA 复用固定版本 libiamf 2.0.1 的编解码依赖与元素重构，在 presentation 接点提取独立 PCM、原生元素身份和参数子块。原始 OBU 序列与普通或分片 MP4 中的 IAMF 轨按 IAMF 允许的采样率解码 LPCM、Opus、FLAC 与 AAC-LC，并按 ID 选择 mix presentation。已登记的 LPCM、Opus 与 AAC-LC 一致性素材均有参考 PCM 对照。见 [IAMF 与 OAR 格式合同](formats/iamf-oar.md)和[验证记录](VALIDATION.md#iamf-适配器与-oar-渲染)。

libiamf 与 OOA 渲染模块共用按 libiamf 子模块提交固定的 liboar。OAR 直接消费元素 PCM、位置和增益，生成立体声、5.1、7.1、5.1.4、7.1.4、9.1.6 或双耳 PCM。ROAR v1.1.0 仍为候选，其元数据粒度、尾部和限幅器行为按独立合同评估。[OAR C API](https://github.com/AOMediaCodec/oar/blob/v1.0.0/include/oar.h) · [ROAR API](https://github.com/AOMediaCodec/roar/blob/v1.1.0/include/roar.h)

### 耳机与声场

JOC 的原生 7.1.4 输出可按角色送入双耳虚拟扬声器。OAR 双耳目标使用 liboar 内置的 48 kHz 滤波器，接收 32–16384 样本的块，每块更新一次位置，并按滤波配置声明尾部。三套内置响应以名称列出，附来源提交、映射与摘要，测量来源数据集尚未公开。通用场景（含 ADM）先由 libear 渲染到 liboar 双耳渲染器的 9.1.6 虚拟扬声器，再经同一滤波器得到双耳输出，见[渲染说明](rendering.md#双耳输出)。BEAR 是 ADM 双耳路径的候选，需按具体资产核对 HRTF/BRIR 数据、使用条件与渲染行为。[OAR 双耳数据](formats/iamf-oar.md#双耳数据) · [BEAR](https://github.com/ebu/bear/tree/6127e897b941211051c2ad135ee09b00be2e6ae0) · [EBU Tech 3396](https://tech.ebu.ch/publications/tech3396)

IAMF 场景元素的系数 PCM 带有 ACN 身份，可直接交由 OAR 渲染，也绑定为通用 `SceneFrame` 的 HOA 元素：每路保留阶、度与源 PCM，记下归一化（IAMF 为 SN3D），C 与 Python 接口按同样的字段读出与创建。通用场景渲染器按 BS.2127 的 AllRAD 设计解码 HOA；OOA 的 libear 构建裁去了 libear 的 HOA 组件及其来源条款未写明的球面设计数据，解码所需的求积点由代码计算。[IAMF 场景模型](formats/iamf-oar.md#场景模型的缺口与消费者)

### 其他载体

[TrueHD 离线工具](formats/truehd.md)提供六档采样率的兼容呈现及 48 kHz 第四呈现的 PCM，按源列区分床、ISF 与动态对象，核对内嵌和外部 OAMD 的槽位与时间，并按内嵌时间驱动扬声器及双耳渲染。C ABI 1.7 接收裸流，CLI 另处理 MKV 和 MP4。MPEG-H 的公开 `mpeghdec` 接口目前以目标 PCM 和交互信息为主。分帧边界见 [MHAS](formats/mpegh.md)、[AC-4](formats/ac4.md) 和 [DTS-UHD](formats/dts-uhd.md)。[mpeghdec](https://github.com/Fraunhofer-IIS/mpeghdec/tree/r4.0.1) 可作为目标 PCM 的候选对照。

[固定 7.1.4](formats/dts.md)只交付具名声道。[DTS-UHD XLL 路径](formats/dts-uhd-objects.md)按逻辑块和声道索引绑定声道床、点声源与声场，C ABI 1.8 可逐帧读取信号、位置、运动和增益，1.30 提供声场分量和默认节目类型，1.31 提供声道床顺序和布局混音，1.32 支持矩阵增益平滑，1.33 增加物理点矩阵，1.34 提供[扬声器吸附、排除与扩散](formats/dts-uhd-objects.md#增强点对象控制)，1.35 增加[画面联动与径向扩散](formats/dts-uhd-objects.md#画面联动与径向扩散)，1.36 提供[对象响度与交互控制](formats/dts-uhd-objects.md#对象响度与交互控制)，1.37 从 [XLL 分包](formats/dts-uhd-objects.md#呈现响度与动态范围参数)和 [ACE 内联数据](formats/dts-uhd.md#内联响度与动态范围参数)提取节目响度及动态范围参数，1.38 支持[目标响度与显式曲线压缩](formats/dts-uhd-objects.md#播放电平)，1.39 支持 [XLL 跨包预取](formats/dts-uhd-objects.md#峰值码率缓冲)。DTS:X Pro 的大布局处理、Neural:X 的上混、Virtual:X 的虚拟化以及 Headphone:X 和 Ultra 的设备体验各自需要独立的验收条件。OOA 以具体算法名和输出能力描述相应研究，品牌名称只用于区分技术范围。[DTS 技术说明](https://dts.com/dts-x/)

[TrueHD 的 MAT 封装](TRANSPORT_API.md)搬运既有压缩 AU。实时 MAT 2.0 需要从 PCM 与元数据构造不同的输入，验证时钟、反馈延迟和接收端行为，见 [Dolby 家庭影院技术说明第 12 页](https://professional.dolby.com/siteassets/tv/home/dolby-atmos/dolby-atmos-for-home-theater.pdf#page=12)。

## 统一验收方法

每个适配器提交固定来源和依赖、输入 profile、逐信号身份、精确时间、已应用增益、未执行语义及独立消费者。测试使用可辨识的自写信号和可合法使用的参考素材，分别检查解码、绑定和空间输出。工作线程资格、公开 C/C++ 接口兼容、实时执行资格和设备播放各自记录。

依赖的开源许可、数据使用条件、专利与商标权分别核对。完整生态的扩展由这些可交付边界逐步组成。
