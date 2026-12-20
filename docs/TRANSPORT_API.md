# IEC 61937 封装与分帧交付

`ooa_transport_host` 将完整的压缩音频访问单元（AU）封装为 IEC 61937 数据突发（burst）。C11 宿主使用 `<ooa/transport.h>` 和独立的 ABI 1.4 函数表。宿主可按完整周期接收载波，也可按回调需要的帧数读取。共享库只有一个入口 `ooa_transport_get_api`，可独立于 `libooa` 安装和加载。

宿主负责解封装、划分 AU 和选择输出路径。封装器在工作线程上运行，允许分配内存。它只生成字节流，不打开音频设备。HDMI 接收端能力、实际直通和硬件时序需单独验证。接口范围限于已有编码流，不提供 PCM 解码、对象渲染或 PCM 转 MAT 2.0。

## 安装与链接

从源码根目录构建并显式安装 `transport` 组件。

```sh
cmake -S . -B build -DOOA_BUILD_STREAMS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --target ooa_transport_host
cmake --install build --config Release --component transport --prefix /path/to/sdk
```

宿主配置时将安装前缀加入 `CMAKE_PREFIX_PATH`，在宿主的 CMake 工程中链接目标。

```cmake
find_package(OOATransport CONFIG REQUIRED)
target_link_libraries(player PRIVATE OOA::transport_host)
```

## 输入和载波

每个句柄在创建时选定一种格式。每次 `push` 或 `push_sequence` 提交一个非空、完整的 AU，数据在调用期间有效。

| 格式 | 一个 AU 的内容 | 成功时的载波 |
| --- | --- | --- |
| `OOA_TRANSPORT_AC3` | 单帧 AC-3，或每个子流各六个音频块的 E-AC-3。短帧组合要求主子流块数一致，并从同步边界开始。支持 32、44.1、48 kHz。 | 双通道。AC-3 为源采样率、1,536 帧，E-AC-3 为源采样率的 4 倍、6,144 帧。 |
| `OOA_TRANSPORT_DTS_CORE` | 一个正常 DTS core 帧，含 512、1,024 或 2,048 个采样。支持 14/16 位和两种字节序。 | 双通道，沿用源采样率和帧长。 |
| `create_dts_compatible` | ABI 1.4。每次提交一个完整 DTS AU，按节目编号选择兼容 Core。 | 双通道，每个完整 Core 帧对应一个周期。分片等待期间返回零个周期。 |
| `OOA_TRANSPORT_DTS_HD` | Core 与 ExSS 0、ExSS 内嵌 Core，或实验性的独立 XLL / LBR。512 或 1,024 个基础时钟刻度。 | 八通道，2,048 或 4,096 帧。 |
| `OOA_TRANSPORT_DTS_HD_2CH` | ABI 1.2。相同的 AU 格式，另支持 2,048 和 4,096 个刻度。 | 双通道，2,048 至 16,384 帧。 |
| `create_dts_uhd` | ABI 1.3。完整混音或通用混合的一个物理 AU，首帧须同步。 | 实验性 Type IV profile 1，双通道或八通道，每个 AU 传输 1、2、4 或 8 个周期。 |
| `OOA_TRANSPORT_TRUEHD_MAT` | 一个 TrueHD FBA AU。首个 AU 须含 major sync。保持采样率和流顺序，以首个 `input_timing` 为时钟起点。 | 八通道、3,840 帧。44.1 kHz 系列用 176.4 kHz，48 kHz 系列用 192 kHz。 |

同一条流的载波频率保持固定。E-AC-3 每个同步帧包含的音频块数在 AU 内及相邻 AU 之间保持一致。例如，前一个 AU 包含两个三块帧时，下一 AU 仍须由两个三块帧组成。改变频率或分组前先排空并重置句柄。TrueHD 时钟导致数据重叠或需要插入空周期时，封装器会拒绝该 AU。

封装器按格式检查帧边界和传输字段。JOC 等扩展随压缩负载传递。成功封装仅说明输入满足相应的封装条件。

`ooa_transport_burst.bytes` 含完整前导、负载和填充，按小端 16 位载波字交错排列。`byte_count = carrier_frames × carrier_channels × 2`，周期秒数为 `(double)carrier_frames / carrier_rate_hz`。载波通道数描述传输字排列，与节目声道布局无关。宿主须保持字节原样，避开音量、重采样和 PCM 混音路径。

`pc` 和 `pd` 分别是原始 burst-info 与 length-code。AC-3 和 DTS core 的 `pd` 按位计，E-AC-3 和 TrueHD MAT 按字节计。DTS-HD 的 `pd` 包含包装头及 16 字节对齐填充，排除八字节 IEC 前导。交付整个周期时始终使用 `byte_count`。

## 提取兼容 Core

