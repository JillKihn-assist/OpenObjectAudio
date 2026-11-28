# JOC 48 kHz 环绕相位模型

`JocSignalProfile::ooa_phase_48k_v1` 用于 48 kHz JOC 配置 3、4。该模型的系数由公开已知源和 OOA 的 QMF 基函数独立求得，提供带有误差记录的环绕相位复原。配置 0、1、2 使用 `unshifted`。公共切片同时携带 profile 与实际时钟合同。

## 算法

每个 QMF 时隙包含 64 个样本。物理时隙为 t，延迟后的分析时隙为 k=t−10。配置 3 的列为 L、R、C、Ls、Rs；配置 4 再增加 Tfl、Tfr。仅 Ls/Rs 使用相位算子：

- 最低子带为 `sum(h[d] * A[0,k-d], d=-10..10)`，h 为对称复数 FIR。
- 其余 63 个子带使用 `-i * A[band,k]`。
- 前方和高度列使用 `A[band,k]`，全部列随后与当前矩阵 `M[t]` 相乘。

实现以有限环形历史执行这组方程。对象分支的 clip gain 在 QMF 分析之前恢复；LFE 使用相同幅度后进入样本延时线。JOC 参数矩阵沿用当前物理时隙。[增益合同](../formats/eac3-joc.md#对象分支的-clip-gain)

未移相 QMF 的公共延迟为 577 个样本，尾部为 1152。移相 profile 加入 640 样本等待，公共时钟偏移为 1217，完整滤波尾部为 2432（38 个时隙）。各切片的 `JocSignalInfo::timing` 是消费方的依据；既有类常量仅表达未移相路径。环绕算子的频率相关相角还带来相应群延迟，公共偏移表达统一的媒体时钟。

流首采用零历史，配置变化、seek 和 reset 清除滤波状态。EOF 使用最后编码端点排空滤波历史，矩阵处理按其 24 时隙生命周期分段保持端点。该 profile 当前适用于 48 kHz；其他移相采样率有独立的能力错误。

## 系数来源与复算

自算参数化相位曲线为：

```text
theta(f) = (pi/2) * sin((pi/2) * min(f/75.28, 1))
```

75.28 Hz 来自已知源的低频相位拟合。对 QMF 的 64 个冲激相位构造直达、最低带实/虚响应及高带旋转响应，再对 0..1500 Hz 的整数频点等权求解 22 个实参数，得到 21 个对称复抽头。校准用 [ICLForge 固定素材及生成方程](https://github.com/iainchesworthlabs/iclforge/tree/5b4d9cd23663458b4d3b84d1666383eca310c957/testdata/object-fixture)；QMF 采用 [TS 103 420](https://www.etsi.org/deliver/etsi_ts/103400_103499/103420/01.02.01_60/ts_103420v010201p.pdf) 的分析、合成与窗口定义。

`tools/design_joc_phase.py` 使用 NumPy 和本地提取的标准窗口复算系数，包含全部 64 个冲激相位，无网络或媒体依赖。原始校准记录与厂商数据比较分别保存。命令中的 `tables.json` 来自 `tools/extract_etsi_tables.py`。

```sh
python3 tools/design_joc_phase.py /path/to/etsi-tables/tables.json
```

本机 NumPy 2.3.5 的复算与实现系数最大复数差为 1.54×10⁻¹⁴。NumPy 是离线数值工具依赖，采用 BSD-3-Clause；运行时核心使用固定 KISS FFT。[NumPy 许可](https://github.com/numpy/numpy/blob/v2.3.5/LICENSE.txt)

## 计量与范围

独立离线方程与生产工作器使用同一原生基础 PCM 和解出的矩阵，分别排列双边卷积、物理时间乘法与合成。四份配置 3/4 文件共 175 个 AU，对象行最大绝对差为 3.70×10⁻⁸；LFE 延时后逐样本一致。该对照复用了 OOA QMF，覆盖相位、卷积和调度实现。

另与作者方程比较 35 个配置 3 激励和配置 4 的七个主要音调。配置 3 的最大载频相角误差约 0.200°，最低有符号相关为 0.991；幅度包含有损编码与矩阵误差。自算模型与外部公开的 14 个比较频点最大相角差为 0.176°、幅值差为 0.00163。这些点未参与本次系数求解，外部比较不属于盲测。[外部算子测量](https://github.com/blast1see/oadec/blob/e3ab44b8fd6221b6a256916813201eb085175e1c/docs/audit/evidence/engine-round-2026-11/49-the-operator-on-the-lowest-subband.json)

其他采样率、强环绕高频的编码端参考、非单位增益实节目、真实启停端点及厂商逐对象 RAW PCM 对等性仍有各自的验证门槛。语法、对象绑定、目标扬声器渲染和物理设备声场分别验收。
