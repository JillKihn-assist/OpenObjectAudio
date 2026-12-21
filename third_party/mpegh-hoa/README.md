# MPEG-H HOA 方向节点

Jörg Fliege 的 [Integration nodes for the sphere](https://www.personal.soton.ac.uk/jf1w07/nodes/nodes.html) 提供 [900 个球面节点](https://www.personal.soton.ac.uk/jf1w07/nodes/900.txt)。每行前三列是笛卡尔坐标 X、Y、Z，第四列是积分权重。方向表按原文件顺序保留三个坐标的十进制字面量，省略权重。方向编号 1 至 900 对应数组下标 0 至 899。

来源页面标注 Copyright © 2000–2007 by Jörg Fliege，页面未列出再分发许可。项目的 Apache-2.0 许可适用于提取工具和自有代码。使用方应根据用途确认节点数据以及含有这些数据的二进制文件的使用和分发权限。

## 本地构建

默认构建关闭方向表。确认使用条件后，将原始 `900.txt` 保存在源码树外。在已配置 MPEG-H FD 解码器的独立构建目录中启用该选项，所需依赖为启用 AAC 解码的 FFmpeg、双精度 KISS FFT 和 Python 3.9 或更高版本。

```sh
cmake -S . -B build-hoa -DOOA_BUILD_STREAMS=ON \
  -DOOA_FFMPEG_PREFIX=/path/to/ffmpeg -DOOA_KISSFFT_PREFIX=/path/to/kissfft \
  -DOOA_MPEGH_HOA_NODES=/path/to/900.txt
cmake --build build-hoa --target ooa_mpegh_fd
```

CMake 离线运行[提取工具](../../tools/extract_mpegh_hoa_nodes.py)，按 [pinned.json](pinned.json) 校验原件和生成头文件的 SHA-256。请保留原始换行符。头文件仅供构建目录中的解码器编译使用，路径为 `generated/mpegh-hoa/ooa_mpegh_hoa_nodes.hpp`。启用后，链接该解码器的程序或库也可能包含节点数据。默认 SDK 请使用独立的构建目录，已有目录可通过 `-DOOA_MPEGH_HOA_NODES=` 关闭此选项并重新编译。
