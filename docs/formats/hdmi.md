# HDMI 与 DisplayPort 载波检查

`ooa_hdmi` 校验单个封装句柄生成的 [IEC 61937 文件](../TRANSPORT_API.md)。`--inspect`、`--edid` 与 `--wasapi-format` 在各平台均可离线运行，跳过设备查询。`--check` 先验文件，再按平台查询输出格式。设备配置、启动和音频输出均由宿主负责。所有报告保留 `"passthrough":"untested"`。

## 离线校验

```sh
cmake -S . -B build -DOOA_BUILD_STREAMS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build --target ooa_streams ooa_hdmi
build/ooa_streams pack eac3 tests/c_api_room.ec3 room.iec
build/ooa_hdmi --inspect room.iec
build/ooa_hdmi --wasapi-format room.iec 48000 0x37
```

`--inspect` 输出 `ooa.iec.v1`。工具从前导和长度还原 AU。单突发和 MAT 通过重新封装核对周期、包装头和填充。MAT 访问单元可跨越中间标记和周期边界，检查包括时钟与最终排空。音频有效性需另行解码检查。

`input.access_units` 是压缩访问单元数，`periods` 是载波周期数，`carrier_frames` 是所有周期的载波帧数之和。总时长为 `carrier_frames / carrier_rate_hz` 秒。DTS 的周期可变，`min_carrier_frames` 和 `max_carrier_frames` 给出范围。Type IV 单突发用首个 AU 的时长与前导共同确定载波通道数。八通道报告 `dts-hd`，双通道报告 `dts-hd-2ch`，整条流沿用初始通道数与载波率。

