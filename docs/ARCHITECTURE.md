# OpenObjectAudio 顶层架构

文档版本：0.3 设计草案 · 核对日期：2026-12-15

本文定义 libooa 的职责、数据契约和发布门槛。文中的目标接口和处理路径属于设计；当前实现范围见第 12 节。[API_DESIGN.md](API_DESIGN.md) 定义 C ABI 设计基线，[HOST_API.md](HOST_API.md) 记录当前开发预览，[ROADMAP.md](ROADMAP.md) 定义可测交付。

## 1. 定位与范围

OpenObjectAudio 提供可嵌入的对象音频基础库 `libooa` 和使用同一核心的命令行工具 `ooa`。播放器、音频工作站、离线转换工具和研究程序能够独立使用解析、解码、场景检查或空间渲染能力。

长期目标是形成可组合、可验证的对象音频基础设施。首个端到端实现为 E-AC-3 / JOC；每种新增载体分别建立格式、信号、语义与渲染证据。完整性针对明确的标准版本、profile、编码工具、呈现和输出布局定义。

核心使用 C++20，宿主通过版本化 C ABI 或具名实验性 C++ 套件集成。解码与渲染核心处理调用方提供的数据和缓冲区。文件访问和容器 seek 放在可选 I/O 组件，网络、设备时钟、播放状态、设备打开、效果插件和 UI 由宿主管理。Moonwake 是首个集成客户端；JUCE 和其声道枚举保持在宿主适配层。

首期交付包含静态选择的适配器和直接函数调用。动态插件发现、第三方二进制插件 ABI、通用任务调度器和运行时服务注册留待真实使用需求出现后评估。

## 2. 设计选择

| 方案 | 成本与适用性 | 决策 |
| --- | --- | --- |
| 单一 JOC 解码与固定扬声器输出接口 | 原型短，载体、对象绑定和渲染生命周期相互耦合；场景导出和其他载体需要拆分 | 保留为集成示例形态 |
| 共享场景核心、格式适配器、独立渲染器、薄 CLI | 需要明确中间表示和所有权；宿主能够组合已有 demux、decoder 和渲染工作线程 | 采用 |
| 首期建立完整动态插件生态 | 增加加载、版本、生命周期和跨插件所有权协议；目前只有一个首发载体 | 待多个独立分发适配器形成后评估 |

共享核心承载时间、信号身份、不可变帧、布局和诊断。格式差异留在适配器，渲染器声明自己能够解释的语义。共享模型采用有类型的基础表示，并保留原生元数据；把所有格式压成位置加增益会丢失呈现与渲染规则。

## 3. 模块和依赖方向

```mermaid
flowchart TD
    H[宿主或 ooa CLI] --> F[可选容器与文件适配]
    H --> C[版本化 C API]
    F --> C
    C --> D[Decoder session]
    C --> A[可选 ADM Reader]
    H --> E[实验性 ADM C++ SDK]
    E --> A
    A --> X[BW64 PCM 与 ADM 来源投影]
    X --> S
    D --> P[载体 framing 与原生元数据解析]
    P --> B[基础 codec 适配]
    P --> U[DTS-UHD 目录与对象元数据]
    P --> T[DTS-HD 固定高度与逐点折叠]
    U --> V[原生 XLL 波形解码]
    T --> V
    P --> LBR[原生 Express 音调、残差与低频合成]
    LBR -->|原始声道床| S
    P --> CoreSynth[原生 Core 子带解码与合成]
    CoreSynth -->|Core 声道| S
    CoreSynth -->|定点参考| XLLBed[原生 XLL 兼容床]
    V --> XLLBed
    XLLBed --> W
    XLLBed --> S
    T --> W[DTS-HD 逆折叠]
    V --> W
    B -->|5.1 或 7.1 兼容床| W
    W --> S
    U --> UHDScene[声道床、点对象、声场与布局混音]
    V --> UHDScene
    UHDScene --> S
    B --> J[JOC 信号重构]
    P --> J
    P --> S[格式语义绑定]
    J --> S
    S --> M[不可变 SceneFrame]
    C --> R[Renderer session]
    M --> R
    R --> O[带扬声器身份的 PCM]
    O --> H
    K[时间 身份 布局 诊断] --> D
    K --> M
    K --> R
```

图中为数据流。源码依赖遵循下表；底层组件通过返回值交付数据。

