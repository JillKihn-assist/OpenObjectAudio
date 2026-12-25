# MPEG-H FD 频谱表

[原生声道解码器](../../src/mpegh/cpe.cpp)和[离线验证器](../../tools/verify_mpegh_main.py)共用 [spectral.hpp](spectral.hpp)。表来自 [Ittiam Systems 的 libxaac 编码器](https://github.com/ittiam-systems/libxaac/tree/797de4d1e90e8bcfc19fdae6923a116d761ba0d5/encoder)。编译直接使用仓库中的整数数据，无需外部编解码器、源码归档或生成步骤。频域预测的两组可选抽头见 [FDP](../mpegh-fdp/README.md)。

## 数据与变换

[固定记录](pinned.json)列出上游提交、原文件和生成头的 SHA-256。OOA 只选用以下与 [ISO/IEC 23003-3](https://www.iso.org/standard/76385.html) 频域编码共用的数据。

| libxaac 原件 | 生成内容 |
|---|---|
| [iusace_psy_rom.c](https://github.com/ittiam-systems/libxaac/blob/797de4d1e90e8bcfc19fdae6923a116d761ba0d5/encoder/iusace_psy_rom.c#L54-L64) | `iusace_sfb_48_1024` 和 `iusace_sfb_48_128` 分别给出 49 个长窗和 14 个短窗频带的末端。各在首项前加入起点 0。 |
| [ixheaace_huffman_rom.c](https://github.com/ittiam-systems/libxaac/blob/797de4d1e90e8bcfc19fdae6923a116d761ba0d5/encoder/ixheaace_huffman_rom.c#L23-L45) | `iusace_huffman_code_table` 按比例因子差值 −60 至 +60 排列，拆出码长和码字。解码器在编译期构造前缀树。 |
| [iusace_rom.c](https://github.com/ittiam-systems/libxaac/blob/797de4d1e90e8bcfc19fdae6923a116d761ba0d5/encoder/iusace_rom.c#L2251-L2687) | 算术模型映射和两组 14 位累积频数。高位符号有 64 组、每组 17 项，低位符号有 3 组、每组 4 项。 |

上下文由 17 位邻域历史与 3 位转义层级构成。上游的 742 个键各自指定精确命中时的模型，键之间采用后一个键对应的回退模型。[提取工具](../../tools/extract_mpegh_aac.py)将这两种选择合并为 1,314 个连续区间，最后一个区间止于 `0xfffff`。每项的高位为区间末端，低字节为模型编号。解码时对 `context << 8` 做一次二分查找即可取得该编号。

## 复现

从仓库根目录运行。第一项用自写的量化频谱重编声道对、单声道、纯对象与声床加对象的 13 组 71 个访问单元，覆盖长短窗切换、跨帧历史、预测立体声与增益变化。另有五组 HOA 序列共 29 个访问单元，每组各重编带原 HOA 元数据和纯声床两种载荷。合计逐字节核对 129 个载荷。

```sh
python3 -B tests/mpegh_aac.py
```

完整复核另需本地的 [libxaac 固定版本](https://codeload.github.com/ittiam-systems/libxaac/tar.gz/797de4d1e90e8bcfc19fdae6923a116d761ba0d5)。将 `source` 指向解包根目录。提取器核对三个 ROM 文件及两份许可材料，再核对生成头的摘要。带原件的测试逐一比较全部 1,048,576 个上下文所选的分布。

```sh
source=/path/to/libxaac-797de4d1e90e8bcfc19fdae6923a116d761ba0d5
python3 -B tools/extract_mpegh_aac.py "$source" build/mpegh-aac
cmp third_party/mpegh-aac/spectral.hpp build/mpegh-aac/spectral.hpp
python3 -B tests/mpegh_aac.py "$source"
```

[原生测试](../../tests/mpegh_cpe_tests.cpp)以直接余弦求和核对解码后的实际 PCM。更多主节目与外部 USAC 投影对照见[验证说明](../../docs/formats/mpegh-main.md#独立验证器)。

## 归属

三个 ROM 文件标注 Copyright (C) 2023 The Android Open Source Project，原始开发和贡献者为 Ittiam Systems Pvt. Ltd, Bangalore。生成头保留文件头及 OOA 的修改说明。上游 [LICENSE](LICENSE) 和 [NOTICE](NOTICE) 另载 2018 年的项目声明，随二进制分发时一并保留。Apache-2.0 的专利授权范围见许可第 3 条，具体编解码用途的其他专利许可须单独评估。
