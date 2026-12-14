# DTS-UHD 声道混合帧检查

本页限定完整声道混合的 ACE 目录。通用混合中的独立信号与运动轨迹见 [XLL 点对象](dts-uhd-objects.md)。

`ooa_streams inspect dts-uhd INPUT` 逐帧读取从同步帧开始的 DTS-UHD 裸流，输出字节偏移、帧长、同步标志、采样率、标称样本数以及帧目录（FTOC）、元数据和音频三段的长度。TS、MP4 等容器需先解封装。

检查范围是 [ETSI TS 103 491 V1.2.1 附录 F.2.2](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=269) 中可由帧目录确认的 Profile 2 特征。声道混合标志为 1，只有一个呈现，每帧包含一个类型为 `0x01` 的 ACE 音频块。元数据与音频块按声明长度跳过。完整 Profile 2 合规验证还需检查声道掩码、最多 9 个全频声道与 1 个 LFE、ACE 语法以及相应容器的声明。DTS-HD 扩展子流中的 DTS:X 标识属于另一种载体。此检查器未提供 ACE 解码、Profile 3 对象绑定或空间渲染。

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

## 离线验证

[`ooa.dts_uhd`](../../tests/dts_uhd_tests.cpp) 使用自写 FTOC 和占位载荷，覆盖四档变长码、时间码、逐字节截断、CRC 损坏、嵌入同步字、跨帧继承与重置。

外部对照使用 AndroidX Media 的 [TS 样本](https://github.com/androidx/media/blob/8c6678b657ede1e7883fc164ef73ed483c7796c3/libraries/test_data/src/test/assets/media/ts/sample_dts_uhd.ts) 和[逐帧记录](https://github.com/androidx/media/blob/8c6678b657ede1e7883fc164ef73ed483c7796c3/libraries/test_data/src/test/assets/extractordumps/ts/sample_dts_uhd.ts.0.dump)。提取出的 179,682 字节裸流共 234 帧，3 个同步帧的 11 字节 FTOC 均在音频块长度字段后直接进入 CRC。231 个预测帧中，27 个 FTOC 长 6 字节，204 个长 7 字节。逐帧长度、同步标志与 Java `Arrays.hashCode(byte[])` 均吻合。按 48,000 Hz 累计的帧起点向下取整到微秒后与参考逐帧相同。此对照验证分帧与标称时间，PCM 和声道身份需单独验证。
