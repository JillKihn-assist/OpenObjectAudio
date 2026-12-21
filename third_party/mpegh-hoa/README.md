# MPEG-H HOA 可选数据表

方向节点、Huffman 码表和向量码本可分别启用。三个选项默认关闭，输入原件和生成头文件都保存在源码树外。

## 方向节点

Jörg Fliege 的 [Integration nodes for the sphere](https://www.personal.soton.ac.uk/jf1w07/nodes/nodes.html) 提供 [900 个球面节点](https://www.personal.soton.ac.uk/jf1w07/nodes/900.txt)。每行前三列是笛卡尔坐标 X、Y、Z，第四列是积分权重。方向表按原文件顺序保留三个坐标的十进制字面量，省略权重。方向编号 1 至 900 对应数组下标 0 至 899。

来源页面标注 Copyright © 2000–2007 by Jörg Fliege，页面未列出再分发许可。项目的 Apache-2.0 许可适用于提取工具和自有代码。使用方应根据用途确认节点数据以及含有这些数据的二进制文件的使用和分发权限。

### 方向表构建

默认构建关闭方向表。确认使用条件后，将原始 `900.txt` 保存在源码树外。在已配置 MPEG-H FD 解码器的独立构建目录中启用该选项，所需依赖为启用 AAC 解码的 FFmpeg、双精度 KISS FFT 和 Python 3.9 或更高版本。

```sh
cmake -S . -B build-hoa -DOOA_BUILD_STREAMS=ON \
  -DOOA_FFMPEG_PREFIX=/path/to/ffmpeg -DOOA_KISSFFT_PREFIX=/path/to/kissfft \
  -DOOA_MPEGH_HOA_NODES=/path/to/900.txt
cmake --build build-hoa --target ooa_mpegh_fd
```

CMake 离线运行[提取工具](../../tools/extract_mpegh_hoa_nodes.py)，按 [pinned.json](pinned.json) 校验原件和生成头文件的 SHA-256。请保留原始换行符。头文件仅供构建目录中的解码器编译使用，路径为 `generated/mpegh-hoa/ooa_mpegh_hoa_nodes.hpp`。启用后，链接该解码器的程序或库也可能包含节点数据。默认 SDK 请使用独立的构建目录，已有目录可通过 `-DOOA_MPEGH_HOA_NODES=` 关闭此选项并重新编译。

## 标量向量 Huffman 码表

[固定的 libmpegh 原件](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_rom.c#L395)中，`ia_hoa_frame_huffman_table` 为十种量化精度各提供五张表，共 525 个码字。每个条目由幅度类别、码长和码值组成。[提取工具](../../tools/extract_mpegh_hoa_huffman.py)只读取这组数据和文件头的许可声明，生成逐位解码树。[huffman.json](huffman.json) 固定源文件与生成头的 SHA-256。位宽、码表选择及差分重构见[向量解码](../../docs/formats/mpegh-main.md#huffman-标量向量)。

### 使用条件

原件版权归 Ittiam Systems Pvt. Ltd.。使用和分发请一并核对固定版本的 [README](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/README.md#L320-L330)、[LICENSE](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/LICENSE)、[LICENSE2](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/LICENSE2) 和原文件头。上游标明 BSD-3-Clause-Clear，并在 LICENSE2 单列专利要求及名称使用限制。源码分发需保留版权、许可条件和免责声明。分发含表的二进制时需在随附材料中保留相应声明。专利授权须按用途另行确认。

### Huffman 表构建

确认适用条件后，将 [impeghd_hoa_rom.c](https://raw.githubusercontent.com/ittiam-systems/libmpegh/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_rom.c) 按原字节保存。CMake 离线生成 `generated/mpegh-hoa/ooa_mpegh_hoa_huffman.hpp`。OOA 解码器使用生成的数据。发布含表的产物前请核对随附的许可材料。

```sh
cmake -S . -B build-huffman -DOOA_BUILD_STREAMS=ON \
  -DOOA_FFMPEG_PREFIX=/path/to/ffmpeg -DOOA_KISSFFT_PREFIX=/path/to/kissfft \
  -DOOA_MPEGH_HOA_HUFFMAN=/path/to/impeghd_hoa_rom.c
cmake --build build-huffman --target ooa_shared ooa_streams
ctest --test-dir build-huffman -R mpegh_vectors --output-on-failure
```

## 向量码本

`OOA_MPEGH_HOA_CODEBOOK` 使用与 Huffman 表相同的 [ROM 文件](https://raw.githubusercontent.com/ittiam-systems/libmpegh/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_rom.c)。[提取工具](../../tools/extract_mpegh_hoa_codebook.py)按 [codebook.json](codebook.json) 校验原件和生成头文件 `ooa_mpegh_hoa_codebook.hpp`。它保留原文件头的许可声明，使用条件见[上文](#使用条件)。提取范围如下。

| ROM 中的数据 | 用途 |
| --- | --- |
| [256 × 8 权重](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_rom.c#L10016) | 多项码本向量的幅度 |
| [一至三阶矩阵](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_rom.c#L10314) | 码本 7，每行一个向量，按 ACN 顺序排列 |
| [前 34 个 CICP 方向](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_rom.c#L11028-L11041) | 码本 1、2。方位角沿用原值，仰角由余纬角余弦作反正弦后取最近整数度 |

码本 3 根据角度公式生成。码本 0 另需[方向节点](#方向节点)。启用全部表并运行[逐项对照](../../docs/formats/mpegh-main.md#码本量化向量)时，在仓库根目录运行以下命令。只需码本 1、2、3、7 时，可省略 `OOA_MPEGH_HOA_NODES` 和 `OOA_MPEGH_HOA_HUFFMAN`，运行常规 CTest。

```sh
rom=/path/to/impeghd_hoa_rom.c
nodes=/path/to/900.txt
cmake -S . -B build-vq -DOOA_BUILD_STREAMS=ON \
  -DOOA_FFMPEG_PREFIX=/path/to/ffmpeg -DOOA_KISSFFT_PREFIX=/path/to/kissfft \
  -DOOA_MPEGH_HOA_CODEBOOK="$rom" -DOOA_MPEGH_HOA_NODES="$nodes" -DOOA_MPEGH_HOA_HUFFMAN="$rom"
cmake --build build-vq --target ooa_shared ooa_streams
ctest --test-dir build-vq -R mpegh_codebook --output-on-failure
# macOS 单配置构建
python3 -B tests/mpegh_codebook.py build-vq/libooa.dylib python build-vq/ooa_streams \
  --rom "$rom" --nodes "$nodes" --huffman "$rom" --sweep
```
