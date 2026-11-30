# 格式生态与实施优先级

核对日期：2026-11-29。本文区分格式、场景表示和渲染算法，按可取得的输入、接口与独立验证条件安排实现顺序。库的实际能力以[支持矩阵](SUPPORT.md)为准；下面的候选依赖仍需经过固定构建、许可归档和端到端验收。

## 底层库的职责

对象音频的基本输入是独立信号、信号身份和随时间变化的空间元数据。OOA 的核心链路为：

```mermaid
flowchart LR
    A[文件或压缩码流] --> B[格式适配器与信号解码]
    B --> C[源信号与原生元数据绑定]
    C --> D[拥有型场景帧与精确时间]
    D --> E[具名扬声器或耳机渲染器]
    E --> F[宿主消费 PCM]
    G[制作工具直接提供信号与场景] --> D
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
| DTS:X | 多种 DTS 载体上的空间音频技术 | 按具体 presentation、重构与元数据工具分别适配 |

ADM/S-ADM 的范围由 [BS.2076](https://www.itu.int/rec/R-REC-BS.2076/en) 和 [BS.2125](https://www.itu.int/rec/R-REC-BS.2125/en) 定义；BW64 见 [BS.2088-2](https://www.itu.int/rec/R-REC-BS.2088-2-202511-I/en)。IAMF 与 OAR 的规范分别见 [IAMF v2.0.0](https://aomediacodec.github.io/iamf/v2.0.0.html) 和 [OAR v1.0.0](https://aomedia.org/specifications/oar/1.0.0/)。

## 实施顺序

| 顺序 | 首个交付范围 | 完成门槛 |
| --- | --- | --- |
| P0 | ADM/BW64 点对象与 DirectSpeakers 子集 | programme 选择、TrackUID 到实际 PCM 的绑定、精确 block 时间、分块与 seek 一致、独立渲染对照、可迁移 C++ SDK |
| P0 | 既有 JOC 与公共接口稳定性 | 新格式构建保留旧 C ABI、旧算法与布局行为；独立宿主和安装消费通过 |
| P1.1 | IAMF v2 的对象信号与 OAR 接口 | 一个具名对象子集交付渲染前元素信号、原生参数与时间；与独立信号及目标 PCM 分别比较 |
| P1.2 | 耳机输出 profile | 真实两耳脉冲响应、具名算法、延迟和尾部；分别验证静态、运动与头部坐标 |
| P1.3 | 有实际输入适配器的 HOA 元素 | 从一阶 ACN/SN3D 开始，验证系数身份、极性、归一化、旋转及真实扬声器/耳机输出 |
| P2 | S-ADM 帧序列 | 元数据帧和 PCM 同步、状态保持、重同步；运输方式逐个验收 |
| P2 | TrueHD 对象适配 | 第四 presentation 的源信号、对象绑定、OAMD/ISF、时钟与随机访问 |
| P2 | MPEG-H 与 DTS:X 具体工具集 | 足够的渲染前接口、明确使用条件的素材、独立信号/元数据/目标 PCM 证据 |

P0 的 ADM 接口采用独立的实验性 C++ 组件。现有 C ABI 1.1 保持其既定能力；后续 C 接口扩展由已经验证的消费合同决定。

## 各方向的实现接点

### ADM/BW64

固定 EBU libadm 负责定义与引用图，libbw64 负责容器和整数 PCM；namespace-aware XML 前端与精确源时间投影补足实际读取需求。OOA 按选择后的对象路径与 pack 实例建立信号绑定，再交付现有 `SceneFrame` 和具名 renderer。

验收同时观察原始 PCM、TrackUID/CHNA 身份、对象活动区间和逐扬声器输出。相同 channel 定义可以由不同轨道实例使用，源时间也可能落在两个采样之间。单独解析出字段只能证明模型读取，实际播放需要把这些关系接通。[libadm](https://github.com/ebu/libadm/tree/1f3e87dc37736ed42104969f00b6c4cbd43221e6) · [libbw64 候选快照](https://github.com/ebu/libbw64/tree/d3dae5c74deada286994c8a4c2a03edd82d65589) · [ADM renderer 规范](https://www.itu.int/rec/R-REC-BS.2127-1-202311-I/en)

### IAMF 与 OAR

`libiamf` v2.0.1 和 `iamf-tools` v4.0.0 的公开 decoder 接口交付目标布局 PCM。OOA 的对象适配还需要元素重构完成、空间渲染开始之前的独立 PCM 与参数边界。首先评估可维护的上游接点或小型固定补丁，复用已有 codec 和重构过程。[libiamf C 接口](https://github.com/AOMediaCodec/libiamf/blob/v2.0.1/code/include/IAMF_decoder.h) · [iamf-tools decoder 接口](https://github.com/AOMediaCodec/iamf-tools/blob/v4.0.0/iamf/include/iamf_tools/iamf_decoder_interface.h)

OAR v1.0.0 的 C 接口可以直接接收音频元素 PCM、位置和增益，再生成扬声器或双耳 PCM。ROAR v1.1.0 是另一个候选实现，具有自己的元数据粒度、尾部和限幅器合同。应选择一个后端建立首个可重复输出，再单独比较其他实现。IAMF 格式支持和 OAR 渲染支持分别登记。首个后端的评估、版本选择与固定配方见[IAMF 与 OAR 格式范围](formats/iamf-oar.md)：libiamf 2.0.1 的 presentation 接点在 OAR 渲染之前交付元素 PCM 与参数子块，libiamf 与渲染模块共用 libiamf 子模块提交的同一份 liboar。[OAR C API](https://github.com/AOMediaCodec/oar/blob/v1.0.0/include/oar.h) · [ROAR API](https://github.com/AOMediaCodec/roar/blob/v1.1.0/include/roar.h)

### 耳机与声场

耳机 profile 记录所用 HRTF/BRIR 数据、采样率、延迟、尾部与坐标语义。OAR 可作为元素接口候选，BEAR 可作为 ADM 双耳路径候选。音频数据的使用与分发条件跟随具体资产归档。[BEAR](https://github.com/ebu/bear/tree/6127e897b941211051c2ad135ee09b00be2e6ae0) · [EBU Tech 3396](https://tech.ebu.ch/publications/tech3396)

HOA 类型随实际 ADM 或 IAMF 适配器进入模型，逐路保存 order/degree、顺序、归一化与源 PCM。先对四路一阶系数单独激励，检查已知方向和旋转，再扩展阶数与 profile。当前 OOA 私有 libear 构建裁去了未消费的 HOA 组件；启用新的声场路径需要独立的依赖与数据审查。

### 其他载体

TrueHD 已有 `truehdd` 的原生信号及 OAMD 候选入口。MPEG-H 的公开 `mpeghdec` 接口目前以目标 PCM 和交互信息为主。DTS:X 已有社区 `dca` 与 SpatialAudioBridge 的特定无损 presentation 路径。三者都需要分别核对来源身份、码流工具、时间和参考输出；源代码存在与可声明支持之间保留清晰的验收阶段。[truehdd](https://github.com/truehdd/truehdd/blob/0.6.3/truehd/README.md) · [mpeghdec](https://github.com/Fraunhofer-IIS/mpeghdec/tree/r4.0.1) · [dca](https://github.com/harletty/harletty-bridge/tree/a717bae441b116485f0254603dc20a6ede65d8c6/dca) · [SpatialAudioBridge 验证](https://github.com/kristofferR/SpatialAudioBridge/blob/2.0.1/docs/validation.md)

## 统一验收方法

每个适配器提交固定来源和依赖、输入 profile、逐信号身份、精确时间、已应用增益、未执行语义及独立消费者。测试使用可辨识的自写信号和可合法使用的参考素材，分别检查解码、绑定和空间输出。工作线程资格、公开 C/C++ 接口兼容、实时执行资格和设备播放各自记录。

依赖的开源许可、数据使用条件、专利与商标权分别核对。完整生态的扩展由这些可交付边界逐步组成。