宿主以最低次版本 4 协商函数表，调用 `create_dts_compatible(presentation, &handle)`。节目编号从零开始，范围为 0 至 7，创建后固定。每次 `push` 提交一个完整 DTS AU。独立 Core 使用节目 0。DTS-HD 按 [TS 102 114 §7.5.2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=101) 读取节目的兼容 Core 声明。节目表取自 AU 内编号最高的子流目录，与解码入口的[跨子流节目](formats/dts.md#跨子流节目)规则一致。兼容 Core 链接和活动掩码使用逻辑资产 ID，即子流编号乘 8 加本地 ID，Core 因此可以位于 ExSS 0 至 3 中的任一子流。子流之间允许 1 至 3 个对齐零字节。资产在相邻 AU 中交换物理顺序时，选择跟随节目。提取时校验各层目录与所选资产的组件头，其他资产的载荷损坏不影响提取。某层省略静态字段时，沿用同一句柄上该子流最近一次的声明，规则见[省略静态字段](formats/dts.md#省略静态字段)。reset 清除这些声明，之后须从各层都带静态目录的 AU 开始。

```sh
ooa_streams pack dts-compatible movie.mkv core.iec --coded-stream 1 --presentation 0
ooa_hdmi --inspect core.iec
```

`--coded-stream` 选容器轨道，`--presentation` 选轨道内的节目。`ooa_streams inspect dts` 在静态目录的 `presentations[].compatible_core` 中列出兼容 Core 的子流和资产编号。内嵌 Core 所在资产的 `core_sync_present` 和 `core_component_bytes` 给出同步状态与组件长度。首片的 `core_sync_distance` 为 1、2、4 或 8，续片为 0。

带独立 Core 子流的输入取原 Core 帧。ExSS 内嵌 Core 按 [TS 102 114 §7.5.3.4](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=114) 的同步距离和每个 AU 声明的组件长度重组。同一帧的各片必须指向同一逻辑资产。收到最后一片时，工作线程核对 Core 帧长和 ExSS 总时长，恢复副本的同步字 `0x7ffe8001`，按完整 Core 帧的样本数选择 IEC 类型 I、II 或 III。C++ 单次函数 `pack_iec61937_dts_compatible` 只接受一个 AU 内的完整 Core。

输出报告 `format=dts`、`core_presentation` 和实际载波时钟。`access_units` 统计输入的物理 AU，`bursts` 统计完整输出周期。例如，48 kHz 的 2,048 样本 Core 分布在四个各含 512 刻度的 48 kHz ExSS AU 中，前面三次 `push` 返回 `OOA_TRANSPORT_OK` 和 `burst_count=0`，第四次返回一个类型 III 周期。此时 `ooa_hdmi --inspect` 从载波中读到一个完整的 Core AU。

节目缺少兼容 Core、分片中断、长度或时钟冲突、周期超出支持范围时，返回 `OOA_TRANSPORT_REJECTED`。例如，4,096 样本 Core 超出类型 I 至 III 的周期范围。接收分片期间遇到流末尾时，`finish` 以输入总字节数报告截断位置。`reset` 丢弃已保存的分片，保留选择的节目编号。

[载波测试](../tests/transport_cli.py)把跨 AU 的 Core 与直接封装同一完整帧的结果逐字节对照，覆盖同步距离 2、4、8 和资产换序。跨子流用例由 ExSS 0 和 ExSS 1 组成，节目分别链接两层的 Core，也覆盖混合节目、同层资产换序、对齐填充、跨 AU 分片和 64 KiB 以上的分块读取。这些用例对照 `pack dts` 直接封装同一 Core 的结果。[C 宿主测试](../tests/transport_host_tests.c)按相同输入核对载波、拒绝位置和 `reset` 后的恢复。故障用例覆盖所选资产损坏、链接缺失或超出掩码、分片中途改换资产和缺少尾片。其中所选资产损坏只拒绝该节目，上层目录损坏使全部节目被拒。逐字节一致只说明封装正确，不说明 Core 能被解码。[外部对照程序](../tests/dts_core_reference.py)将 1,024 和 2,048 样本的自写 Core 各三帧拆为 6 和 12 个 AU，提取的 36,864 个载波字节与 FFmpeg 9.1 `spdif` 直接封装完整帧的结果一致。

[外部测试](../tests/dts_core_reference.py)将 30 条 FFmpeg 编码的 Core 流嵌入 ExSS，20 条在 512 样本周期内可容纳，提取后的 655,360 个 IEC 字节与 FFmpeg 9.1 直接封装原 Core 的结果相同。其余 10 条超出每周期 2,032 字节的载荷上限。

## DTS-HD Type IV

[IEC 61937-5 修订版表 6](https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14/IEC-61937-5-2006-AMD1-2019.pdf#page=6) 定义 Type IV 的周期和模式。DTS-HD 使用 profile 0，每个周期装入一个完整 AU。两种载波都使用基础时钟的四倍，即 128、176.4 或 192 kHz。双通道与八通道描述交错的传输字数，压缩节目的扬声器布局保持原样。

| 每 AU 基础刻度 | 每周期载波帧数 | 八通道 `pc` / 最大 AU 字节数 | 双通道 `pc` / 最大 AU 字节数 |
| ---: | ---: | ---: | ---: |
| 512 | 2,048 | `0x0411` / 32,732 | `0x0211` / 8,156 |
| 1,024 | 4,096 | `0x0511` / 65,500 | `0x0311` / 16,348 |
| 2,048 | 8,192 | — | `0x0411` / 32,732 |
| 4,096 | 16,384 | — | `0x0511` / 65,500 |

带独立 Core 子流的 AU 从正常的大端 16 位 Core 帧开始，按需填零到 32 位边界，随后是一个 ExSS 0。封装器按 Core 的基础采样率和样本数计算周期，并核对 ExSS 时长。Type IV 的[内嵌 Core](formats/dts.md#exss-内嵌-core)要求每个 AU 携带完整 Core 帧，整个 ExSS 作为载荷传输，保留原同步字。无 Core 的独立 ExSS 0 需要首包声明参考时钟和时长，各资产限独立 XLL 或 LBR。省略静态字段的包沿用最近一次有效声明。相关字段见 [ETSI TS 102 114 §7.5.2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=98)。

独立 LBR 按逻辑资产编号核对时长。每份资产首次出现时须带[解码初始化头](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=156)。按[表 9-11](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=163)计算标称样本数，1/3 或 2/3 带宽再按[附录 E.2.2.3.2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=283)增加 50%。仅带同步字或省略同步字的续帧沿用上一 AU 中同一资产的时长。资产中断或 `reset` 后需重新初始化。各资产可用不同采样率，每份时长都须等于 ExSS 周期。任一冲突使整个 AU 返回 `OOA_TRANSPORT_REJECTED`，`error_offset` 指向相关组件起点。

例如 48 kHz 的 Express 扩展帧用 32 kHz 参考时钟计时。4,096 个刻度对应 6,144 个节目样本，双通道载波以 128 kHz 交付 16,384 帧，三者都是 128 ms。超出所选载波容量时，整个 AU 返回 `OOA_TRANSPORT_REJECTED`。变更载波通道数需另建句柄。两种封装均保留跨包 XLL 的原始发送顺序。

仓库中的 `tests/dts_ma_reference.py` 使用 FFmpeg 9.1 的 `spdif` 复用器。带 Core 的 22 组自写输入覆盖三种基础时钟、四种帧长、完整与跨包 XLL，共 1,695,744 个载波字节一致。独立 ExSS 的[外部对照](#独立-exss-与-dts-uhd-的外部对照)使用 FFmpeg 社区提案中的封装器，逐字节核对 XLL 和 LBR 的完整周期。XLL 另与 Kodi 封装器比较。设备映射范围见 [HDMI 与 DisplayPort](formats/hdmi.md)。

## DTS-UHD 多突发

[IEC 61937-5 修订版 §5.3.5.2、表 7](https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14/IEC-61937-5-2006-AMD1-2019.pdf#page=8) 规定 Type IV profile 1 的周期和控制字节。一个序列正好承载一个音频帧。这里的 profile 1 表示传输模式，DTS-UHD 的 Profile 2 和 3 描述编码内容。

宿主以最低次版本 3 协商函数表，调用 `create_dts_uhd(channels, bursts_per_au, delay_factor, &handle)`。通道数为 2 或 8。每帧突发数和延迟因子分别可取 1、2、4 或 8。三个参数在句柄生命周期内固定。每次 `push_sequence` 返回一个 `ooa_transport_sequence`，其中包含整组周期。原有的 `push` 对该句柄返回 `OOA_TRANSPORT_INVALID_ARGUMENT`。结束时仍调用 `finish` 并传入 `ooa_transport_result`，空流或 XLL 仍在等待初始音频时返回错误。

OOA 采用实验性的原始帧映射。[离线对照](#独立-exss-与-dts-uhd-的外部对照)覆盖控制字节、周期、重组后的 AU 和时间戳，并用 FFmpeg 通用 IEC 写入函数核对载波字节。[第三方 IEC 接收测试](#dts-uhd-的-iec-软件接收)验证了突发边界和载荷提取，测试程序按表 7 重组 AU。受测的两个 DTS 专用解包器均与此映射不兼容。原生支持 MBControl 的第三方封装器、重组器和接收机解码仍待验证。

- 帧目录（FTOC）确定物理 AU 边界。完整混音和通用混合分别从首帧识别，预测帧继承相应历史。跨帧预取的 XLL 字节保留发送顺序。
- 载波频率为基础时钟的 4 倍。每个突发的载波帧数为 `4 × 帧刻度 / 突发数`。再乘以 `通道数 / 2` 得到以 IEC 60958 帧计的周期，必须为 512 至 16,384 之间的二次幂。例如 48 kHz、512 刻度、八通道、四突发时，每个周期为 512 个载波帧、2,048 个 IEC 帧，Pc 为 `0x0a11`。
- AU 从 FTOC 首字节开始均分，余数从第一段起逐段多分一个字节。每段至少一个字节，前置一个 MBControl。Pd 计入该控制字节。每周期保留 8 字节前导和至少 8 字节零间隔。奇数长度末字节位于最后一个载波字的高位。
- MBControl 的最高位为零，位 6–5 记录突发数的二进制对数，位 4–2 记录从零开始的序号，位 1–0 按 8、4、2、1 的次序编码延迟因子。按规范计算的名义总延迟为 `帧时长 × (1 + 1 / 延迟因子)`。调用方显式选择因子，设备延迟需实测。

每个物理 AU 的容量上限为 `突发数 × (4 × 每周期 IEC 帧数 − 17)` 字节。选择配置时须计入[提前发送的 XLL 数据](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=66)。例如[预取测试](../tests/transport_cli.py)中，48 kHz 基础时钟、512 刻度、双通道四突发的容量为 8,124 字节。192 kHz 节目的第五个物理 AU 含 8,136 字节，封装器拒绝该 AU。改用双突发后每 AU 的容量为 8,158 字节，前五个 AU 均可传输。

文件工具默认使用八通道、四突发，必须指定 `--delay-factor`。默认构建支持裸流及普通和分片 MP4 的 `dtsx`、`dtsy` 轨。`--coded-stream` 按从零开始的文件轨序号选轨，保留编辑区间外的压缩帧。MP4 样本边界、同步标记、时钟和帧长须与帧目录吻合。

按 [ETSI TS 103 491 附录 F.2、F.3](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=269)，Profile 2（`dtsx`）要求完整声道混音，Profile 3（`dtsy`）可使用完整声道混音或通用混合。[FTOC 的完整混音标志](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=54)表示单个呈现。封装工具支持[表示类型 0](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=254) 的完整声道 ACE 混音，要求 MP4 声道掩码的置位数等于样本条目声明的波形数。这类混音每帧有 1,024 个采样，`dtsx` 使用 48 kHz，`dtsy` 使用 44.1 或 48 kHz。该路径仅检查封装所需的结构，具体扬声器身份、音频解码和对象绑定另行验证。

[DVB 的 DTS-UHD 输出模型](https://www.etsi.org/deliver/etsi_ts/103200_103299/103285/01.03.01_60/ts_103285v010301p.pdf#page=127)包含渲染后转码再通过 HDMI、ARC 或 eARC 传输的路径。这里的多突发模式保留原始 AU，接收端对这种输入的支持需要单独确认。

```sh
build/ooa_streams pack dts-uhd input.dtsuhd output.iec --delay-factor 2 --bursts-per-au 4 --carrier-channels 8
build/ooa_streams pack dts-uhd movie.mp4 track.iec --coded-stream 1 --delay-factor 2 --chunk-frames 257
build/ooa_hdmi --inspect track.iec
```

## 调用和生命周期

1. 将主版本、最低次版本、函数表容量和地址传入 `ooa_transport_get_api`。库写入容量允许的最高完整版本，`abi_minor` 与 `written_size` 描述实际写入的表。原有 1.0 宿主仍收到截至 `destroy` 的 1.0 表。使用队列时最低次版本为 1，使用新增的 DTS-HD 时钟、独立 ExSS 或双通道载波时为 2。1.2 与 1.1 共用相同的函数表布局。1.3 在表尾追加 `create_dts_uhd` 和 `push_sequence`，1.4 追加 `create_dts_compatible`。协商失败时输出表保持原值。
2. 用对应的构造函数创建句柄。一个工作线程依次调用 `push` 和 `finish`。成功的 `push` 消费整个 AU。AC-3、E-AC-3、独立 DTS Core 和 DTS-HD Type IV 每次返回一个周期。提取兼容 Core 时每次返回零或一个周期，TrueHD MAT 每次返回零到两个周期。返回零个周期时继续提交下一个 AU。DTS-UHD 通过 `push_sequence` 提交，其他格式也可使用此函数。
3. 按顺序消费 `bursts[0 .. burst_count)`。宿主持有结果结构，`bytes` 和 `error` 指向库内存，借用至同一句柄下一次 `push`、`push_sequence`、`finish`、`reset` 或 `destroy`。跨调用保存或异步交付前复制所需内容。
4. 流结束时调用一次 `finish`。TrueHD MAT 会填充并返回尚未发出的最后一个周期，空的 TrueHD 流会被拒绝。成功后重复调用返回零个周期。此时继续 `push` 需要先 `reset`。
5. `reset` 保留格式和队列容量，丢弃待输出数据，重置时钟、ExSS 历史和输入字节位置。卸载库之前用创建句柄的函数表调用 `destroy`。

## 按帧读取载波

默认只交付完整周期。首次 `push` 前或 `reset` 后，调用 `prepare_output(handle, capacity_periods)` 启用队列。容量按周期计，零关闭队列。单个 TrueHD AU 最多同时结束两个 MAT 周期，每次提交前须有两个空位，排空尾部最多需要一个。DTS-UHD 每次需为整组突发预留空位。其余格式每次提交需要一个空位。一个周期读完后才释放其位置。

工作线程仍收到相同的借用视图。选择队列输出时，数据只从 `read_output` 交给下游，以免重复播放。一个消费线程可与工作线程并行。读取只复制已发布的完整载波帧，可跨多个周期。缓冲分配和回收由工作线程负责。调用 `prepare_output`、`reset` 或 `destroy` 前先停止两端。

`read_output(handle, dst, capacity_bytes, &delivery)` 按字节接收容量。有数据时至少应容纳一帧，多余的零散字节保留原值。成功时 `byte_count` 可能小于容量，尾部由宿主处理。每次只推进实际交付的 `carrier_frames`。本次首帧从建流或重置后的第零帧起算，时间为 `first_carrier_frame / (double)carrier_rate_hz`。该时钟包括前导与间隔，独立于解码后 PCM 的时钟。

`OOA_TRANSPORT_OK` 表示成功。失败时没有可消费的周期。

| 状态 | 宿主处理 |
| --- | --- |
| `OOA_TRANSPORT_OUTPUT_FULL` | 本次 `push`、`push_sequence` 或 `finish` 保持输入和时钟原样。消费端读出足够周期后，工作线程重试同一次调用。 |
| `OOA_TRANSPORT_NEED_INPUT` | 暂无可读帧，消费端稍后再读。 |
| `OOA_TRANSPORT_END` | `finish` 成功且队列已读完。 |
| `OOA_TRANSPORT_INVALID_ARGUMENT` | 检查格式、必需指针、输入长度和缓冲容量。修正参数后可重试。 |
| `OOA_TRANSPORT_ABI_MISMATCH` | 检查请求版本和表容量。 |
| `OOA_TRANSPORT_REJECTED` | `error` 是以 NUL 结尾的诊断文本。`error_offset` 从创建或重置后的首字节算起，指向出错帧或边界。恢复前先重置。 |
| `OOA_TRANSPORT_INVALID_STATE` | 队列未启用、配置时机错误、结束后继续提交或处理已失败。处理失败后停止读取，重置后从新流边界开始。 |
| `OOA_TRANSPORT_OUT_OF_MEMORY`、`OOA_TRANSPORT_INTERNAL_ERROR` | 创建失败时句柄为空。处理过程中失败时重置或销毁句柄。 |

## C11 示例

下例将已分帧的输入写入宿主打开的二进制文件。最后一次循环排空尾部周期。

```c
#include <ooa/transport.h>
#include <stdio.h>

typedef struct { const uint8_t* bytes; uint32_t size; } access_unit;

int write_stream(FILE* file, uint32_t format, const access_unit* units, size_t count) {
    ooa_transport_api_v1 api;
    ooa_transport* handle;
    if (ooa_transport_get_api(OOA_TRANSPORT_ABI_MAJOR, OOA_TRANSPORT_ABI_MINOR,
                              sizeof(api), &api) != OOA_TRANSPORT_OK)
        return -1;
    if (api.create(format, &handle) != OOA_TRANSPORT_OK) return -1;
    int rc = -1;
    for (size_t i = 0; ; ++i) {
        ooa_transport_result r;
        ooa_transport_status status = i == count
            ? api.finish(handle, &r)
            : api.push(handle, units[i].bytes, units[i].size, &r);
        if (status != OOA_TRANSPORT_OK) {
            if (r.error) fprintf(stderr, "%llu  %s\n", (unsigned long long)r.error_offset, r.error);
            goto done;
        }
        for (uint32_t j = 0; j < r.burst_count; ++j) {
            const ooa_transport_burst* b = &r.bursts[j];
            if (fwrite(b->bytes, 1, b->byte_count, file) != b->byte_count) goto done;
        }
        if (i == count) break;
    }
    rc = 0;
done:
    api.destroy(handle);
    return rc;
}
```

## 文件工具与物理格式

构建树和 `stream-tools` 安装组件的 `ooa_streams pack` 通过以上 C 函数表工作。格式参数为 `ac3`、`eac3`、`dts`、`dts-compatible`、`dts-hd`、`dts-hd-2ch`、`dts-uhd` 或 `truehd`，随后是输入路径和新的输出路径。文件配置可以在末尾指定 [`--coded-stream N`](formats/dts.md#读取容器中的原始轨道)。输出为包含前导、载荷和间隔的完整周期，JSON 报告单位数、周期数、载波率、通道数和文件长度。

```sh
build/ooa_streams pack eac3 tests/c_api_room.ec3 room.iec --chunk-frames 257
build/ooa_hdmi --inspect room.iec
build/ooa_streams pack truehd movie.thd movie.iec
build/ooa_streams pack dts-hd album.dtshd album.iec
build/ooa_streams pack dts-hd-2ch express.mp4 express.iec --coded-stream 1
```

`--chunk-frames N` 通过队列交付，每次最多读取 1 至 65,535 帧。报告增加 `chunk_frames`、成功读取次数 `output_reads` 和总帧数 `carrier_frames`。分块大小只影响读取次数，载波字节保持一致。

- AC-3 和 DTS Core 的 Pd 为有效位数，奇数长度末字节放在最后一个载波字的高位。E-AC-3 以字节计，保留主子流 bsmod 和原有 JOC 数据。短帧从 convsync 或 blkid 边界开始。非零 bsmod 与奇数 DTS 长度可能和 FFmpeg 9.1 的 spdif 封装不同。
- DTS Core 需要留出前导与四个零子帧。512 样本对应 2048 字节载波周期，已占满周期的原始 DTS 帧无法再放入前导。DTS-HD 的容量取决于[载波通道数和帧长](#dts-hd-type-iv)。[IEC 61937-5 修订说明](https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14/IEC-61937-5-2006-AMD1-2019.pdf#page=5)
- TrueHD 使用 [FBA 的 input_timing](https://developer.dolby.com/globalassets/technology/dolby-truehd/dolbytruehdhighlevelbitstreamdescription.pdf#page=20)，按 16 位模时钟定位 AU，允许跨过中间标记和周期边界。时间重叠或空周期返回错误。`finish` 排出最后一个周期。[IEC 61937-9](https://preview.sist.si/sist-preview/22795/80fd06255a29447e9a2d41989a9cfa47/IEC-61937-9-2017.pdf#page=9)

[`ooa_hdmi`](formats/hdmi.md) 提供跨平台的载波校验与 Windows 描述符生成。显式运行 `--check` 时，macOS 比对 Core Audio 的物理和虚拟格式，Windows 查询 WASAPI 独占格式支持。报告的 `passthrough` 始终为 `untested`。时钟和接收端解码由宿主在已确认的压缩路径上另行验收。

## 离线封装与解包互通

[`verify_transport_interop.py`](../tools/verify_transport_interop.py) 使用仓库自写合成信号和单独安装的 FFmpeg 9.1。FFmpeg 需提供 `lavfi` 输入、`ac3`、`eac3`、`dca`、`truehd` 编码器及 `spdif` 复用和解复用功能。脚本为 `ooa_streams pack` 指定 `--chunk-frames 257`，从队列分块读取载波。以下命令适用于单配置构建。

```sh
cmake -S . -B build -DBUILD_TESTING=ON -DOOA_BUILD_STREAMS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build --target ooa_streams ooa_dts_host_fixture
python3 -B tools/verify_transport_interop.py build/ooa_streams build/ooa_dts_host_fixture --ffmpeg ffmpeg
```

| 路径 | 验证内容 | FFmpeg 9.1 对照结果 |
| --- | --- | --- |
| AC-3、E-AC-3、DTS Core I 至 III | 覆盖 32、44.1、48 kHz，E-AC-3 短帧与 JOC。OOA 接收 DTS 的 14/16 位大小端变体及跨子流、分片输入。FFmpeg 封装预先选定的原始 Core 帧，并独立解包 OOA 输出。 | 26 组共 2,136,064 个载波字节逐字节相同。解包得到的 647,340 个压缩字节与原帧相同。 |
| 带独立 Core 的 DTS-HD Type IV | 同一条流内切换周期。八通道覆盖 512、1,024 刻度，双通道另覆盖 2,048、4,096 刻度。 | 两条流共 786,432 个载波字节相同。 |
| TrueHD MAT 1.0 | 六种源采样率及一条含 OAMD 的四子流输入，均跨越 16 位时钟回绕。末周期分别覆盖 1、12、13、23、24 个 AU。 | 7 条流共 464 个周期、28,508,160 个载波字节相同。 |

TrueHD 的 `finish` 排出最后一个周期。为使 FFmpeg 也交付该周期，脚本仅在参考输入末尾追加下一周期的首个 AU，保留它在合成流中的原始 `input_timing`。比较范围止于该 AU 所属周期之前，包含 OOA 末周期的全部标记和填充。

本次 FFmpeg 9.1 的 `spdif` 解复用器仅用于表中第一行。表中 Type IV 和 MAT 的结果限于封装对照。

### 独立 ExSS 与 DTS-UHD 的外部对照

[`verify_dts_transport.py`](../tools/verify_dts_transport.py) 用自写素材生成普通和分片 MP4，轨道 0 为 PCM，轨道 1 为待测流。DTS-UHD 从 MP4 选轨封装，独立 ExSS 从同一组裸 AU 封装。两者都从队列按 257 帧读取。

[FFprobe 9.1](https://ffmpeg.org/ffprobe.html) 逐包读取轨道 1 的 PTS、时长、长度和 SHA-256。脚本按 IEC 61937-5 修订版表 6、7 解析 OOA 输出，以前导位置和载波速率计算时间，按 Pd 取出载荷，在每个 AU 边界核对四项数据。分片长度取自载波，序号、突发数和延迟因子逐个核对。[Media3 DtsUtil](https://developer.android.com/reference/androidx/media3/extractor/DtsUtil) 接收连在一起的重组结果，自行分帧，核对帧长、采样率、微秒时长和 MIME 类型。省略时钟的帧沿用最近一次声明。

| 输入 | 配置 / AU / 突发 | 比对结果 |
| --- | ---: | --- |
| 独立 XLL，含 96 kHz、跨包预取和流 ID 切换 | 8 / 25 / 25 | FFprobe 与 Media3 均吻合。[Kodi 21.3 PackDTSHD](https://github.com/xbmc/xbmc/blob/a3a448d26b8d560a65655dab2cd122994dc4e146/xbmc/cores/AudioEngine/Utils/AEBitstreamPacker.cpp#L132) 和 FFmpeg 提案各生成 647,168 个载波字节，分别与 OOA 完全一致。 |
| 独立 LBR，8 至 48 kHz，含 6,144 样本帧 | 10 / 60 / 60 | FFprobe 与 Media3 均吻合。FFmpeg 提案生成的 3,932,160 个载波字节与 OOA 完全一致。每周期 65,536 字节，超过 [Kodi 21.3 缓冲容量](https://github.com/xbmc/xbmc/blob/a3a448d26b8d560a65655dab2cd122994dc4e146/xbmc/cores/AudioEngine/Utils/AEPackIEC61937.h#L14)。 |
| DTS-UHD Profile 2，双通道和八通道，所有突发数与延迟因子组合 | 32 / 512 / 1,920 | FFprobe、Media3 与 MediaInfo 均吻合。覆盖奇数字节载荷、非整除分片和预测帧。 |
| DTS-UHD Profile 3，双通道和八通道，含 44.1、88.2、176.4 和 192 kHz | 12 / 34 / 204 | FFprobe 逐包吻合。MediaInfo 核对其中 18 个无预取 AU。另 16 个 AU 含跨帧预取。 |

数量按配置累计。Kodi 对照程序接收原始 AU 和按 MP4 时长及指定载波算出的周期。[FFmpeg 社区提案 24424](https://code.ffmpeg.org/FFmpeg/FFmpeg/pulls/24424) 的对照构建取自作者的[固定提交](https://code.ffmpeg.org/piotrasd/FFmpeg/src/commit/75679cb578d5d3cf8cd282592cbb0af5cf2707b0/libavformat/spdifenc.c)，与正式版 FFmpeg 9.1 分开测试。9.1 的 `spdif` 复用器拒绝独立 ExSS。提案版本直接读取 MP4 轨道 1，以包时长、媒体时基和指定的 IEC 60958 帧率确定周期。例如六声道 LBR 在 90 kHz 媒体时钟下每包 11,520 刻度，对应 48 kHz 的 6,144 个节目样本。OOA 读取裸流中的 32 kHz 参考时钟和 4,096 个刻度。两端均交付 128 ms 的双通道周期，比较范围包括前导、包装头、压缩负载与全部填充。

[MediaInfo 26.12](https://github.com/MediaArea/MediaInfoLib/blob/v26.12/Source/MediaInfo/Audio/File_DtsUhd.cpp#L1511-L1612) 对重组后的 DTS-UHD 裸流独立分帧。脚本核对帧偏移、长度、同步标记以及同步帧的时长、参考时钟和采样率。该解析器需要前瞻下一个同步字，脚本只在它的输入末尾附加首个同步 AU，比对止于附加数据之前。MediaInfo [按逻辑块长度计算帧长](https://github.com/MediaArea/MediaInfoLib/blob/v26.12/Source/MediaInfo/Audio/File_DtsUhd.cpp#L1041-L1065)，跨帧预取时物理 AU 长度另由预取字段确定。内容 Profile 取自 MP4 声明，MediaInfo 的裸流标签只[依赖主版本号](https://github.com/MediaArea/MediaInfoLib/blob/v26.12/Source/MediaInfo/Audio/File_DtsUhd.cpp#L218)。

DTS-UHD 另用 FFmpeg 9.1 的 [Type IV 周期编码](https://github.com/FFmpeg/FFmpeg/blob/n9.1/libavformat/spdifenc.c#L179-L192)与[通用 IEC 写入函数](https://github.com/FFmpeg/FFmpeg/blob/n9.1/libavformat/spdifenc.c#L836-L907)逐字节对照。FFmpeg 直接读取 MP4 的基础采样率、时基、包时长、PTS 和压缩载荷。[测试适配器](../tools/dts_transport/ffmpeg_uhd.c)按指定载波通道数与突发数换算周期，在每个 AU 起点用已写出的 IEC 帧数核对 PTS。44 组配置覆盖六种周期。Profile 2 的 20,971,520 字节与 Profile 3 的 1,441,792 字节均吻合，包括前导、末尾奇字节和全部填充。

适配器提供传输 profile 1 标志、原始帧均分、MBControl 和 Pd 的字节计数。上述规则仍待原生支持 DTS-UHD 的独立多突发封装器验证。所有路径的接收机解码与硬件时序另行验收。

#### 独立 ExSS 软件接收

[接收测试](../tests/transport_receiver.py)把 Type IV profile 0 载波交给[独立进程](../tests/transport_receiver.rs)，首块 3 字节，后续每块最多 1,021 字节。[Omniphony spdif 0.1.1](https://github.com/mgth/Omniphony/blob/55af2c57d6092f72478c4a8f36350bb71703185e/omniphony-renderer/spdif/src/parser.rs) 搜索前导、报告 Pa 的绝对字节位置并按 Pd 提取载荷，[harletty-bridge 0.9.0](https://github.com/harletty/harletty-bridge/blob/v0.9.0/bridge-family-dts/src/dts_spdif.rs) 恢复字序并按包装头长度取出 AU。测试将每个 AU 与自写输入逐字节对照，用 Pa 偏移和文件末尾位置除以载波字节率，核对各 AU 的起止时间。软件接收仅使用这两个项目的解析模块，解码另用 FFmpeg 9.1。

| 输入 | 配置 / AU / 载波字节 | 解码时钟对照 |
| --- | ---: | --- |
| 独立 XLL，双通道及八通道载波 | 8 / 25 / 647,168 | 48 和 96 kHz 立体声共 8 个 AU，7,168 个 PCM 帧 |
| 独立 LBR，双通道载波 | 18 / 108 / 7,077,888 | 八种采样率、逐帧带同步字的 48 个 AU，122,880 个 PCM 帧 |

全部 133 个 AU 的字节和时间均吻合。上述 56 个解码 AU 的 PCM 时间戳与样本数也逐一吻合。跨包与切流 XLL、含无同步字续帧及延长帧的 LBR 仅对照解包结果和载波时钟。此路径覆盖单突发，DTS-UHD 的 MBControl 及分片重组另验。

复现需 Rust 1.89 或更高版本、FFmpeg 9.1 和上文的两个构建目标。下列命令在临时目录准备两个项目的源文件（GPL-3.0-or-later）及 `log` 0.4.34（MIT 或 Apache-2.0）。脚本离线核对四份输入的 SHA-256 并在独立目录编译接收程序。

```sh
rx=$(mktemp -d)
base=https://raw.githubusercontent.com
rev=55af2c57d6092f72478c4a8f36350bb71703185e
for file in parser.rs burst.rs
do
  curl -fsSL "$base/mgth/Omniphony/$rev/omniphony-renderer/spdif/src/$file" -o "$rx/$file"
done
curl -fsSL "$base/harletty/harletty-bridge/v0.9.0/bridge-family-dts/src/dts_spdif.rs" -o "$rx/dts_spdif.rs"
curl -fsSL https://static.crates.io/crates/log/log-0.4.34.crate -o "$rx/log.crate"
python3 -B tests/transport_receiver.py build/ooa_streams build/ooa_dts_host_fixture --refs "$rx"
```

#### DTS-UHD 的 IEC 软件接收

[接收测试](../tests/transport_uhd_receiver.py)沿用[外部对照](#独立-exss-与-dts-uhd-的外部对照)的 44 组 DTS-UHD 配置和 18 组独立 ExSS 对照。输入使用自写裸 AU，封装端每次读取最多 257 个载波帧。[Rust 接收进程](../tests/transport_uhd_receiver.rs)将相同载波送入 bitstream-decoders 0.2.2 的两个模块，先送 Pa，随后每块最多 509 个 16 位字。该进程只获得载波字节、通道数和采样率。

- [通用 IEC 解析器](https://github.com/allolive/bitstream-decoders/blob/3c562ba23def223131a43e10cbcb7c4a4f504b22/src/iec.rs#L94-L113)按 Pa、Pb 和 Pd 定位载荷并取出完整的 16 位字。测试程序将每个字按高字节在前的顺序读出，依据 [IEC 61937-5 修订版表 6、7](https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14/IEC-61937-5-2006-AMD1-2019.pdf#page=8) 解析 Pc 与 MBControl，按收到的突发数、序号和字节数重组 AU。逐个核对 Pa 的位置、延迟因子、原始 AU 字节和起止时间。
- [DTS 专用解包器](https://github.com/allolive/bitstream-decoders/blob/3c562ba23def223131a43e10cbcb7c4a4f504b22/src/dts/iec61937.rs#L66-L85)把 Pc 的位 8–12 一起作为周期码。profile 1 的码值因而超出 0–5，容量按零计算，全部 2,124 个突发都被[计入 `oversize`](https://github.com/allolive/bitstream-decoders/blob/3c562ba23def223131a43e10cbcb7c4a4f504b22/src/dts/iec61937.rs#L204-L212)。同一解包器直接还原了 profile 0 对照组的 25 个独立 XLL 和 60 个 LBR AU，逐个与原始输入吻合。

| DTS-UHD 输入 | 配置 | IEC 解析器提取的突发 | 其中 Pd 为奇数 / 且末字节非零 | 测试程序重组并核对的 AU |
| --- | ---: | ---: | ---: | ---: |
| Profile 2 | 32 | 1,920 | 1,008 / 704 | 512 |
| Profile 3 | 12 | 204 | 84 / 79 | 34 |

另用 [Amlogic X88 Pro HAL](https://github.com/BrianCliton/hardware_amlogic_x88pro/blob/b2a2a4860900a6da96ecdbe98ab12ebb48e0d04c/audio/decoder/aml_dtsx_dec_api.c#L397-L416) 检查接收端的帧格式。[C 测试程序](../tests/transport_uhd_receiver.c)每次送入一个完整周期，使用原始扫描函数和[奇数字节及字序处理](https://github.com/BrianCliton/hardware_amlogic_x88pro/blob/b2a2a4860900a6da96ecdbe98ab12ebb48e0d04c/audio/decoder/aml_dtsx_dec_api.c#L1418-L1438)。扫描器按 Pc 位 11–12 识别了全部 2,124 个 profile 1 突发，提取到 0 个音频块。profile 0 的 85 个对照 AU 全部还原。

差异在 MBControl 后的 11 字节。[该实现的 DTS-UHD 分支](https://github.com/BrianCliton/hardware_amlogic_x88pro/blob/b2a2a4860900a6da96ecdbe98ab12ebb48e0d04c/audio/decoder/aml_dtsx_dec_api.c#L501-L539)检查音频块头，OOA 在此处直接放置原始 AU 分片。下表以 MBControl 为字节 0，按载荷逻辑字序列出测试副本增加的字段。

| 字节 | 测试值 | 依据 |
| --- | --- | --- |
| 1 | `01` | 第一个块索引。小端载波的扫描分支接受 1 或 2。 |
| 2–7 | 全零 | 第二个索引、两个保留字节、Aux1、Aux2 和状态。该分支跳过这些字段，零值由测试选定。 |
| 8–9 | `FE FE` | 扫描器要求的音频块标识。 |
| 10–11 | 大端 16 位字节数 | 扫描器按此长度提取音频。测试填入当前分片长度。 |

测试副本保留 Pc、MBControl、分片与周期，按新增头长度更新 Pd 和填充。扫描器逐字节还原了 2,124 个分片，其中 128 个单突发序列各自携带完整 AU。该分支只提取单个块，序号、延迟因子和跨突发重组均由测试程序核对。[IEC 61937-5 修订版 §5.3.5.2、图 9](https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14/IEC-61937-5-2006-AMD1-2019.pdf#page=8) 将 MBControl 后的内容统称为 DTS Type IV 数据，未规定这 11 字节。该模板仅用于此接收实现的离线对照，厂商解码器和硬件另验。

复现需要 Rust 1.89 或更高版本和 C11 编译器。脚本校验 bitstream-decoders 的两个源文件（LGPL-3.0-or-later）与 Amlogic 的一个源文件（Apache-2.0）的 SHA-256，在临时目录独立编译。SDK 的依赖保持原样。

```sh
rx=$(mktemp -d)
base=https://raw.githubusercontent.com/allolive/bitstream-decoders/3c562ba23def223131a43e10cbcb7c4a4f504b22/src
curl -fsSL "$base/iec.rs" -o "$rx/iec.rs"
curl -fsSL "$base/dts/iec61937.rs" -o "$rx/iec61937.rs"
base=https://raw.githubusercontent.com/BrianCliton/hardware_amlogic_x88pro/b2a2a4860900a6da96ecdbe98ab12ebb48e0d04c/audio/decoder
curl -fsSL "$base/aml_dtsx_dec_api.c" -o "$rx/aml_dtsx_dec_api.c"
python3 -B tests/transport_uhd_receiver.py build/ooa_streams build/ooa_dts_host_fixture --refs "$rx"
```

#### 复现

使用上文的构建目标、FFprobe 9.1、C++20 编译器、JDK 17 或更高版本和 Android SDK Platform 36。下面的命令在临时目录准备 Kodi 21.3 源文件（GPL-2.0-or-later）、AndroidX Media3 1.11.1 和 Guava 33.3.1-jre（Apache-2.0）。脚本离线校验各文件 SHA-256，编译并单独运行参考程序。Kodi 的声道映射和日志入口在测试中用桩函数隔离。参考依赖仅供测试。

```sh
refs=$(mktemp -d)
mkdir "$refs/kodi" "$refs/media3"
base=https://raw.githubusercontent.com/xbmc/xbmc/a3a448d26b8d560a65655dab2cd122994dc4e146/xbmc/cores/AudioEngine/Utils
for f in AEBitstreamPacker.cpp AEBitstreamPacker.h AEPackIEC61937.cpp AEPackIEC61937.h AEStreamInfo.h
do
  curl -fsSL "$base/$f" -o "$refs/kodi/$f"
done
base=https://dl.google.com/dl/android/maven2/androidx/media3
for f in media3-common media3-extractor
do
  curl -fsSL "$base/$f/1.11.1/$f-1.11.1.aar" -o "$refs/$f.aar"
  unzip -p "$refs/$f.aar" classes.jar > "$refs/media3/$f.jar"
done
jar=guava-33.3.1-jre.jar
curl -fsSL "https://repo.maven.apache.org/maven2/com/google/guava/guava/33.3.1-jre/$jar" -o "$refs/media3/$jar"
python3 -B tools/verify_dts_transport.py build/ooa_streams build/ooa_dts_host_fixture \
  --refs "$refs" --android-jar "$ANDROID_HOME/platforms/android-36/android.jar"
```

默认运行会比对脚本中保存的 10 份 LBR 完整载波 SHA-256，计入 `pinned_lbr_bytes`。如需现场生成 XLL 和 LBR 参考载波，可单独编译提案版本（LGPL-2.1-or-later）。以下命令使用该提交的原始归档，只启用 MOV 解复用、SPDIF 复用及本地文件和管道协议。

```sh
(
  set -e
  cd "$refs"
  rev=75679cb578d5d3cf8cd282592cbb0af5cf2707b0
  curl -fsSL "https://code.ffmpeg.org/piotrasd/FFmpeg/archive/$rev.tar.gz" -o ff.tar.gz
  echo '69a0b1d3942fbb8bc2977d5223f89e83bda3307454ab9cec2ca77791a9c7b724  ff.tar.gz' | shasum -a 256 -c -
  tar -xzf ff.tar.gz
  mkdir ref-build
  cd ref-build
  ../ffmpeg/configure --disable-everything --disable-autodetect --disable-doc --disable-debug \
    --disable-ffplay --disable-ffprobe --disable-network --enable-protocol=file,pipe \
    --enable-demuxer=mov --enable-muxer=spdif --extra-version=exss-75679cb5
  make -j2 ffmpeg
)
```

用 [FFmpeg 9.1 正式版](https://ffmpeg.org/releases/)（LGPL-2.1-or-later）构建 DTS-UHD 测试适配器。适配器直接编入上游的 `spdifenc.c` 以调用内部函数。

```sh
(
  set -e
  adapter="$PWD/tools/dts_transport/ffmpeg_uhd.c"
  cd "$refs"
  curl -fsSL https://ffmpeg.org/releases/ffmpeg-9.1.tar.xz -o ffmpeg-9.1.tar.xz
  echo '1a4d394ae63d190a526cd052eb4415c156b5c5e2df37efab41a7de0b8fde2433  ffmpeg-9.1.tar.xz' | shasum -a 256 -c -
  tar -xf ffmpeg-9.1.tar.xz
  cd ffmpeg-9.1
  ./configure --disable-everything --disable-programs --disable-autodetect --disable-doc --disable-debug \
    --disable-avdevice --disable-avfilter --disable-swresample --disable-swscale --disable-network \
    --disable-optimizations --enable-protocol=file --enable-demuxer=mov --enable-muxer=spdif
  make -j1 libavformat/libavformat.a libavcodec/libavcodec.a libavutil/libavutil.a
  cc -std=c17 -DHAVE_AV_CONFIG_H -Wno-pointer-sign -I. "$adapter" libavformat/libavformat.a \
    libavcodec/libavcodec.a libavutil/libavutil.a -lm -lpthread -o "$refs/ffmpeg_uhd"
)
```

三个扩展选项可分别启用。`--exss-ffmpeg` 比对独立 ExSS 载波，计入 `ffmpeg_exss_bytes`。`--uhd-writer` 比对上述适配器生成的载波，计入 `ffmpeg_iec_writer_bytes`。`--mediainfo` 需要支持 XML 跟踪的 [MediaInfo CLI 26.12](https://mediaarea.net/en/MediaInfo/Download/Source)（BSD-2-Clause），计入 `mediainfo_aus`。从源码编译时为 MediaInfoLib 启用 `--enable-trace`。参考程序独立运行，SDK 保持原有依赖。

```sh
python3 -B tools/verify_dts_transport.py build/ooa_streams build/ooa_dts_host_fixture \
  --refs "$refs" --android-jar "$ANDROID_HOME/platforms/android-36/android.jar" \
  --exss-ffmpeg "$refs/ref-build/ffmpeg" --uhd-writer "$refs/ffmpeg_uhd" --mediainfo mediainfo
```
