# 自适应 A-JOC 解码器对照

[脚本](verify.py)把同一组[自写 SIMPLE 码流](../../tests/fixtures/ac4_adaptive.py)送给 libooa 和 [ICL Forge](https://github.com/iainchesworthlabs/iclforge/tree/ab43041f4aff21daaeb1b44b99961d639a3be79a/libs/ac4)。两套解码器各自输出 Core 下混对象与 Full 干声重构对象。对照覆盖对象顺序、LFE、属性更新、输出帧长和部分 PCM。商业编码器与实际渲染器另行验收。

## 运行

libooa 使用启用 `--with-ac4-ajoc` 的 ABI 1.73 或更新版本。参考端采用 ICL Forge 提交 `ab43041f4aff21daaeb1b44b99961d639a3be79a`，双精度解码，[GPL-3.0-or-later](https://github.com/iainchesworthlabs/iclforge/blob/ab43041f4aff21daaeb1b44b99961d639a3be79a/README.md#L429-L436)。[独立驱动](icl.cpp)只链接参考库，其公开头文件用到 C++23。libooa 与 SDK 保持原有构建依赖。脚本使用 Python 3.10 以上及 NumPy，实测组合为 Python 3.13 和 NumPy 2.5.3。

在仓库根目录运行。设置 `ICL_INCLUDE` 为包含 `iclforge/ac4` 和 `iclforge/base` 的头文件目录，`ICL_LIBRARY` 为参考端静态库路径，`LIBOOA` 为待测动态库路径。使用上游分拆的静态库时，在 `"$ICL_LIBRARY"` 后追加其依赖库路径。

```sh
work=$(mktemp -d)
c++ -std=c++23 -I"$ICL_INCLUDE" tools/ac4_interop/icl.cpp "$ICL_LIBRARY" -o "$work/icl-ref"
python3 -B tools/ac4_interop/verify.py --icl "$work/icl-ref" --libooa "$LIBOOA" --output "$work/compare.json"
```

结果记录两个二进制文件和每组输入的 SHA-256。每种模式使用 131 组八帧节目。帧率索引 13 的 92 组覆盖 44.1 和 48 kHz、1–16 路全频下混、可选 LFE 和末组三轨的两种编码。索引 0–12 各用 1、5、16 路全频加 LFE 核对帧长和可见更新。两套采样率转换器的滤波器各有设计，波形对照仅对索引 13 执行。

## 结果口径

- Core 使用第一段 OAMD，Full 使用第二段。Core 在四路及以上显式启用 Qin 顺序。[ICL Forge 的实现说明](https://github.com/iainchesworthlabs/iclforge/blob/ab43041f4aff21daaeb1b44b99961d639a3be79a/libs/ac4/ERRATA.md#L3019-L3027)也采用这一读法。对照按交付顺序逐路进行，保留每路的谱线与幅度差别。
- `metadata_lag` 是参考库报告的延迟。脚本在此偏移处逐条核对更新时间、渐变长度、信号序号、LFE 身份、活动状态、增益、优先级及全频对象的三维位置。`after_window` 统计八帧节目结束时仍在参考库内部的更新。另起进程重放，索引 13 追加两帧编码静音，其余索引有延后更新时追加六帧。续帧的音频与元数据均按正常语法编码，保留矩阵，无新位置更新。确认原窗口的时钟、属性和 PCM 完全相同后，核对延后的全部属性。`continuation_sha256` 记录这六帧的摘要。
- 索引 13 下，ICL Forge 的 OAMD 相对 OOA 延后 1,313 点，PCM 则延后 2,337 点。两者相差半个 IMDCT 帧，来自两套输出时间原点的选择。每组记录 `metadata_lag_only_max`，反映对 PCM 仅平移 1,313 点时的最大误差。两套接口的音频与属性同步关系仍有差异。
- OOA 保留 IMDCT 数值尺度，[参考库](https://github.com/iainchesworthlabs/iclforge/blob/ab43041f4aff21daaeb1b44b99961d639a3be79a/libs/ac4/src/decoder/pcm/substream_pcm.cpp#L36-L52)以 1 为满刻度。脚本将参考 PCM 乘 32,768 后按 `pcm_lag` 比较，同时用共同区间的最小二乘估计 `measured_scale`。每路误差上限是该路 OOA 峰值的 4×10⁻⁷。
- 两库在首个控制时隙附近的输出有差异。[QMF 时钟](../../docs/formats/ac4-ajoc.md#qmf-时钟与边界)的合成窗长 640 点，索引 13 的起点裁去 289 点。把剩余部分向上取到 32 点网格，头 352 点单列 `startup_max`。其余共同区间统计 `max_abs` 和 `max_relative`。末尾 2,337 个采样点由续帧排空后另记 `tail_max`，也计入 `max_abs`。原始窗口内的八帧为统计范围。