[DTS-UHD 多突发](../TRANSPORT_API.md#dts-uhd-多突发)报告 `dts-uhd`、每个 AU 的突发数 `bursts_per_au` 和延迟因子 `delay_factor`。检查器核对控制字节、分片顺序、长度与补零，重组后按帧目录核对边界、时钟和序列总时长。仅完整序列计入有效周期。此实验映射限离线检查，尚无对应的 WASAPI 描述符或 Core Audio 格式。

`source_rate_hz` 和 `source_channels` 描述压缩节目的采样率与声道数。AC-3、单一独立子流的 E-AC-3 及无扩展的常规 DTS Core 可核对两项。DTS Core 使用 [ETSI TS 102 114 表 5-4](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=26) 的 AMODE 和 LFF。TrueHD、含多个子流的 E-AC-3 及 XCH、XXCH 只核对采样率。需要选择资产、解析扩展或全流数值不一致的字段为 `null`。

## 接收端 EDID

```sh
build/ooa_hdmi --edid display.bin
build/ooa_hdmi --edid display.bin room.iec
```

`display.bin` 是事先保存的二进制 E-EDID，包含 1.x 基块及全部扩展。工具校验扩展数量、每个 128 字节块的校验和以及 [CTA-861](https://shop.cta.tech/products/cta-861) 数据块边界。仅当 E-EDID 的第一扩展为顶层 CTA 时，工具才接受位于该扩展数据区起始处的 HDMI Forum 扩展数量覆盖块。

工具从两类位置读取音频声明。报告中 `edid.cta_blocks` 统计顶层 CTA 第 3 版扩展，`edid.basic_audio` 取自这些扩展的标志位。`edid.displayid_cta_blocks` 统计 DisplayID 1.3、2.0、2.1 扩展（`0x70`）内的 [CTA 数据块集合（`0x81`）](https://codebrowser.dev/linux/linux/drivers/gpu/drm/drm_edid.c.html#5102)。DisplayID 段另验[内部校验和、后续段数量和块边界](https://android.googlesource.com/platform/external/edid-decode/+/9e5323dfc606646b2c5a179562f587c1ac14761d/parse-displayid-block.cpp)。ARC 和 eARC 的能力交换另验。

`ooa.edid.v1` 的 `edid.descriptors` 按原顺序保留 LPCM、AC-3、DTS Core、E-AC-3、DTS-HD 与 MAT 短音频描述符（SAD）。每条记录给出所在扩展序号、最大声道数、节目采样率和第三字节原值。Dolby 字段按 [edid-decode 的 SAD 和厂商音频块解析](https://android.googlesource.com/platform/external/edid-decode/+/046bb92ce0ef1c797068d211dea38e1f92500068/parse-cta-block.cpp) 解释。

| 字段 | 含义 |
| --- | --- |
| `joc`、`joc_acmod28` | E-AC-3 SAD 第三字节的位 0 和位 1，分别表示 JOC 与带 ACMOD28 的 JOC。 |
| `object_and_channel_pcm` | MAT SAD 第三字节的位 0，表示接收对象和声道 PCM。 |
| `pcm_hash_required` | 声明 MAT PCM 后，第三字节的位 1 为 0 时需要哈希计算，为 1 时可省略。仅声明 TrueHD 时为 `null`。 |
| `edid.dolby_mat_pcm_48khz_only` | Dolby 厂商音频块（扩展标签 `0x11`，OUI `00-D0-46`）声明仅接收 48 kHz MAT PCM 时为 `true`，此时 MAT 的 `truehd` 为 `false`。缺少该块时限制字段为 `null`。 |

例如 `67 54 03` 表示一条最多八声道、48/96/192 kHz 的 MAT SAD，声明对象和声道 PCM，哈希可选。第三字节的两个标志与 Windows 的格式版本分开报告。厂商音频块对整个接收端生效。若顶层 CTA 给出这条 SAD，DisplayID 内另有限定 48 kHz MAT PCM 的 Dolby 厂商音频块，TrueHD 输入的 `sad_match` 为 `mat_pcm_only`。多处限制相互冲突时检查失败。

提供 `INPUT.iec` 时，`sad_match` 使用同一条 SAD 的节目采样率和声道上限。例如 48 kHz TrueHD 使用 192 kHz 八通道载波，检查的是 48 kHz。结果为 `format_rate_channels`、`format_rate` 或 `format_only`，依次表示可核对到声道、采样率或仅格式。节目采样率未知时才使用 `format_only`。例如 DTS Core 已确认是 16 kHz，接收端声明了 DTS，SAD 的七档采样率从 32 kHz 起，此时返回 `rate_mismatch`。其余结果包括 `not_declared`、`channels_mismatch`、`mat_pcm_only`。顶层 CTA 和内嵌 CTA 的计数均为零，或输入为实验性 DTS-UHD 时，返回 `unknown`。比对范围限于上述三个字段，码率、对象扩展、驱动及 HDMI 链路需独立确认。

## Windows 描述符与端点查询

按[微软的 IEC 61937 格式定义](https://learn.microsoft.com/en-us/windows/win32/coreaudio/representing-formats-for-iec-61937-transmissions)，`--wasapi-format INPUT.iec CONTENT_HZ SPEAKER_MASK [CONTENT_BYTES_PER_SEC]` 在 `ooa.wasapi.v1` 的 `requested.wave_format_hex` 中给出 52 字节的小端 `WAVEFORMATEXTENSIBLE_IEC61937`。前三个数字参数依次表示节目采样率、[扬声器掩码](https://learn.microsoft.com/en-us/windows-hardware/drivers/audio/channel-mask)和可选的每秒平均字节数（默认 0）。示例的 5.0 节目使用 `0x37`，载波为 192 kHz、双通道。掩码的置位数须与已知节目声道数相符，具体扬声器身份由宿主确认。码流中未确认的项目按请求值填写。

格式子类型覆盖 AC-3、DTS Core、E-AC-3、DTS-HD 和 TrueHD。对象扩展随载波保留。32 kHz 的 E-AC-3 对应 128 kHz 载波，允许离线封装，生成 HDMI 描述符时拒绝。X96 可请求 Core 时钟或其两倍。DTS-HD 的 [HBR 描述符](https://learn.microsoft.com/en-us/windows-hardware/drivers/audio/subformat-guids-for-compressed-audio-formats)仅为八通道 176.4 或 192 kHz 载波生成。双通道 Type IV 和 128 kHz 载波限离线检查。节目采样率须使每个周期对应整数个样本，候选值限于 [ETSI TS 102 114 表 7-9](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=106)，实际呈现由宿主选择。

TrueHD 输入的 `--wasapi-format` 和 Windows `--check` 接受末尾参数 `--mat-version 1.0|2.0|2.1`。默认 1.0，节目掩码最多八个声道。按[微软的 TrueHD 示例](https://learn.microsoft.com/en-us/windows/win32/coreaudio/representing-formats-for-iec-61937-transmissions#dolby-truehd-mat)，三个独立的 WASAPI 子类型 GUID 的首字段分别为 `0000000c`、`0000010c` 和 `0000030c`。每个版本需单独查询。示例为 96 kHz 7.1 节目生成候选描述符。

```sh
build/ooa_hdmi --wasapi-format truehd.iec 96000 0x63f --mat-version 2.0
```

`requested.mat_version` 只标记请求的驱动描述符。`input.format` 始终为 `truehd`，原始 IEC 文件保持原样。

Windows 的 `ooa_hdmi --check room.iec 48000 0x37` 使用同一描述符，逐个查询活动播放端点的 [WASAPI 独占格式支持](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudioclient-isformatsupported)。`endpoints` 记录端点 ID、名称、外形类别和 HRESULT。`is_format_supported` 为 `true` 或 `false` 时表示驱动给出确定答复。查询失败时该值为 `null`，`error_at` 标出步骤，进程返回 1。驱动接受描述符后，接收端对实际节目的解码能力仍须另验。

对于接受描述符的端点，`minimum_period_100ns` 来自 [GetDevicePeriod](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudioclient-getdeviceperiod) 的独占模式最短调度周期，以 100 纳秒为单位。跳过查询或查询失败时该值为 `null`。查询失败另记 `period_hresult`，保留格式查询结果，进程返回 1。

宿主使用[独占事件模式](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudioclient-initialize)时，给 `Initialize` 的缓冲时长和调度周期须相等且大于零。实际帧数取初始化后的 `GetBufferSize`，乘以描述符中的 `nBlockAlign` 得到每次提交的完整字节数。先在宿主缓冲中备齐数据，再调用 `GetBuffer` 和 [ReleaseBuffer](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudiorenderclient-releasebuffer)。文件播放前可用载波总帧数核对末次提交能否填满，余帧需另选缓冲长度或交付方式。

## MAT 2.0 实时编码

[Dolby 的技术说明](https://professional.dolby.com/siteassets/tv/home/dolby-atmos/dolby-atmos-for-sound-bar-applications.pdf#page=11)描述了源设备实时编码对象 PCM 和元数据、接收端解出对象并渲染的流程。[IEC 61937-9 的公开摘要](https://webstore.iec.ch/en/publication/31749)说明传输方式。OOA 目前封装已有的 TrueHD 访问单元。独立实现实时编码还需要可核对的 PCM 排列、对象标识与元数据时间、帧边界及校验规则，另需独立参考向量和接收端验收。可用固定位置与移动对象的独立脉冲核对声源身份、轨迹、延迟和连续播放时钟。

Windows 宿主也可评估 [Microsoft Spatial Sound](https://learn.microsoft.com/en-us/windows/win32/coreaudio/spatial-sound)。在启用 Dolby Atmos 家庭影院输出的兼容端点上，宿主可通过 `ISpatialAudioClient` 查询对象容量、提交静态声道与动态对象的 PCM 并更新位置。系统负责编码和输出。实际链路使用的 MAT 版本仍需另验。经电视回传到音响时，[Dolby 的端点测试指南](https://professionalsupport.dolby.com/s/article/Endpoint-Device-Testing-for-Streaming-Services)要求电视支持转码或经 eARC 直通 MAT。OOA 的离线检查仅覆盖文件和描述符。

## macOS 输出流

无参数时输出 `ooa.hdmi.v1`，列出每条输出流的 `physical_formats`。其中 `experimental_candidate` 只标识与[公开设备记录](https://github.com/mpv-player/mpv/issues/18783)一致的描述符。

`ooa_hdmi --check room.iec` 输出 `ooa.hdmi.v2`。每条流的 `available_route` 比较 [硬件侧可选格式](https://developer.apple.com/documentation/coreaudio/audiohardwarestream/availablephysicalformats) `physical_formats` 与 [IOProc 侧可选格式](https://developer.apple.com/documentation/coreaudio/audiohardwarestream/availablevirtualformats) `virtual_formats`。`current_route` 单独比较 `current_physical_format` 与 `current_virtual_format`。每个描述符的 `match` 只针对这一侧。两侧在同一流上以相同的格式 ID 同时匹配，才构成候选。

| 路线结果 | 含义 |
| --- | --- |
| `documented` | 两侧均符合 Apple 公开定义的 AC-3 传输格式与输入周期。 |
| `experimental` | 两侧均符合已观测的 E-AC-3 或 MAT 描述符与输入周期。格式 ID 的语义仍待验证。 |
| `pcm_only` | 两侧均仅列出线性 PCM。 |
| `no_match` | 已知的检查条件下，两侧缺少共同匹配项。例如，物理格式为压缩载波而应用侧为 PCM。 |
| `unknown` | 至少一侧缺少格式信息，或输入缺少可核实的 Core Audio 映射。 |

设备列表为空时，本次查询未发现可检查的输出流。属性查询失败时，`errors` 记录对象、属性和系统错误码，工具保留已读值并返回 1。文件打开或验证失败时，工具向标准错误报告问题并返回 1，跳过设备查询。参数错误返回 2。成功读取返回 0，匹配情况由每条流的结果给出。各属性按顺序读取，切换显示器或改变配置后应重新检查。

### 当前缓冲与延迟

`--check` 同时读取以下属性。帧数沿用 Core Audio 的单位。

| 位置 | 字段 | 含义 |
| --- | --- | --- |
| 设备 | `nominal_rate_hz`、`io_buffer_min_frames`、`io_buffer_max_frames` | 当前标称采样率和 [I/O 缓冲帧数](https://developer.apple.com/documentation/coreaudio/audiohardwaredevice/bufferframesize)。固定缓冲的两项相同。可变缓冲的上限取 `kAudioDevicePropertyUsesVariableBufferFrameSizes`。 |
| 流 | `io_enabled` | [该流是否已启用 I/O](https://developer.apple.com/documentation/coreaudio/audiohardwarestream)。当前格式匹配和流启用状态分别报告。 |
| 设备、流 | `output_latency_frames`、`stream_latency_frames`、`device_and_stream_latency_frames` | 设备输出延迟、流延迟及[两者之和](https://developer.apple.com/documentation/coreaudio/audiohardwarestream/latency)。任一项读取失败时总和为 `null`。接收端解码延迟需另测。 |
| 流 | `max_queue_read_bytes` | 仅当流已启用、`current_route` 为 `documented` 或 `experimental` 且缓冲上限已知时给出。按虚拟格式将最大缓冲换算为字节，再向上取整到完整载波帧，供宿主预留单次读取空间。 |

以双通道 768 kHz MAT 为例，257 帧需要 1,028 字节。传输队列每次交付整数个 16 字节的八通道帧，首次请求 1,040 字节。宿主保留多出的 12 字节，下一次交付 255 帧时只需再读 1,008 字节。两次共交付 512 个双通道帧，正好消耗 128 个八通道帧。排队时钟包括预读的字节，设备交付时钟只计已提交的帧。

[模拟宿主](../../tests/hdmi_formats_tests.cpp)通过[传输队列](../TRANSPORT_API.md#按帧读取载波)逐字节核对三个合成 MAT 1.0 周期。测试覆盖上述变长回调、切换时停止两端并重置队列与宿主余量，以及 WASAPI 每次交付 2,304 帧时的短读与排空。两种设备缓冲均为模拟值。

### Core Audio 格式和证据范围

检查采用双通道交织小端 16 位载波，每帧 4 字节，标志固定为 `0x4c`。对于标准标志，这表示有符号整数、紧密排列和不可混音。固定采样率须与范围两端一致。可选格式中标为 `kAudioStreamAnyRate` 的范围须覆盖输入对应的确切频率。

| 输入 | Core Audio 格式 ID | 双通道采样率 | 每周期帧数 / 字节数 |
| --- | --- | --- | --- |
| AC-3 | [`cac3`](https://developer.apple.com/documentation/coreaudiotypes/kaudioformat60958ac3) | 与源一致，32、44.1 或 48 kHz | 1,536 / 6,144 |
| E-AC-3 | `cec3`、`cc+3`、`cd+3`，实验 | 192 kHz | 6,144 / 24,576 |
| TrueHD MAT | `mtct`、`mtc+`，实验 | 768 kHz | 15,360 / 61,440 |
| DTS Core、DTS-HD | 待验证 | — | — |

`input.two_word_packet` 用双通道帧描述同一字节流。以 48 kHz 系列的 TrueHD MAT 为例，OOA 的 8 通道、192 kHz、3,840 帧与双通道、768 kHz、15,360 帧均为 61,440 字节、20 毫秒。换算保留每个字的顺序。44.1 kHz 系列换算为 705.6 kHz，超出上表的观测范围。DTS 的该字段为 `null`。

AC-3 和 E-AC-3 的原始编码 ID `ac-3`、`ec-3` 与 IEC 载波分开处理。实验格式逐项保留原 ID。工具只核对载波，JOC、对象呈现和接收端解码需要单独验证。Apple 对[特定应用的 HDMI 直通说明](https://support.apple.com/zh-sg/guide/mac-help/mchle3a1461c/27/mac/27)适用于其中列出的应用、硬件和编码组合。

宿主须在独立验收中确认格式协商、时钟和实际接收端行为。缺少已验收的压缩路径时，可选择已有解码器输出 PCM 或停止播放。禁止把压缩载波作为 PCM 交给混音、音量或输出链路。