| 模块 | 职责 | 允许依赖 | 所有状态 |
| --- | --- | --- | --- |
| `core` | rational 时间、ID、缓冲视图、诊断、资源限制 | 标准库 | 小型值对象 |
| `scene` | 信号引用、元素描述、帧内定时更新、帧生命周期 | `core` | 不可变帧与创建器 |
| `geometry` | 物理坐标、扬声器身份、布局验证、纯排列 | `core` | 不可变布局 |
| `formats/eac3` | 同步帧、AU 分组、BSI、EMDF、OAMD/JOC payload 定界 | `core` | framing 缓冲、原生语法状态 |
| `codecs/eac3` | 基础 E-AC-3 PCM、原始声道顺序、codec 延迟与增益状态 | `core`、选定 codec 后端 | codec 历史和输出队列 |
| [MPEG-H FD](formats/mpegh-main.md) | SCE、CPE 与 LFE 的频域算术解码、[低延迟 OAM](formats/mpegh-main.md#低延迟对象元数据)、M/S、[预测立体声](formats/mpegh-main.md#预测立体声)、TNS、正弦与 KBD 长短窗合成、预卷和逐帧裁剪 | MHAS、libxaac 只读频谱表、双精度 KISS FFT | 声道组按 CICP 顺序绑定，后续对象组按组内信号编号绑定。对象时序保留在未裁剪 AU 中。[扩散端点](formats/mpegh-main.md#对象扩散)按对象更新序号交付，场景转换时映射成极坐标尺寸。[一至三阶声场](formats/mpegh-main.md#固定环境声场)在核心合成后按传输槽还原增益，变换为 ACN/N3D 再裁剪。[Huffman 标量向量](formats/mpegh-main.md#huffman-标量向量)按传输槽与 ACN 保存上一帧的目标权重。[码本量化向量](formats/mpegh-main.md#码本量化向量)先合成全阶权重，应用环境分量掩码后再更新同一份预测历史。[可变环境分配](formats/mpegh-main.md#可变环境分配)按 ACN 选择当帧分量。[向量合成](formats/mpegh-main.md#标量量化向量)按传输槽追踪向量头、前后权重与交接窗口。[方向型声场](formats/mpegh-main.md#方向与环境混合声场)先合成传输槽，再从末尾向前展开到输出分量，避免覆盖尚未读取的样本。[全带空间预测](formats/mpegh-main.md#全带空间预测)按传输槽保留前后两帧的预测列，在 ACN 域完成环境分量交接。二、三阶重构与 AllRAD 扬声器解码共用[实球谐递推](../src/hoa_basis.hpp)。[场景交互](formats/mpegh-main.md#场景交互)将元数据 ID 绑定到恢复顺序后的信号，只对合成结果施加组增益。位置控制保留已调整的上一目标，预测继续使用原始 OAM 码。所有声道共用样本时钟和 FFT 计划，分别保留窗形、尾沿、量化上下文和合成重叠。整帧通过校验后统一提交 |
| [AC-4 ASF](formats/ac4.md#simpleasf-解码) | Part 1 内联声道及 [Part 2 单组声道](formats/ac4.md#part-2-声道组)的单声道、立体声、5.0、5.1、7.0 和 7.1 频谱、噪声填充、变长窗合成与重采样 | AC-4 目录、ETSI 码表、双精度 KISS FFT | 每轨重叠历史、呈现与音频各自的 DRC 配置、滤波前瞻及待交付 AU 的身份。C 宿主和码流工具复用解码器 |
| [AC-4 呈现选择](formats/ac4.md#选择呈现) | 按当前 TOC 匹配 ID 或序号，[内嵌呈现](formats/ac4.md#内嵌呈现)按内层版本选择分组语法，文件入口先解析 DSI v1 | AC-4 帧目录与 MP4 样本描述 | 节目标识、音频与元数据预测来源、首片目录 |
| [AC-4 多节目回放](HOST_API.md#ac-4-多节目切换) | 同一目录驱动各路独立解码，以最慢编码帧对齐交付，按 ID 选择输出 | AC-4 单节目读取器 | 每个节目独立的音频与对象历史、待交付块、所选 ID |
| [AC-4 分片](formats/ac4.md#分片对象解码) | 按物理索引重组音频与组 OAMD，编码帧驱动变换和 QMF，传输帧驱动重采样 | AC-4 目录和分片组装器 | 首片呈现、各子流字节、传输相位与源区间 |
| [AC-4 A-JOC](formats/ac4-ajoc.md) | 静态与自适应下混、可变列数的干湿声矩阵、逐对象合成和 OAMD 定时交付。时序可来自单独的[组子流](formats/ac4-oamd.md#a-joc-组时序)。自适应 Core 在同一 QMF 时间轴上旁通矩阵 | ASF、Part 1 与 Part 2 码表、QMF 滤波器组 | 各路保留预测、去相关和合成状态。LFE 独立通过滤波器组。QMF 与重采样器共用前瞻，按原 AU 排队交付 PCM、来源与对象更新，拼接先排空旧段 |
| [AC-4 直接对象](formats/ac4-oamd.md) | Part 2 单组对象波形、独立子流 OAMD、定时更新。直接对象与 A-JOC 的[扩展位置](formats/ac4-oamd.md#扩展精度位置)共用标准网格预测。坐标、分区、发散、三轴宽度、屏幕与距离参数按对象分别保留。直接对象和 A-JOC 共用[空间增益计算](formats/ac4-scene.md#对象宽度)。可选与自适应 Core 共用的 QMF 分析与合成 | ASF 合成、对象元数据、可选 [Cartesian 场景消费](formats/ac4-scene.md) | 信号次序、属性历史与重采样预读同步。核心定义具名布局。在播放端依次执行[屏幕映射](formats/ac4-scene.md#屏幕锚定)、分区筛选和 Cartesian 声像计算，渲染端保留各信号的前后扬声器增益 |
| DTS 分帧和原生扩展 | Core、ExSS、XLL、DTS-UHD 分帧，固定高度、单层或双层对象波形、位置与折叠系数 | 核心位读取器和格式字段 | 帧边界、预测历史、声道组 |
| [DTS-UHD ACE](formats/dts-uhd.md) | 完整声道混合的 FTOC、声道掩码、流集与独立波形恢复 | 共享 MP4 索引、位读取器、TS 103 491 数值表、双精度 KISS FFT | 按流保存预测、合成与前瞻状态。文件工具将 `udts` 掩码交给 C 读取器，宿主与码流工具共用声道绑定规则。[ACE 和 XLL](../src/dts/uhd_rem_mix.hpp)共用矩阵展开与平滑系数换算，分别处理源行序与增益。宿主将前瞻中的混音、AU 位置与统计随对应 PCM 一起交付 |
| DTS-UHD 对象解码 | 单流多呈现目录、按呈现独立维护的元数据历史、节目或对象与组选择、独立 XLL 源、波形到声道床、点对象和声场的绑定，布局混音系数 | 位读取器、XLL 预测与残差、场景 | 逻辑音频块、对象状态、采样时钟 |
| DTS 声道解码 | 解码兼容床，按声道身份和样本时钟还原固定 7.1.4 或 5.1、7.1.4 床与对象 | DTS 分帧与高度、几何、原生 Core、原生 Express 或共用 FFmpeg 前缀中的 DCA 解码器 | 解码历史、呈现选择、PCM |
| IEC 61937 封装 | 完整 AU 到载波周期 | 帧解析器、TrueHD 时钟 | 载波格式、ExSS 时长、待排空 MAT 周期和可选交付队列 |
| `codecs/joc` | QMF、重构参数和对象信号合成 | `core`、基础 PCM 与定界后的 JOC 数据 | 滤波、插值和重构历史 |
| `adapters/joc_scene` | OAMD 到场景的身份绑定、时序、presentation 与语义记录 | `scene`、原生元数据 | 活跃对象、更新状态、绑定证据 |
| `adm`、可选 BW64 I/O | 源文档、节目选择、pack 分配、轨道身份与精确时间，按块交付 PCM | `scene`、libadm、libbw64、Expat、可选 zlib | 可定位输入、共享定义与谱系、不可变时间线、串行重放索引、逻辑读取位置 |
| `render` | 场景到目标扬声器 PCM，已支持语义的空间处理和增益 | `scene`、`geometry`、选定 renderer 后端 | panner、ramp、滤波和延迟历史 |
| `api` | C ABI、错误转换、能力查询与所有权 | 以上库内模块 | opaque handle |
| `tools/ooa`、可选 `io` | 文件/容器读写、报告、CLI 策略 | 公共 C API、核心同步帧读取器、选定 I/O 库 | 文件句柄、seek 索引、输出事务 |
| 宿主 transport | 线程、预解码队列、取消、时钟、seek、设备和效果链 | 公共 API | 播放生命周期 |

表中的目录是目标职责映射，迁移可随功能实现分批完成。启用 ADM 的 `libooa` 与实验性 C++ 套件的 `libooa_adm` 共享读取器实现，各自链接固定依赖并独立安装。C 接口借用宿主的同步 `read_at` 数据源，向宿主交付独立持有的帧和元数据。C++ 套件接收独占流或打开文件，公共头使用第一方和标准库类型。

`OOA_FFMPEG_PREFIX` 选择唯一的产品 FFmpeg 版本和构建。E-AC-3 兼容解码、DTS DCA 和通用文件解封装按需链接同一套公开库。原生 AC-3 / E-AC-3 后端可单独使用 KISS FFT 构建。两种后端共用节目、增益和元数据处理，具体 PCM 实现由构建配置选择。MPEG-H FD 的[只读频谱表](../third_party/mpegh-aac/README.md)随源码提供。完整 CLI 通过动态加载的 `libooa` 调用 C ABI，文件适配器单独链接静态 `libavformat` 及其依赖。因此两个二进制可以各自包含同版的部分 `libavcodec` 和 `libavutil` 代码。FFmpeg 对象的分配和释放都由创建它的模块负责。原生 DTS 的 `core` 配置可独立于 FFmpeg 构建。IAMF 的 [AAC-LC 多流适配器](../src/aac/iamf.cpp)按音频元素的耦合关系创建解码器。它与 MPEG-H 共用比例因子码、TNS 滤波和合成滤波器组。一个音频元素内的各子流顺序复用 FFT 计划和工作缓冲，按子流保存噪声状态，按声道保存重叠样本和窗形。Opus/AAC 对照测试单独链接参考编解码器。OOA 负责固定高度与 [HD 对象](formats/dts.md#dts-hd-objects-v1)的原生扩展解码和逆折叠。声道解码器对照 XLL 显式位置与 ExSS 布局，按波形身份扣除折叠分量。读取器按波形索引管理目标增益历史。D0 一个声明可绑定多个前方分量，D4 可逐点混用显式系数和位置估算。宿主通过 `hd_declarations`、`hd_fold` 和 `hd_position_mask` 读取对应关系。原始 DTS 帧和 XLL 声道组可独立验证。DTS-UHD 点对象分支由 OOA 读取目录、解码 XLL 和匹配逻辑信号，独立于 FFmpeg。两个分支在 `SceneFrame` 层汇合，宿主沿用原有帧引用和渲染接口。

[原生音轨索引](../src/container/audio_file.hpp)以文件偏移和长度引用音频包。ISO 读取器复用样本表和分片索引，Matroska 读取器保留 Block、分帧关系、首包时间及有符号裁剪量。[读取器](../src/container/reader.cpp)只在消费音轨时读出压缩数据。提取命令交付完整压缩流，TrueHD 和 E-AC-3 命令在解码后按媒体时钟裁剪 PCM。

[原生 Express](../src/dts/lbr.cpp) 与 Core 各自维护一个节目的解码状态。Express 复用 ExSS 的资产导航、静态字段继承和时长检查。LBR 组件内按块长与校验和分出音调、残差与独立低频。音调和残差使用编码带宽，合成滤波器及低频插值使用输出时钟。内嵌立体声的两个辅助声道提供反量化残差片段，原始声道各自应用增益网格和预测后合成 PCM。工作线程快照复制滤波历史、待合成频谱、预测延迟与噪声生成器状态。宿主通过原有的具名声道场景接口取样。

[原生 XLL 主床](../src/dts/xll_bed.cpp)和 DCA 适配器共用 ExSS 资产选择、静态字段继承与时长校验。工具显式选择 `dts-xll` 时，经公共 XLL 波形解码器恢复每个声道组，再按扬声器身份交织。选择[原生 Core](../src/dts/core.cpp)的读取器按流保存四阶预测与子带合成历史，在整数域为 XLL 提供逐声道参考。可选矢量表由离线合成信号测量，构建时固定摘要。XCh 在主组之后解出后中置。X96 将高频修正加到 Core 子带再做 64 带合成。XLL 的倍频参考在加入 X96 修正前取样。主床先恢复低带的逐声道差值，再按层级撤销各带的下混。双频带信号按原始声道和七个历史值[重建全速 PCM](../src/dts/xll_synthesis.cpp)。[HRA](formats/dts.md#原生-dts-hd-hra) 复用主组的时序与合成器。内嵌和外置 XXCH 共用后环绕解码。XBR 按传输顺序修正 Core 内的全频子带，预测与合成历史按扬声器身份保存。波形合成后逐组撤销嵌入矩阵。通用声道呈现由 DCA 提供兼容床。两者共用[逆折叠](../src/dts/hd_unfold.cpp)和场景绑定，读取器从创建到重置只使用选定的后端。文件解封装留在工具层。

DTS-UHD 读取器持有宿主的 ID 选择。元数据解码器保存码流原有的活动标志和组引用，逐帧先应用选择再展开组。绑定器保留原始 PCM，按活动对象与点索引生成独立元素。声道床与声场的常规平面已含对象增益。绑定器把渲染例外矩阵转换为引用原始平面的[布局混音](rendering.md#按布局替换混音)，统一处理预测、共享和增益。C 帧通过 `dts_frame_info` 交付本帧可选和生效的 ID。绑定器在波形槽位易主时标记增益重置。场景渲染器按实际目标布局选择混音。声道床与 HOA 按元素、原始信号和输出声道持有[矩阵平滑历史](rendering.md#矩阵增益平滑)。点对象在声像器中切换矩阵与位置目标，按位置索引维护同一套扬声器增益。绑定器将增强配置转换为具名扬声器排除集合、吸附角和帧内扩散区间。定位轨道给出单位方向，[物理点几何](rendering.md#物理点几何)另存每个呈现的参考屏幕与分段半径。声像器依据播放屏幕和最终输出布局计算[物理点空间控制](rendering.md#物理点空间控制)，双耳路径先在虚拟扬声器上完成这一计算。

IAMF 和 DTS-UHD 共用 [MP4 索引读取器](../src/container/mp4_index.hpp)，按轨道 ID 解析采样表、媒体时间与分片。IAMF 适配器负责 `iacb` 描述符与预卷组，DTS-UHD 适配器负责 `udts`、同步点和访问单元边界。CLI 通过现有 DTS C 接口逐包解码，DTS-UHD、DTS-HD 和 TrueHD 共用编辑区间到 PCM 样本的换算。

DTS-HD 和 TrueHD 共享 [Matroska 与 MP4 时间轴](../src/cli/timed_audio.cpp)及[分包文件寻址](../src/cli/packet_seek_source.hpp)。格式适配器提供单包样本数、访问单元边界和时钟。时间轴按整块分配裁剪量，在连续解码和滤波后选择可听样本。[XLL 缓冲器](../src/dts/xll_buffer.cpp)按 ExSS 同步偏移和延迟调度每个无损帧。Core 合成与对象绑定以交付 AU 的时钟推进。原生 DTS-HD 在同一个 AU 边界保存解码器和渲染器，快照只复制后续解码需要的缓冲字节。恢复点包括四阶预测、合成滤波、静态映射、各点位置历史和渲染延迟。DCA 和 ABI 1.17 的原生读取器由索引分开记录渲染检查点与解码起点，通过预卷恢复解码历史。

DTS-UHD 的[宿主索引](../include/ooa/dts_seek.hpp)在完整访问单元边界同时保存解码与场景渲染状态。读取器负责逻辑块和对象预测，渲染器负责各对象的扬声器增益与双耳滤波历史。不可变布局在副本间共享，恢复后按需创建独立计算器。静态双耳检查点只保存有数据的完整声道块、当前未满块和待交付输出，按原环形缓冲位置恢复。开启[头姿快照](HOST_API.md#双耳头姿快照)后，渲染器保留各滤波器共同使用的块边界姿态。索引的检查点共享预排的只读头姿轨迹，各自维护当前插值位置。文件读取与编辑时间轴由宿主管理。

`ooa_transport_host` 使用独立的[传输 ABI](TRANSPORT_API.md)。发送端将已划分的访问单元封装为压缩载波。接收端把连续的 DTS Type IV 载波重组为物理访问单元并报告载波时钟。宿主在工作线程把压缩字节交给 `libooa`，分别管理传输和解码状态。启用队列后，工作线程发布整批周期并回收缓冲，单一消费线程按载波帧复制已发布的数据。`ooa hdmi` 负责平台查询，独立静态库 [OOA::coreaudio_ac3](formats/hdmi.md#macos-iec-输出适配器) 和 [OOA::wasapi](formats/wasapi.md) 由宿主按需链接。离线载波检查与描述符生成可独立运行。

### 3.1 JOC 的首条处理路径

ETSI TS 103 420 V1.2.1 将基础 E-AC-3、QMF/JOC 重构、OAMD 和带时间的对象输出分别描述；第 8.1 节要求提供相关独立与依赖子流的解码音频以及元数据 payload。[ETSI TS 103 420](https://www.etsi.org/deliver/etsi_ts/103400_103499/103420/01.02.01_60/ts_103420v010201p.pdf)

据此，基础 codec 适配器必须满足：所选子流完整、声道身份明确、PCM 时间准确、重构输入的增益基准已知。基础 PCM 解码成功只能提升基础解码阶段的状态。

OOA 解析原始同步帧的 BSI 和音频块语法，确定 EMDF 在 auxdata 或 skipfld 中的位区间。每个编码源通过原生合成器或 `libavcodec` 公开接口独立解码，OOA 负责节目选择、声道映射、增益与历史状态。元数据和 PCM 共用原始访问单元的时间与来源。[ETSI TS 102 366 H.1](https://www.etsi.org/deliver/etsi_ts/102300_102399/102366/01.04.01_60/ts_102366v010401p.pdf)

初步后端探针已在公开样本的 audblk skip field 观察到非字节对齐 EMDF，具体实验见 [DECODER_INTEGRATION.md](DECODER_INTEGRATION.md)。成熟后端已维护的音频语法位置适合提供受控导出 hook；OOA 保留源 bit 范围和归一后的 payload，将完整音频语法状态继续交给基础后端。补丁的维护范围、许可、版本和失效条件纳入依赖准入。

JOC 重构输出 `SignalId → PCM`；绑定器依据载体规则把重构信号与元数据元素关联。TS 103 420 的对象 essence 与对应定时 metadata 接口为规范实现提供语义合同；对象索引、LFE bypass、bed/ISF/dynamic 类别和时间组合的推导须落实为独立可辨识向量。对象数量仅提供结构条件。规范范围的绑定正确性、真实节目兼容性和外部 renderer 等价性分别记录；外部实现的保守策略只代表该实现的证据范围。[ETSI TS 103 420 §4.4、§6.4.2、§6.6.6](https://www.etsi.org/deliver/etsi_ts/103400_103499/103420/01.02.01_60/ts_103420v010201p.pdf)

JOC场景呈现消费重构后的非LFE对象essence及已确认的LFE bypass。基础E-AC-3是重构输入的对象downmix；普通bed对象同样由对应重构信号驱动。基础5.1/7.1呈现与完整JOC场景是可选输出路径，绑定器和renderer保持每份贡献只有一次消费。按speaker label取基础PCM或把基础呈现再叠加到重构场景会改变信号，纳入故障注入检测。

严格路径在本实现的绑定条件尚未满足时停止于诊断输出，基础声道回退作为显式选择的呈现提供。独立规范向量可建立规范语义证据，真实 profile 的回归和独立端到端对照进一步界定发布范围。

### 3.2 适配器扩展条件

| 方向 | 复用边界 | 新增适配器必须解决的内容 |
| --- | --- | --- |
| ADM / BW64 | `scene`、时间与 renderer | TrackUID/pack/channel 关系、DirectSpeakers/Objects/HOA、programme 选择、block 时间与属性；BW64 I/O 独立 |
| IAMF | 基础 codec、信号组、呈现选择与 renderer | OBU、描述符、子流重构、参数、mix presentation、裁剪；固定具体 IAMF profile/version |
| MPEG-H | 时间、signal group、元素与呈现 | 特定 transport/profile、对象/声道/HOA、交互与 loudness 规则；解码依赖和分发条件另立门槛 |
| TrueHD 对象音频 | 原生元数据保留、信号绑定与 renderer | [FBA 解析器](formats/truehd.md)提供子流边界、时钟和呈现依赖。工作线程按所选呈现的子流掩码还原源列，仅应用最终矩阵。第四呈现按槽位顺序交付 PCM，绑定同一 AU 的 Evolution v0 / OAMD 声明。按展开的输出时钟调度增益矩阵，与 JOC 共用增益计算与插值。工作线程副本保留解码历史、未完成的 AU 与待生效事件。启用双耳快照时，宿主按需从有限的时域块恢复卷积状态。文件层单独映射编码位置与多段编辑后的可听时间 |

ADM 的基础标准为 BS.2076-3；其 renderer 语义另见 BS.2127-1。[ITU BS.2076-3](https://www.itu.int/rec/R-REC-BS.2076-3-202502-I/en)、[ITU BS.2127-1](https://www.itu.int/rec/R-REC-BS.2127-1-202311-I)

IAMF v2.0.0 的模型包含 channel、scene、object audio elements，解码、元素重构、渲染和混音分别定义；这些能力需要按版本检查。[AOMedia IAMF v2.0.0](https://aomediacodec.github.io/iamf/v2.0.0.html) MPEG-H 的公开 ATSC 系统规范同样涉及 channel、object 与 HOA。[ATSC A/342 Part 3](https://www.atsc.org/wp-content/uploads/2021/03/A342-2021-Part-3-MPEG-H.pdf)

上述方向构成模型约束与扩展位置，交付范围由路线图阶段准入决定。TrueHD 检查器按公开码流规范独立实现，解码后端的准入依据是逐列信号与定时参考。

## 4. 最小数据模型

| 实体 | 含义与边界 |
| --- | --- |
| `StreamEpoch` | 一段连续、配置兼容的解码时间轴；reset/seek 建立新 epoch |
| `PresentationId` | 所选节目/混音呈现；创建时的selector表达宿主选择，格式适配器提供默认规则和原生ID映射 |
| `ElementId` | 场景中的 bed、object 或 HOA 等元素身份，在 epoch 内稳定 |
| `ObjectId` | object 元素的 ElementId 的语义名称，共用同一身份值 |
| `SignalId` | 解码或重构后的一路逻辑音频信号，在 epoch 内稳定 |
| `AudioBlock` | 同一采样率和区间内的 PCM planes，plane 是本块存储序号 |
| `SignalBinding` | 把元素需要的信号引用映射到本帧 AudioBlock；附绑定状态与来源 |
| `SceneFrame` | 时间区间、PCM、起点状态、定时更新、完整性和原生元数据的不可变聚合 |
| `SpeakerLayout` | 输出通道顺序、每路角色/稳定身份、位置、LFE 标志与布局版本 |

`ObjectId`、`SignalId` 和 PCM plane index 各自独立。改变 PCM 存储顺序保持对象身份；同一对象在后续帧中可以引用不同的存储 plane。只有载体证明了绑定关系，SceneFrame 才暴露可渲染的对象绑定。

重构对象代表码流中的重构音频实体。编码器可能做过分组、合并或有损编码；原作者 stem 身份仅在素材显式提供且映射得到保留时成立。

首个 E-AC-3 选择器支持 default 与原生 independent substream ID 0…7，每个 session 交付一个已选节目及其按顺序排列的至多八个 dependent，基础 PCM 保留最多 16 个具名位置。default 指向 Programme 1；不可用或超出实现范围的选择有明确错误。动态选择通过新 session/epoch 与 preroll 完成。具体规则见 [API_DESIGN.md](API_DESIGN.md)。

### 4.1 三类元素

- **DirectSpeakers / bed**：一个元素引用多路信号，各路具有 speaker label 或明确几何、LFE 语义与路由要求。bed instance 和布局成为数据的一部分。
- **Object**：元素引用一组信号，并附位置、增益和有类型的渲染属性。首个 JOC profile 可限制为单声道对象，模型保留 signal group，其他格式按自身规则校验。
- **HOA**：元素引用球谐系数信号组，携带 order、degree/channel ordering、normalization 和适用坐标。缺少这些信息时保留原始字段并报告无法完整解释。

同一信号可以在不同可选 presentation 中被引用。当前已选 presentation 中的重复消费必须有明确的混音语义；绑定器检查真正的重复贡献，避免把所有多引用一概判成错误。初始 C++ `ObjectTrack.pcm_channel` 的一对一约束仅服务当前合成原型。

### 4.2 语义保留

SceneFrame 提供两层信息：公共模型中已解释的有类型属性，以及带命名空间、原生版本、作用域、时间区间和长度的原生字段/payload。源定位保留AU与精确bit范围，归一payload保留有效bit数和padding规则。未知字段的保留遵循真实载体边界和配置的内存限制。

保留原始字节、成功解析、语义可映射、renderer 可执行是四项独立事实。每次转换记录已映射、保留未解释和丢失的字段。严格导出要求目标格式能够表达必要语义；允许降级时生成显式损失报告。

API 首期提供已消费的属性类型；新增属性在有真实 adapter、renderer 或检查工具消费者时加入。原生 payload 通过只读 blob 访问，核心保持声明式数据处理。

## 5. 流式场景、时间和内存

### 5.1 SceneFrame 边界

每个 SceneFrame 包含半开区间 `[start_sample, start_sample + sample_count)`，起点的有效场景状态，以及在区间内生效的更新。跨帧 ramp 携带原始起点、终点、曲线和必要的历史状态，分帧保持同一运动结果。恰好落在区间末端的更新归属下一帧。

解析器可以接收增量 metadata；绑定器在解码工作线程积累活跃状态，生成自包含的帧描述。renderer 从 frame 的起点状态恢复元数据上下文，同时维持自己的 DSP 历史。对象新增、停用、移除与重新使用 ID 的规则由 epoch 和适配器明确约束。

公共 SceneFrame 无需保存整曲轨迹。内存由压缩输入窗口、codec 状态、活跃元素、有限更新窗口、PCM 队列和宿主持有帧决定。每个有界队列具有 backpressure；达到配置上限返回资源限制或待消费状态。离线工具按需把长时间索引与报告写盘。

### 5.2 时间表示

- 输入 packet 保存整数 PTS/DTS 与 rational time base：`seconds = ticks × num / den`。时间未知使用独立有效标志。
- 解码 PCM 使用有符号 64 位 sample position 和整数 sample rate；负值可表示 preroll。每个连续配置段具有从 sample zero 到媒体 rational 时间的映射。
- metadata 时间先保留原始精度，再按格式规则映射到 sample 边界。格式未指定而必须离散化时，采用“在时间点及其后第一个 sample 生效”的 ceil 规则，并报告非精确映射。
- rescale 使用检查溢出的整数运算，逐区间计算边界。持续时间累计以 sample 数为准，避免逐帧浮点舍入漂移。
- 采样率或必要 codec 配置变化通过 configuration boundary 事件交付，decoder 保留已接受的边界后输入，等待宿主配置 renderer 并确认新 epoch。第一版 renderer 输入输出同采样率；设备重采样位于宿主。

### 5.3 延迟与裁剪

分别报告：内容的媒体时间、codec/JOC/renderer 的信号延迟、输出可用所需的 lookahead、起始 priming、末尾 padding 与 drain tail。各字段标注已知、待确定或无法确定及其来源。

信号延迟影响 PCM 与 metadata 对齐；计算等待时间影响何时可拉取输出。二者分别计量。帧的 `codec_valid_offset/codec_valid_count` 只描述库从 codec 证据确定的区间，附来源和已知程度。原始样本位置保留；raw elementary stream 的真实内容终点可为 unknown。

第一版由宿主/CLI持有容器trim和edit list，decoder与renderer继续处理维持状态所需的preroll/padding。渲染结果提供到源sample的映射，宿主将codec有效区间与容器内容区间、seek区间求交后消费。重复来源按同一sample边界合并，最终裁剪只执行一次；复杂edit list由宿主形成多个输出片段。未知内容长度的导出保留decoded extent并明确报告unknown。

多条并行支路在合流前对齐；端到端延迟根据实际路径计算。调度队列长度和设备缓冲延迟由宿主另行统计。

### 5.4 reset 与 seek

宿主拥有容器 seek 和队列失效。执行顺序为：停止投递旧 epoch → decoder reset → renderer reset → 废弃旧队列 → 从已知随机访问位置送入 preroll → 按目标 sample 选择有效输出。

decoder reset 清除 framing、codec、QMF、重构、绑定和 pending metadata 状态；renderer reset 清除 ramp 与滤波历史。宿主同时清理其 PCM 队列。已经交给宿主的不可变帧继续有效，但其 epoch 标记使宿主能够拒绝过期播放。

格式适配器提供随机访问要求与已知 preroll 信息。精确 seek 的成立条件是同步点、足够历史和完整 metadata 状态；条件不足时返回 approximate/unsupported 结果，交由宿主选择策略。

## 6. 坐标、布局与渲染

### 6.1 坐标类型

物理几何采用右手坐标：x 向右、y 向前、z 向上，距离单位在 layout/context 中明确。物理 polar 的 azimuth 向左为正，elevation 向上为正；物理 spherical 与 Cartesian 可直接换算。

ADM Cartesian/cube、ADM polar、OAMD room/screen/speaker anchoring 保持不同类型。源 reference context 随 SceneFrame 的有效状态保留；目标 room/screen context 由宿主在 renderer 创建时提供并深拷贝。转换器按来源标准使用必要的原点、尺寸、单位和参考关系，记录默认值来源和转换范围。通用三角函数只用于物理坐标换算。

输入字段按已支持profile消费。物理点源只需物理几何；screen/room语义要求对应上下文，缺失时采用profile明确规定的默认值或返回unsupported。更换目标上下文通过新renderer及所需preroll完成，解码状态保持独立。

ADM cube 到 polar 的感知转换属于 BS.2127 的独立规则；OAMD→ADM 在 TS 103 420 Annex B 中属于 informative 转换。这两条转换路径需要分别验证。[ITU BS.2127-1](https://www.itu.int/rec/R-REC-BS.2127-1-202311-I)、[ETSI TS 103 420](https://www.etsi.org/deliver/etsi_ts/103400_103499/103420/01.02.01_60/ts_103420v010201p.pdf)

### 6.2 SpeakerLayout

输出通道由有序 Speaker 列表定义。每项包含角色、实例身份、nominal/actual position及LFE标志，必要时附源标准label。nominal位置可由具名标准/版本/角色推导，actual描述安装几何并独立保留；省略actual时明确采用nominal。预设名称属于便捷构造；实际渲染和宿主映射读取列表。

2、6、8、10 通道对应真实 PCM 缓冲。8 通道既可能是 7.1，也可能是不同高度位置的 5.1.2；两个 5.1.2 布局也可能具有不同 top roles。纯通道排列要求角色与几何一致；改变几何或声道组成进入 renderer/downmix 阶段。

LFE 与低频管理分开表达。低频管理、扬声器距离补偿和设备校准由显式策略或宿主承担。对象的距离属性与物理增益规律按对应 renderer/profile 定义。

### 6.3 Renderer 能力

renderer 接收已绑定 SceneFrame 和明确的输出布局。初始 renderer 只接受其已实现的元素/属性组合；必需属性无法处理时，严格模式返回 unsupported，显式降级模式附损失列表。

`libear` 适合作为 ADM 语义的候选组件，其作者提供 Apache-2.0 许可。[EBU libear 介绍](https://tech.ebu.ch/news/2019/09/easy-nga-implementations-with-c-library-from-bbc-and-irt) 固定版本的具体支持清单、Cartesian 与 screen 等限制见 [rendering.md](rendering.md)，并须通过接入测试核对；对象增益计算器、DSP 部件与完整标准 renderer 分别验收。Python EAR 可作参考测试工具，生产线程能力另行评估。

普通对象 panner、支持 ADM 子集的 renderer 和某一商业格式的等价 renderer分别命名。非零高度输出、主观听感或基础声道相关性均只作为局部观测，完整支持另需语义与参考信号证据。

## 7. 增益、动态范围与响度

每条信号维护可查询的增益处理记录：来源、作用域、时间区间、单位、处理阶段、策略，以及 `applied/pending/unsupported/unknown` 状态。记录覆盖 codec 重构所需增益、dialnorm、DRC、对象增益、presentation mix gain 和宿主音量。

格式适配器定义处理顺序。JOC 的基础输入必须满足重构所要求的增益基准；适配器在使用 backend 前协商可控选项并用已知信号验证。DRC 可能具有非线性和通道相关作用，独立标量的可交换性需要证明。

首期提供两个有明确语义的解码策略：保留动态范围的 reference 策略，以及按已实现标准规则处理的 playback 策略。两者都保留必要的编码重构处理。后端无法提供所请求的增益状态时返回 unsupported policy；已应用的处理保持可见。

renderer 只消费仍待执行的场景增益。已经应用的 dialnorm、DRC 或对象增益继续携带记录，防止后续再次应用。host volume 位于 libooa 输出之后。验证包含单位脉冲、固定幅度、时变增益和切换策略后的连续性。

## 8. 线程与实时边界

decoder session 是宿主工作线程上的同步状态机。单 session 串行调用；不同 session 可以并发。库默认创建零个后台线程，宿主控制调度、取消和预读。

SceneFrame 完成后不可变，可跨线程只读分享。公共 retain/release 允许延后释放；最后一个引用的销毁可能回收内存，交由工作线程处理。render 回调期间由宿主预先持有帧引用。

渲染器的创建、准备、状态推进、重置和销毁由工作线程串行执行。OAMD 扬声器路径支持提前计算矩阵与斜坡。ABI 1.6 的 `renderer_prepare` 产生持有输入的渲染计划，回调只执行 `render_plan_execute`，使用独立槽位与工作线程交接。见[准备与执行](rendering-oamd.md#准备与执行)和[实时路径审计](rendering.md#实时路径审计)。

其他路径由工作线程输出有界 PCM 队列。JOC 耳机路径在该线程将原生 7.1.4 信号按角色送入 liboar。宿主负责消费队列、丢弃过期 epoch 和处理欠载。实际回调时限按目标机器、布局与周期单独测量。

## 9. 错误、部分结果与能力

### 9.1 分开表达操作结果和语义状态

| 类别 | 例子 | 行为 |
| --- | --- | --- |
| 正常流控制 | need input、backpressure、drained | 明确是否接受输入，允许调用方推进状态机 |
| 未知 | 尚未收到配置、无法判断扩展含义 | 保留来源及可用数据，等待证据 |
| 已知且未实现 | 合法 profile/属性尚无实现 | 报 unsupported 与具体 feature；可提供独立基础呈现 |
| 损坏 | 长度越界、非法字段组合、校验失败 | 报 corrupt 与 offset/阶段；恢复遵循同步规则 |
| 资源约束 | 帧或 metadata 超过协商上限 | 报 limit exceeded，维持确定的消费边界 |
| 配置/调用错误 | 顺序错误、缓冲不足、ABI 不兼容 | 返回稳定状态码和所需容量 |

`unknown` 与 `unsupported` 属于不同事实。缺失对象 metadata 时保留基础音频，是否输出由调用方选择的 decode intent 决定。每个输出结果携带阶段报告：carrier、base PCM、reconstruction、binding、rendering。

decoder数据路径失败统一进入需reset的Error状态；已移交帧按引用继续有效。renderer预检失败保持状态，执行中后端/数值失败使本次全块输出失效并进入Error。具体消费量、输出资格和后续操作见[API_DESIGN.md](API_DESIGN.md)的失败表。配置边界以类型化pending描述与config_id确认；EOF作为独立事实在确认前后保留。

### 9.2 三种显式意图

- `inspect`：提取有边界的结构和原生信息，允许部分结果，报告已知程度。
- `base_audio`：请求基础声道呈现，输出真实 channel layout 与实际增益状态。
- `complete_scene`：请求所选 profile 内完整的场景音频与必需语义；未满足条件时返回诊断和失败状态。

渲染阶段另选择 `strict` 或有具体损失清单的降级策略。兼容解析规则按命名、版本和独立测试启用；其成功只报告相应兼容范围。默认 strict 接口具有确定的标准依据。

### 9.3 完整支持判据

“profile 内完整支持”要求：载体与基础 PCM 正确；适用重构工具全部实现；信号与语义绑定明确；全部必需属性和 presentation 规则被 renderer 消费；时序、增益、reset/seek、尾部和布局通过验证；语料矩阵覆盖已声明范围；未知关键字段与隐式降级数量为零。

命令行和 API 使用相同能力记录。项目版本、构建后端版本、格式/profile、采样率、工具集、布局、限制和验证证据构成可查询结果。正式发布时将支持矩阵与测试记录随版本分发。

## 10. 依赖、分发与许可

项目原创代码采用 Apache-2.0。依赖版本、源码来源、构建开关、补丁、许可证、notice 和测试语料许可逐项记录；第三方代码保留原始版权和身份。标准内容按引用使用，实现和测试记录来源。

`libavcodec` 的分发许可由实际构建配置决定；FFmpeg 官方说明多数代码为 LGPL，启用可选 GPL 部分会改变适用范围。[FFmpeg 许可说明](https://ffmpeg.org/legal.html) 选择动态或静态分发前检查最终组合和对应义务，发行清单记录真实 backend。依赖选择与源码版权、codec 专利、商标和产品认证分别处理。

基础库构建允许关闭外部 codec/renderer 适配器，提供纯核心包；完整发行包公开实际功能和依赖清单。开源实现与公开标准构成本项目实现路线。商业 SDK 与付费服务保持在开发依赖之外。

## 11. 安全与可复现性

压缩数据和 metadata 均按不可信输入处理。长度、位读取、索引、整数溢出和语法状态在拥有该输入约定的边界验证；后续内部调用依赖已验证的类型。实际可增长的数据结构设置上限，fuzzer 覆盖解析入口和状态序列。

错误位置使用 stream offset/AU/sample 范围，附阶段与稳定代码；日志由宿主读取诊断后输出。CLI 默认写临时结果并在成功后完成输出，部分诊断文件具有明确状态。处理保持离线可复现，核心无自动下载、联网或代码加载行为。

## 12. 当前实现与待验证决策

仓库当前提供内部 C++ 原型：有界 bit reader、E-AC-3 连续及增量分帧、ISO BMFF AU 结构核验、EMDF/JOC/OAMD 原生解码、物理坐标与源/目标 speaker layout、拥有型 SceneFrame。可选组件包含原生或 FFmpeg 基础 PCM 与 OOA 的元数据解析、QMF 与流式 JOC 信号重构，以及 libear 已知场景直接声 renderer。原生床身份和参考播放位置分别声明。原生信号绑定、有效端点、端到端 DecoderSession、C 函数表和文件 CLI 已接入。完整空间属性、更多载体和稳定宿主交付继续按阶段验证。

ADM/BW64 的 `adm_direct_polar_v1` 已实现原始 PCM 与来源绑定、分数采样时间线和通用场景读取。[C ABI 1.4](HOST_API.md#admbw64-的-c-接口)提供可选读取、seek、绑定元数据和 ADM 原生场景视图。渲染使用通用场景能力。[独立 C++ 套件](../tests/installed_adm/README.md)公开 Reader、SceneFrame、扬声器几何及 EarRenderer 的明确子集，要求匹配的 C++ 工具链并随版本重新编译。其余 C++ 接口继续作为内部原型演进。具体输入和处理范围见 [ADM/BW64 合同](formats/adm-bw64.md)，测试数量和平台范围以对应构建记录为准。

IAMF v2.0.0 与 OAR v1.0.0 由固定的 libiamf 与 liboar 适配：[C ABI 1.3](HOST_API.md#iamfoar-的-c-接口)接收原始描述符与时间单元，选择 mix presentation，导出渲染前元素 PCM、参数与 OAR 渲染结果；C ABI 1.5 另提供解码前的描述符目录与 MP4 中 IAMF 轨的样本表，C++ 套件与 CLI 同样读取 MP4。范围见 [IAMF/OAR 合同](formats/iamf-oar.md)。

| 决策 | 当前方向 | 稳定前所需证据 |
| --- | --- | --- |
| 基础 E-AC-3 后端 | 固定版 libavcodec 及受控补丁 | 完整依赖子流组合、增益、时间及更多真实节目 |
| 首个 JOC profile | 由可分发语料与公开规则确定 | 工具组合及绑定判据；通过后写入明确 profile 清单 |
| 帧与事件边界 | 起点状态 + 区间内更新 | 跨帧 ramp、动态对象生命周期、随机分块等价 |
| PCM 精度 | C ABI 首期 float32 planar | 解码误差预算、重构稳定性、renderer 数值参考 |
| renderer 后端 | 优先复用可验证组件 | 实际支持语义、坐标适配、参考误差、实时审计 |
| C ABI 1 | opaque handles、版本协商、不可变帧 | 两个独立宿主、C 编译、兼容性与生命周期测试 |
| 新格式优先级 | ADM/BW64、S-ADM 帧序列与 IAMF/OAR 已有可选 C 接口。BW64 文件读取器负责 SXML 索引与 PCM 同步，网络接收和解包归宿主 | 按[格式生态](ECOSYSTEM.md)核对实际接口、源信号、时间、渲染与依赖资格 |

以上决策通过各自证据门槛后收敛。1.0 发布承诺的边界以被冻结的 C ABI 和已验证 profile 为准。
