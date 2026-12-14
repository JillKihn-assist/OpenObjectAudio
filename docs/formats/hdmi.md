# macOS HDMI 与 DisplayPort 载波检查

`ooa_hdmi` 读取 Core Audio 输出流的格式属性。`--check` 先验证一个完整的 [OOA IEC 61937 文件](../TRANSPORT_API.md)，再将载波与各输出流分别比对。工具只读属性，设备配置、启动和音频输出均由宿主负责。所有报告保留 `"passthrough":"untested"`。

```sh
cmake -S . -B build -DOOA_BUILD_STREAMS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build --target ooa_streams ooa_hdmi
build/ooa_hdmi
build/ooa_streams pack eac3 tests/c_api_room.ec3 room.iec
build/ooa_hdmi --check room.iec
```

## 读取报告

无参数时输出 `ooa.hdmi.v1`，列出每条输出流的 `physical_formats`。其中 `experimental_candidate` 只标识与[公开设备记录](https://github.com/mpv-player/mpv/issues/18783)一致的描述符。

`--check` 输出 `ooa.hdmi.v2`。根字段 `input` 给出格式、周期数、总字节数、载波率、通道数和最短、最长周期帧数。每条流的 `available_route` 比较 [硬件侧可选格式](https://developer.apple.com/documentation/coreaudio/audiohardwarestream/availablephysicalformats) `physical_formats` 与 [IOProc 侧可选格式](https://developer.apple.com/documentation/coreaudio/audiohardwarestream/availablevirtualformats) `virtual_formats`。`current_route` 单独比较 `current_physical_format` 与 `current_virtual_format`。每个描述符的 `match` 只针对这一侧。两侧在同一流上以相同的格式 ID 同时匹配，才构成候选。

| 路线结果 | 含义 |
| --- | --- |
| `documented` | 两侧均符合 Apple 公开定义的 AC-3 传输格式与输入周期。 |
| `experimental` | 两侧均符合已观测的 E-AC-3 或 MAT 描述符与输入周期。格式 ID 的语义仍待验证。 |
| `pcm_only` | 两侧均仅列出线性 PCM。 |
| `no_match` | 已知的检查条件下，两侧缺少共同匹配项。例如，物理格式为压缩载波而应用侧为 PCM。 |
| `unknown` | 至少一侧缺少格式信息，或输入缺少可核实的 Core Audio 映射。 |

设备列表为空时，本次查询未发现可检查的输出流。属性查询失败时，`errors` 记录对象、属性和系统错误码，工具保留已读值并返回 1。文件打开或验证失败时，工具向标准错误报告问题并返回 1，跳过设备查询。参数错误返回 2。成功读取返回 0，匹配情况由每条流的结果给出。各属性按顺序读取，切换显示器或改变配置后应重新检查。

## 格式和证据范围

检查采用双通道交织小端 16 位载波，每帧 4 字节，标志固定为 `0x4c`。对于标准标志，这表示有符号整数、紧密排列和不可混音。固定采样率须与范围两端一致。可选格式中标为 `kAudioStreamAnyRate` 的范围须覆盖输入对应的确切频率。

| 输入 | Core Audio 格式 ID | 双通道采样率 | 每周期帧数 / 字节数 |
| --- | --- | --- | --- |
| AC-3 | [`cac3`](https://developer.apple.com/documentation/coreaudiotypes/kaudioformat60958ac3) | 与源一致，32、44.1 或 48 kHz | 1,536 / 6,144 |
| E-AC-3 | `cec3`、`cc+3`、`cd+3`，实验 | 192 kHz | 6,144 / 24,576 |
| TrueHD MAT | `mtct`、`mtc+`，实验 | 768 kHz | 15,360 / 61,440 |
| DTS Core、DTS-HD | 待验证 | — | — |

`input.two_word_packet` 用双通道帧描述同一字节流。以 48 kHz 系列的 TrueHD MAT 为例，OOA 的 8 通道、192 kHz、3,840 帧与双通道、768 kHz、15,360 帧均为 61,440 字节、20 毫秒。换算保留每个字的顺序。44.1 kHz 系列换算为 705.6 kHz，超出上表的观测范围。DTS 的该字段为 `null`。

AC-3 和 E-AC-3 的原始编码 ID `ac-3`、`ec-3` 与 IEC 载波分开处理。实验格式逐项保留原 ID。工具只核对载波，JOC、对象呈现和接收端解码需要单独验证。Apple 对[特定应用的 HDMI 直通说明](https://support.apple.com/zh-sg/guide/mac-help/mchle3a1461c/27/mac/27)适用于其中列出的应用、硬件和编码组合。

检查范围限于同一个 OOA 封装句柄生成的连续周期。工具根据前导和长度还原访问单元，通过原封装器逐字节核对周期、包装头和填充。MAT 访问单元可跨越中间标记和周期边界，检查包括时钟与最终排空。封装器视为透传的数据保持原样，音频内容的有效性需另行解码检查。

宿主须在独立验收中确认格式协商、时钟和实际接收端行为。缺少已验收的压缩路径时，可选择已有解码器输出 PCM 或停止播放。禁止把压缩载波作为 PCM 交给混音、音量或输出链路。
