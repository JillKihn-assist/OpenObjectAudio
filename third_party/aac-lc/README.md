# AAC-LC 频谱与分带表

[tables.hpp](tables.hpp) 提供 11 个频谱 Huffman 码本、1024 点长窗与 128 点短窗的比例因子频带边界，以及各采样率的时域噪声整形（TNS）频带上限。数据来自 [Ittiam Systems libxaac](https://github.com/ittiam-systems/libxaac/tree/797de4d1e90e8bcfc19fdae6923a116d761ba0d5) 的编码器 ROM。编译直接使用这些只读整数表。比例因子差值 −60 至 +60 的 121 个码字与 [MPEG-H FD 表](../mpegh-aac/README.md) 共用。

## 码字与符号

[提取器](../../tools/extract_aac_lc.py) 从 [ixheaace_rom.c 的 Huffman 表](https://github.com/ittiam-systems/libxaac/blob/797de4d1e90e8bcfc19fdae6923a116d761ba0d5/encoder/ixheaace_rom.c#L807-L1107) 提取码字和码长。码本 1 至 10 两两共用码长数组，奇数码本取高字节，偶数码本取低字节。码本 11 单独存储码长。

`ooa::aac::tables::codebook(id)` 按系数元组的字典序返回 `{code, bits}`，最右一维变化最快。`code` 右对齐，按 `bits` 指定的位数从高位向低位读取，保留前导零。独立符号位和转义载荷另读。

| 码本 | 每个符号的系数数 | 单个系数的码本取值 | 每本符号数 |
|---|---:|---|---:|
| 1、2 | 4 | −1 至 1 | 81 |
| 3、4 | 4 | 0 至 2 的幅值 | 81 |
| 5、6 | 2 | −4 至 4 | 81 |
| 7、8 | 2 | 0 至 7 的幅值 | 64 |
| 9、10 | 2 | 0 至 12 的幅值 | 169 |
| 11 | 2 | 0 至 16 的幅值，16 表示转义 | 289 |

## 分带与 TNS

`offsets(rate_index, short_window)` 将 [sfb_info_tab](https://github.com/ittiam-systems/libxaac/blob/797de4d1e90e8bcfc19fdae6923a116d761ba0d5/encoder/ixheaace_rom.c#L1156-L1477) 的各带宽度从 0 累加到 1024 或 128，频带 i 覆盖相邻边界之间的左闭右开区间。`tns_max_bands` 取 [AAC-LC 的长短窗列](https://github.com/ittiam-systems/libxaac/blob/797de4d1e90e8bcfc19fdae6923a116d761ba0d5/encoder/ixheaace_rom.c#L1607-L1620)，返回可应用 TNS 的频带数上限。

`rate_index` 对应 `samplingFrequencyIndex` 0 至 12。相同边界共用一份数组，TNS 上限按索引分别存储。例如 48 和 44.1 kHz 共用频带边界，长窗 TNS 上限分别为 40 和 42。7350 Hz 依照上游 [AAC 解码器的采样率映射](https://github.com/ittiam-systems/libxaac/blob/797de4d1e90e8bcfc19fdae6923a116d761ba0d5/decoder/ixheaacd_initfuncs.c#L443-L459) 采用 8000 Hz 的分带和 TNS 参数，长短窗上限分别为 39 和 14。

## 复现与核对

[固定记录](pinned.json) 列出原件、校验用 ROM、生成头和许可文件的 SHA-256。以下命令在仓库根目录执行。[离线测试](../../tests/aac_lc_tables.py) 编译一个 C++20 程序，通过表查询接口检查 1,241 个频谱符号和 121 个比例因子符号的前缀唯一性与完整性，并检查 13 档采样率各自的两种窗长、分带和 TNS 上限。可用 `--cxx` 指定编译器。

```sh
python3 -B tests/aac_lc_tables.py
```

完整复核需先解包 [固定源码归档](https://codeload.github.com/ittiam-systems/libxaac/tar.gz/797de4d1e90e8bcfc19fdae6923a116d761ba0d5)。测试从编码器 ROM 重建表，再将码字按位流顺序排列，逐项比对 [解码器 ROM](https://github.com/ittiam-systems/libxaac/blob/797de4d1e90e8bcfc19fdae6923a116d761ba0d5/decoder/ixheaacd_aac_rom.c) 中的符号和码长，并核对每个频带的宽度与 TNS 上限。该验证覆盖表数据，PCM 解码精度另由端到端测试评估。

```sh
source=/path/to/libxaac-797de4d1e90e8bcfc19fdae6923a116d761ba0d5
python3 -B tools/extract_aac_lc.py "$source" build/aac-lc
cmp third_party/aac-lc/tables.hpp build/aac-lc/tables.hpp
python3 -B tests/aac_lc_tables.py "$source"
```

## 归属

编码器原件标注 Copyright (C) 2023 The Android Open Source Project，原始开发和贡献者为 Ittiam Systems Pvt. Ltd, Bangalore。生成头保留原文件头和 OpenObjectAudio 的修改说明。随附上游 [LICENSE](LICENSE) 和 [NOTICE](NOTICE)。
