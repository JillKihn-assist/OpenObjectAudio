# MPEG-H FD 频谱表

[声道元素解码器](../../src/mpegh/cpe.cpp)使用 [FFmpeg 9.0.2 官方归档](https://ffmpeg.org/releases/ffmpeg-9.0.2.tar.xz)中 `libavcodec/aactab.c` 的八个整数数组。48 kHz 长窗和短窗各取一组频带边界，比例因子取码字和码长，算术解码取上下文键、回退索引和两组累积分布。

KBD 窗由 [OOA 的共用数学函数](../../src/audio_math.hpp)生成。长窗使用 1,024 点上升沿和 α=4，短窗使用 128 点上升沿和 α=6。复数立体声预测的 MDST 滤波器原型保留 α=4。窗函数与 [E-AC-3 的 256 点上升沿](../../src/backends/eac3_window.hpp)共用 I₀ 级数及归一化公式，后者取 α=5。

[后端配方](../../tools/build_ffmpeg_backend.py)构建解码前缀时调用[提取工具](../../tools/extract_mpegh_aac.py)，按[固定记录](mpegh-aac-pinned.json)校验归档、原文件和生成头文件的 SHA-256。`share/ooa/ooa_mpegh_aac.hpp` 只供 `ooa_mpegh_fd` 编译，数组在该编译单元中具有内部链接。CMake 核对头文件和同目录的 `ooa-mpegh-aac.json`。静态与动态后端使用相同的表。MPEG-H 的窗计算和频谱解码直接使用本地数据，保留 FFmpeg 的原始导出列表。

`aactab.c` 的版权归 Oded Shimon 和 Maxim Gavrilov。生成的头文件保留原始版权与 LGPL-2.1-or-later 声明。含 MPEG-H FD 的二进制会编入这些数据，替换 FFmpeg 动态库时表保持不变。对应源码材料包括原归档、提取工具和固定记录，许可文本见归档中的 `COPYING.LGPLv2.1`。表的来源和许可独立于 OOA 自有代码的 Apache-2.0 声明。

## 离线验证

以下命令在源码树根目录运行。`source` 也可指向解包后的 `libavcodec/aactab.c`。单文件输入只校验原文件和生成头，收据中的归档散列标识上游版本。

```sh
source=/path/to/ffmpeg-9.0.2.tar.xz
python3 -B tests/mpegh_aac.py "$source"
ctest --test-dir build -R '^ooa\.(audio_math|mpegh_(cpe|fd_cli|windows|fdp_python))$' --output-on-failure
```

[码流测试](../../tests/mpegh_aac.py)用七组自写频谱重编 38 个访问单元，逐字节比较原始载荷，覆盖长短窗切换、跨帧上下文、立体声预测和不同增益。频谱已包含闭环量化结果。PCM 对照由启用 MPEG-H FD 的构建运行，启用 [FDP](../mpegh-fdp/README.md) 后另测预测器。独立 Python 解码与 FFmpeg USAC 投影对照见[验证说明](../../docs/formats/mpegh-main.md)。
