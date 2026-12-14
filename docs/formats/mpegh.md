# MPEG-H 3D Audio 的 MHAS 分包检查

`ooa_streams inspect mhas INPUT` 从裸 MHAS 流的第一个包头开始，按声明长度逐包检查。输入由调用方识别并解封装。MP4 文件、MPEG-2 TS 和 IEC 61937 突发数据需先提取其中的 MHAS 字节。

包数按传输包统计。配置包、音频帧包与场景信息包分别对应类型 1、2、3。一个访问单元可以同时带主流和多个子流的音频帧包，包数无法直接换算为 PCM 样本数或播放时长。同步包为可选项，包内的同步字节属于当前载荷。[ATSC A/342-3:2026-04 §5.2](https://www.atsc.org/wp-content/uploads/2026/04/A342-3-2026-04-MPEG-H-System.pdf#page=12) 与 [Fraunhofer IIS 的 IEC 61937-13 说明](https://github.com/Fraunhofer-IIS/iec61937-13/wiki/Readers-guide-to-IEC61937%E2%80%9313) 分别说明了流封装与访问单元的组成。

## 包头与标签

[分包器](../../src/mpegh/mhas.cpp)按 ISO/IEC 23008-3 第 14 节的字段顺序，从最高位开始读取。每个字段采用 `escapedValue` 编码。当前段全为 1 时继续读下一段，最多三段，各段的无符号值相加。位宽见[公开包头示例表 3](https://data.epo.org/publication-server/rest/v1.2/publication-dates/2025-10-22/patents/EP4430601NWB1/document.pdf#page=60)，求值规则见 [ETSI ES 201 980 V4.3.0 表 8C](https://www.etsi.org/deliver/etsi_es/201900_201999/201980/04.03.00_50/es_201980v040300m.pdf#page=32)。

| 字段 | 各段位宽 | 编码上限 |
| --- | --- | --- |
| `MHASPacketType` | 3、8、8 | 517 |
| `MHASPacketLabel` | 2、8、32 | 4,294,967,553 |
| `MHASPacketLength` | 11、24、24 | 33,556,477 字节，仅计载荷 |

包头长 2–15 字节，载荷从下一字节开始。载荷字段和类型编号见 [ISO/IEC 23008-3:2019/Amd.1 表 220、223](https://cdn.standards.iteh.ai/samples/77254/6677dcacbdc04875bd016c01a1bb42cf/ISO-IEC-23008-3-2019-Amd-1-2019.pdf#page=11)，标签约束见 [ISO/IEC 23008-3:2026/FDAM 1 表 229](https://standards.iteh.ai/catalog/standards/iso/18520d32-7c8b-4c00-a56c-4203e4477872/iso-iec-23008-3-2026-amd-1)。

| 类型 | 标签范围 | 载荷检查 |
| --- | --- | --- |
| 6 同步 | 0 | 恰好一个字节 `A5`，完整包为 `C0 01 A5` |
| 1 配置、2 音频帧、3 场景信息 | 主流 1–16，子流 17 起 | 至少一个字节，内部语法待解码器验证 |
| 7 同步间隔 | 0 | `escapedValue(16,24,24)` 占 2、5 或 8 字节 |
| 9/10 CRC16、CRC32 | 保留原值，关联到后续包 | 分别为 2、4 字节 |
| 14 缓冲区信息 | 保留原值 | 仅含存在位和对齐位时为 1 字节，附带 `escapedValue(15,24,32)` 时共 2、5 或 9 字节 |
| 15/16 全局 CRC16、CRC32 | 0 | 保护范围头占 1 字节，总长分别为 3、5 字节 |
| 0 填充、11 描述符 | 0 | 按声明长度定界 |
| 12 用户交互、13 响度与动态范围控制 | 1–16 | 按声明长度定界 |
| 17 音频裁剪、22 响度 | 1 起 | 按声明长度定界 |
| 20/21 PCM 配置与数据 | 2049 起 | 按声明长度定界 |
| 其他类型 | 保留原值 | 按声明长度定界 |

## 分块与证据范围

库内的 [`probe_mhas_packet`](../../include/ooa/mhas_probe.hpp) 复用 OOA 的 `BitReader`，借用调用方字节。每次 `packet_ready` 交付一个包，按 `consumed_bytes` 前移。其余状态消费零字节。遇到 `need_input` 时保留当前包的全部前缀，追加数据后重新提交。最终调用设置 `at_end=true`，空输入返回 `end`，残缺包返回 `error`。错误停在当前包起点。

同步间隔和缓冲区信息的扩展字段在本包内读取，实际编码长度须与声明一致。CRC 包只核对字段长度和表中的标签范围。CRC 数值、保护范围和跨包标签关联留给流级校验。

[离线测试](../../tests/mhas_probe_tests.cpp)使用自写字节序列，检查逐包长度、扩展标签、分块截断、错标及载荷内嵌同步字节。分包结果只覆盖表中列出的条件。配置与帧的跨包关联、编解码 profile、对象和 HOA 信号、交互与渲染均待独立验证。此阶段仅使用 OOA 代码和 C++20 标准库。
