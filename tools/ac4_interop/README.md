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

## 高帧率分片

使用启用 `ac4_hfr` 的 ABI 1.84 或更新版本和同版 [C++ 适配器](icl.cpp)。

```sh
python3 -B tools/ac4_interop/verify.py --icl "$work/icl-ref" --libooa "$LIBOOA" --hfr --output "$work/hfr.json"
```

`--hfr` 额外运行 11 种[传输和编码帧率组合](../../docs/formats/ac4.md#分片对象解码)。每组使用 1、5、16 路全频下混及一条独立 LFE，持续 8 个编码帧。两端均直接读取各传输帧的压缩数据。适配器核对每组前 F−1 片的等待和末片交付。OOA 报告首片的物理序号，ICL Forge 报告首片序号除以 F 的商。

| 模式 | 分片配置 | 传输帧 | 编码帧 | 跨库核对的对象更新 | 每套解码器内部核对的 PCM 值 |
| --- | ---: | ---: | ---: | ---: | ---: |
| Core | 33 | 672 | 264 | 2,200 | 3,361,150 |
| Full | 33 | 672 | 264 | 2,464 | 3,764,488 |

连续输入的输出长度和补偿延迟后的对象属性逐项相同。PCM 单独在各库内比较分片与完整帧，结果逐值相同。上述数据不含用于取回延后更新的续帧。各库采用不同的采样率转换器，跨库波形误差的统计仍限索引 13。

### 拼接时钟的差异

`splice_clocks` 用三个完整编码帧观察切源，第二帧的首片序号为 0。分数帧率下，每种组合交叉选择五种继承相位与五种恢复相位。报告保存各组传输序号、输入摘要和双方的三帧长度。下表按 OOA 减 ICL Forge 统计第二帧长度的差值。

| 传输索引 | 每帧片数 | −1 点 | 相同 | +1 点 |
| --- | ---: | ---: | ---: | ---: |
| 8 | 2 | 4 | 17 | 4 |
| 11 | 2 | 6 | 13 | 6 |
| 11 | 4 | 4 | 17 | 4 |

例如索引 11 的两片输入序号为 `0,1 / 0,7 / 8,9` 时，两端依次交付 800、802、801 点与 800、801、801 点。75 组的前后两帧长度始终相同。拼接帧长度差会保留在后续累计样本位置中。

OOA 使用 [Part 2 §5.11 表 47](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=110)的传输帧时钟。首片 0 继承上一传输帧的下一相位，随后按实际序号恢复。[ICL Forge 的解释](https://github.com/iainchesworthlabs/iclforge/blob/ab43041f4aff21daaeb1b44b99961d639a3be79a/libs/ac4/ERRATA.md#L451-L470)按整组的编码序号定相。两种定相规则在 28 组切源时产生差异，仍需外部编码器与解码参考裁定。

每组使用六个全频对象和一条 LFE。每帧偏移 53 点处更新全部信号，拼接帧另在第二片内更新一次（索引 8 偏移 917 点，索引 11 偏移 501 点）。四个续帧排空参考端的延后更新。脚本按输入给定的时刻和信号序号逐项核对每组 28 条更新，共 2,100 条。报告中的 `relock_sample` 按两种时钟规则推算，`metadata_lags` 由两端的实际输出计算。

- 编码时钟：两种规则都让首片 0 继承上一相位。OOA 从第二片起按传输序号恢复新源的相位，ICL Forge 到下一编码帧才恢复。第二片恢复在继承相位的下一相位时两种规则相同。其余 60 组从拼接帧第二片的首个样本起不同，`relock_sample` 记录该位置。其中 28 组的拼接帧长度相差一点，另 32 组长度相同。
- 重采样余量：从第二片起，OOA 的滤波器中心相对按 ICL Forge 规则计算的位置整体平移 0.2 至 0.8 个输出样本，平移跨过整数时帧长加减一点。64 点前瞻和拼接两侧的隔离与相位规则无关。
- 对象更新时间：两库把每条更新放在所属编码帧的同一偏移处，落在第二片内的更新也一样。拼接帧及之前的 `metadata_lag` 不变，之后各帧的更新随拼接帧长度差移动一点。

本地实验只把第二片及之后的相位改为接续继承相位，所得 75 组帧长和全部更新位置均与 ICL Forge 相同。在同一 libooa 内，拼接帧第二片之前和拼接后整帧的 PCM 与默认规则逐位相同。帧率索引 5–7、9、10 和 12 的 8 种整数帧率组合按同样的相位网格各切 25 组，两库帧长和更新延迟一致。该实验改动未合入，选用哪种规则仍待外部参考。

## 分别测量 OAMD 和 PCM 延迟

延迟按 ICL Forge 样本位置减去 OOA 样本位置计算。正值表示同一事件在 ICL Forge 的输出中较晚出现。Core 使用第一段 OAMD，Full 使用第二段。四路及以上的 Core 显式启用 [Qin 顺序](https://github.com/iainchesworthlabs/iclforge/blob/ab43041f4aff21daaeb1b44b99961d639a3be79a/libs/ac4/ERRATA.md#L3019-L3027)。信号按交付顺序逐路比较。

### 属性更新

按 [Part 2 §5.9.2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=98)，将帧内更新偏移加到所属编码帧的首样本位置。脚本在两条完整时间线上按时刻和信号序号配对，核对渐变长度、LFE 身份、活动状态、增益、优先级及全频对象的三维位置。所有配对的样本差必须相同，该差记为 `metadata_lag`。随后与参考库报告的 `reported_latency` 核对。

`after_window` 统计八帧节目结束时仍待交付的更新。索引 13 另起进程重放并追加两帧编码静音，其他索引在更新尚未交齐时追加六帧。续帧保留矩阵，无新位置更新，摘要记为 `continuation_sha256`。重放须保持原窗口的时钟、属性与 PCM 完全相同。跨帧更新按实际交付位置计时。

### 波形

索引 13 的每帧长 2,048 点。OOA 保留 IMDCT 数值尺度，[参考库](https://github.com/iainchesworthlabs/iclforge/blob/ab43041f4aff21daaeb1b44b99961d639a3be79a/libs/ac4/src/decoder/pcm/substream_pcm.cpp#L36-L52)以 1 为满刻度。脚本将参考 PCM 乘 32,768，以 OOA 的第 2 至第 7 帧为模板，在参考端的十帧输出中搜索全部整数偏移。范围为 −2,048 至 +6,144 点，包含实测位置前后各一整帧的候选。

先用模板中绝对值最大的样本筛选候选，再逐点核对全部信号。每路误差须小于该路 OOA 对照区间峰值的 4×10⁻⁷。全体信号须有唯一共同偏移 `pcm_lag`，无解或多解均报错。搜索仅使用波形，完成后再核对两种延迟及差值。

[QMF 合成窗](../../docs/formats/ac4-ajoc.md#qmf-时钟与边界)长 640 点，索引 13 的起点裁去 289 点。把剩余部分向上取到 32 点网格，头 352 点单列 `startup_max`。其余八帧窗口内的样本均按实测偏移核对，统计 `max_abs`、`max_relative` 和最小二乘尺度 `measured_scale`。由续帧排空的末尾样本另记 `tail_max`，也计入 `max_abs`。

### 固定参考版本的结果

启用 `--hfr` 时，Core 和 Full 合计 328 组、24,384 条更新，其中 1,484 条在原窗口之后交付。索引 13 的 184 组波形均测得以下延迟，覆盖 44.1 和 48 kHz。

| 字段 | 样本数 |
| --- | ---: |
| `metadata_lag` | 1,313 |
| `pcm_lag` | 2,337 |
| `pcm_minus_metadata_lag` | 1,024 |

将两端 PCM 对齐后，ICL Forge 的属性更新比 OOA 早半个 IMDCT 帧。`metadata_lag_only_max` 保留仅按属性延迟平移 PCM 时的最大误差。[Part 1 §6.2.18](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=272)将组合缓冲区的半帧位置作为建议的音视频时间戳参考点。两种延迟分别成立，音频与属性的相对时序仍有差异。
