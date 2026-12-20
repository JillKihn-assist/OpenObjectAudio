# MPEG-H 双声道主节目离线解码

[`verify_mpegh_main.py`](../../tools/verify_mpegh_main.py) 从 MPEG-H 原始帧解出频谱并合成立体声 PCM。输入可以是[裸 MHAS](mpegh.md) 或[普通 MP4 的单流 `mhm1`、`mha1` 轨](mpegh-mp4.md)。脚本限于下述 LC 频域子集。它在源码树内独立运行，`ooa_streams` 负责分包与时序检查，libooa 和 SDK 的解码接口保持原有范围。

## 复现与导出

验证环境为 Python 3.13.12、[NumPy 2.5.3（BSD-3-Clause）](https://github.com/numpy/numpy/blob/v2.5.3/LICENSE.txt) 和带原生 USAC 解码器的 FFmpeg 9.1。另需 FFmpeg n9.1 的 [`libavcodec/aactab.c`（LGPL-2.1-or-later）](https://github.com/FFmpeg/FFmpeg/blob/n9.1/libavcodec/aactab.c)。从该文件读取频带边界、比例因子码表、上下文索引与算术概率表，预期 SHA-256 为 `dc26f9316026cd807617db09c72424ae2b19b07a1d9c19a45cc05ab9617a32ce`。码表由调用方提供，脚本只读数据，所有解码和比对均在本地进行。

以下命令从源码树根目录运行，`python` 指向已安装 NumPy 的环境。第一条命令运行自测。后两条分别导出裸流和 MP4 第二轨。输出路径须为空闲文件名，格式为 48 kHz、小端浮点 32 位、左右交错、无文件头。

```sh
python tools/verify_mpegh_main.py --streams build/ooa_streams --aactab /path/to/FFmpeg/libavcodec/aactab.c
python tools/verify_mpegh_main.py --streams build/ooa_streams --aactab /path/to/FFmpeg/libavcodec/aactab.c \
    --input stereo.mhas --output stereo.f32le
python tools/verify_mpegh_main.py --streams build/ooa_streams --aactab /path/to/FFmpeg/libavcodec/aactab.c \
    --input movie.mp4 --coded-stream 1 --output movie.f32le
```

可通过 `--ffmpeg` 指定外部命令路径。脚本以短片段为单位运行，文件上限 16 MiB，最多 4,096 个主访问单元（AU），单个音频帧或配置最多 65,536 字节，MHAS 计入包头。

## 帧与时序

- 单个主流、一个配置，LC Level 1–4、48 kHz、1,024 点帧长、参考布局 CICP 2，单个继承布局的双声道组。元素为可选 AudioPreRoll 和一个声道对。MHAS 还允许同步、缓冲信息和裁剪包。
- 每帧独立，左右声道均为频域模式，共用长正弦窗。每路可单独指定 `max_sfb`，范围 0–49。支持比例因子差分、带转义的算术码、提前结束和正负系数，量化绝对值上限 8,191。要求工具配置、接收端延迟补偿、元素长度标志、TNS、中侧或预测立体声、LTPF、混叠对称位和 FAC 等均关闭。
- 首帧可含一次预卷，要求一个独立前置 AU、沿用主配置或携带相同配置、关闭交叉淡化。先解前置 AU，保留其后半窗参与第一帧的重叠相加。初始无预卷时重叠缓存为零。每帧合成后才取 `timing` 指定的样本区间。预卷和末帧的后半窗均单独留在主节目时长之外。
- MP4 采用普通 32 位显式盒长，媒体时钟 48,000 刻度/秒，解码时间从 0 连续累计，每个样本时长须等于帧内裁剪后的点数。支持无编辑列表或一段 1 倍速非空编辑。起点按媒体刻度，时长按电影时钟换算，要求精确落在样本边界且整段位于媒体区间内。

[ISO/IEC 23008-9:2023 §5.4.6–9、§5.4.18–22、§5.10](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=20) 给出频域字段、比例因子范围、算术频谱与预卷约束。算术数据沿用 [ISO/IEC 23003-3:2020](https://www.iso.org/standard/76385.html) §7.4。独立帧重置上帧的算术上下文。每对系数影响后续符号的概率模型，实际解码到频带末尾或 `ARITH_STOP` 后，再按非零系数读取符号位并定位下一声道。

## PCM 证据

设频谱索引为 `k`、带符号量化值为 `q`、本频带比例因子为 `s`。先计算 `X[k] = q × ∛|q| × 2^((s − 100) / 4)`，再用 2,048 点逆 FFT 及前后相位旋转完成 IMDCT，施加正弦窗并与上帧重叠。导出的 PCM 来自这条路径。

自测用两种方法核对。第一种从自写的系数清单直接求[余弦和与窗函数](mpegh-reference.md#位流与波形)，逐点比较编辑前后的媒体信号。第二种将已定位的共用语法交给 [FFmpeg 9.1 USAC 解码器](https://github.com/FFmpeg/FFmpeg/blob/n9.1/libavcodec/aac/aacdec_usac.c)，比较所有未经裁剪的 AU，包括预卷。任一路的绝对误差上限为 `1e-6`。导出外部片段时执行第二种核对。

| 自写素材 | 主 AU + 预卷 | 媒体点数 | 编辑起点 | 输出点数 | 直接公式最大误差 | USAC 最大误差 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| MHAS | 12 + 0 | 11,888 | 0 | 11,888 | 3.73×10⁻⁹ | 2.24×10⁻⁸ |
| mhm1 | 12 + 1 | 11,888 | 928 | 10,960 | 3.73×10⁻⁹ | 2.24×10⁻⁸ |
| mha1 | 12 + 1 | 12,288 | 1,024 | 11,264 | 3.73×10⁻⁹ | 2.24×10⁻⁸ |
| 变长频谱 MHAS | 2 + 0 | 2,048 | 0 | 2,048 | 1.85×10⁻⁹ | 5.59×10⁻⁹ |
| 重复短算术段 MHAS | 2 + 0 | 2,048 | 0 | 2,048 | 3.73×10⁻⁹ | 1.50×10⁻⁸ |
| 变长与短算术段交替 MHAS | 4 + 0 | 4,096 | 0 | 4,096 | 3.73×10⁻⁹ | 1.50×10⁻⁸ |

点数按每声道统计，误差上界覆盖左右两路。前三行沿用[双频主节目](mpegh-reference.md)，两条 MP4 轨的编辑均跳过首个主 AU。变长频谱的左右频带数依次为 3/18 和 49/2，包含非零比例因子差、双系数转义、频谱索引 801 和提前结束。另检查了非独立帧、TNS、共用 LTPF、非零混叠对称位和频谱截断的拒绝路径。

短算术段向量左右各有一个频带，左路第 0 个系数为 +1，比例因子为 188，右路频谱为零。其 USAC 投影共 48 位，右路算术段占 `[42, 45)`。[FFmpeg 9.1 算术解码](https://github.com/FFmpeg/FFmpeg/blob/n9.1/libavcodec/aac/aacdec_usac.c#L839-L928)预读 14 位后回退，[带边界检查的位读取器](https://github.com/FFmpeg/FFmpeg/blob/n9.1/libavcodec/get_bits.h#L204-L208)最多计到包尾后 8 位。此例需计到 59，停在 56 会把第 42 位误作 FAC 标志。脚本先完整检查原帧，仅当投影的算术段末端加 14 超过投影位数加 8 时，才为外部 USAC 对照包追加一个零字节。原始 MPEG-H 帧少一个字节或多一个零字节都会被拒绝。

这些结果覆盖自写声道对的频域解码与样本选择。FFmpeg 消费投影后的 USAC 帧，双方共用相同概率表。完整 MPEG-H 参考解码器对原流的接受程度、整机延迟、响度、交互、对象和 HOA 渲染仍待独立验证。
