# ETSI 标准表

## TS 103 420 电子附件

V1.2.1 的电子附件提供 Annex A.1 的六棵 JOC Huffman 树，以及 §7.4 的 QMF 原型窗口 QWIN（`prot64`）。固定来源、压缩包及包内 C 文件的 SHA-256 见 [pinned.json](pinned.json)。[ETSI 规范](https://www.etsi.org/deliver/etsi_ts/103400_103499/103420/01.02.01_60/ts_103420v010201p.pdf)

从仓库根目录运行以下命令，将本地固定版本附件转换为 C++ 头文件、JSON 数值和来源记录。输出目录可设在构建目录或临时目录中。

```sh
python3 tools/extract_etsi_tables.py /path/to/ts_103420v010201p0.zip /tmp/ooa-etsi
```

`ooa_etsi_tables.hpp` 保留六棵树的表名和 `prot64` 的原始 C float 字面量。树的正值指向子节点，负值编码符号 `-node-1`。根节点下标为零。`tables.json` 中的窗口值先舍入至 IEEE 754 binary32。`provenance.json` 记录版本、来源及两份输出的 SHA-256。CMake 将参与编译的头文件与生成记录和固定摘要核对，官方表测试通过其绝对路径包含该文件。已有输出可用同一条命令重新生成。提取和构建均可离线执行。

## 安装记录与使用范围

SDK 的 `share/OpenObjectAudio/licenses/manifest.json` 按构建选项记录使用的表。启用任一标准表时，`licenses/etsi/` 随附[来源和权利说明](NOTICE.md)。单独安装 `stream-tools` 时，DTS 和 AC-4 表的记录及说明分别位于 `share/OOAStreams/<组件名>/` 和 `share/OOAStreams/etsi/`。规范原文、电子附件和生成头留在本机。

| 构建选项 | 记录 | 数据来源与核对项 |
| --- | --- | --- |
| `OOA_ETSI_TABLES_DIR` | `etsi` | TS 103 420 的 JOC Huffman 码和 QWIN，包含 ETSI 与 EBU 权利声明 |
| `OOA_ETSI_ISF_TABLES_DIR` | `isf` | TS 103 190-2 的 ISF 系数。用于 E-AC-3/OAMD 或 TrueHD 对象渲染时，需另行核对跨规范用途 |
| `OOA_DTS_CORE_TABLES_DIR` | `dts-core` | TS 102 114 的 Core 和 Express 表，额外测量数据见可选的 `vq` 字段 |
| `OOA_DTS_ACE_TABLES_DIR` | `dts-ace` | TS 103 491 的 ACE 表 |
| `OOA_AC4_ASF_TABLES_DIR` | `ac4-asf` | TS 103 190-1 的 ASF Huffman 码与噪声表 |
| `OOA_AC4_AJOC_TABLES_DIR` | `ac4-ajoc` | TS 103 190-1 的 QWIN、去相关系数与 TS 103 190-2 的 A-JOC Huffman 码 |

项目的 Apache-2.0 许可适用于提取工具与项目自有代码。标准和附件的权利属于各自的权利人。使用或分发时，按具体输入和用途核对 [ETSI Directives 第 54 版 Annex 6](https://portal.etsi.org/directives/54_ETSI_directives_dec_2026.pdf#page=53) 的软件定义（§15(14)）、实施评估（§9.2.1(c)）、合规实现与贡献者例外（§9.2.2(i)–(ii)）。专利许可另见 §9.2.4 和 [ETSI IPR](https://www.etsi.org/resources/intellectual-property-rights/)。

## TS 102 114 的 DTS Core 解码表

[TS 102 114 V1.6.1](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf) 附录 D.1、D.2、D.3、D.5、D.8、D.9 给出比例因子、量化步长、联合编码增益、Huffman 码和合成滤波器。构建工具使用 Poppler 的 `pdftotext -layout` 读取本地 PDF。输入及生成头文件的 SHA-256 见 [dts-pinned.json](dts-pinned.json)。

```sh
python3 -B tools/extract_dts_tables.py /path/to/ts_102114v010601p.pdf /tmp/ooa-dts-tables
```

[D.2.1 与 D.2.2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=217) 的量化步长取自 Q22 整数列，保留 ABITS 索引 0 至 26。Core 使用 D.2.1 的 `lossyStepQ22`。[表 6-16](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=70) 规定 XBR 使用 D.2.2 的 `losslessStepQ22` 还原子带残差，再将残差加到相应子带。

D.9 的 1,024 个抽头从 1 开始编号。第 269 页重复印刷了第 160 项，生成器核对两处数值后只保留一次。生成器逐表校验索引和码树，按 [V1.2.1 第 76 页](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.02.01_60/ts_102114v010201p.pdf#page=76) 补齐 D.65 末四项，按[第 97 页](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.02.01_60/ts_102114v010201p.pdf#page=97) 还原 D.129 中缺失的负号。D.3 的半分贝步进按线性值复算并核对印刷精度。`provenance.json` 记录两处校订、增益公式和输出摘要。PDF 和生成表保留在本机构建目录。标准表的权利声明与仓库自有代码的许可分别记录。

### DTS Express 解码表

[第 9.9 节](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=191)提供音调、残差、窗函数、低频和跳表数据。[提取模块](../../tools/extract_dts_lbr.py)从同一份 PDF 生成 `ooa_dts_lbr.hpp`，校验各行索引、跳转和符号可达性。表 9-41 的第 33 项重复印刷，按同值合并。第 47 至 55 项使用前两级的两倍，依据合成信号验证的增益比例延伸。

表 9-59 的相位列与幅差列部分重合，按字面读取无法到达末四行。通过自写双通道相位差和独立声道信号对照 FFmpeg 9.1 的 PCM，确定八个直接码字，校验重建树的末四行。第 9-18 表的转义宽度使用三位字段值加一，已对照音调和残差编码。输出摘要与这些取值依据记录在 `provenance.json`。

### DTS Core 响应测量

[TS 102 114 附录 D.10](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=275) 定义了预测系数和高频矢量的尺寸与定点单位，省略了两张表的内容。[`measure_dts_vq.py`](../../tools/measure_dts_vq.py) 生成自写 DTS Core 脉冲帧，从外部解码器的 PCM 测量两张表及 XLL 低频响应。

[材料脚本](../../packaging/fetch_materials.sh)优先校验并复用 `core-vq.bin` 或按摘要命名的测量文件。缺表时，脚本按 [`vq_measurement_source`](dts-pinned.json) 获取 [dcadec 0.2.0 源码包](https://codeload.github.com/foo86/dcadec/tar.gz/refs/tags/v0.2.0)，测量工具使用[专用 CMake 工程](../dcadec/CMakeLists.txt)在临时目录构建命令行程序。源码包与测量文件的 SHA-256 分别如下。

| 文件 | SHA-256 |
| --- | --- |
| dcadec 0.2.0 归档 | `ed9d207fde3e8d576f3af8b0d1235b3371e315175757173689104efcaebf0d44` |
| `core-vq.bin` | `9974520573cc2a4321ce7ec0647b167f18e2fef82d109784b163f377305ceaa0` |

- 用完美重构滤波器的单位脉冲校准两个子带。每隔 32 个采样对齐的脉冲响应正交，投影值除以校准能量后得到对应的子带幅值。
- 每个预测地址依次输入四种单脉冲历史，用首个预测样本分别测得四个 Q13 系数。每个高频地址用四个子组覆盖全部 32 个 Q4 样本。首个预测系数须与 D.10.1 的数值例 9928 一致。
- 定点与浮点两种模式分别测量。每个系数到最近整数的距离须在 0.2 以内，取整后两次测量的全部 49,152 个值须一致。两种模式共用同一参考实现。
- 另以 5.1 的负满幅低频脉冲测定 XLL 使用的 64 倍定点参考响应，保留 512 个 Q23 抽头。普通 Core 播放沿用 D.8。

数据文件依次存放小端有符号 16 位预测系数、8 位高频样本和小端有符号 32 位低频响应，共 67,584 字节。测量脚本、提取脚本与 CMake 分别检查[固定摘要](dts-pinned.json)。测量文件和生成头仅保存在本地，仓库只记录来源与摘要。SDK 构建选项 `--with-dts-vq` 使用下方的 `--vq` 提取命令，同时生成标准表与实测响应头文件。`dts-core.vq` 记录响应数据的来源、格式与摘要。

```sh
python3 -B tools/measure_dts_vq.py /tmp/core-vq.bin --dcadec-archive /path/to/dcadec-0.2.0.tar.gz
python3 -B tools/extract_dts_tables.py /path/to/ts_102114v010601p.pdf /tmp/ooa-dts-tables --vq /tmp/core-vq.bin
```

已有命令行程序时，可把 `--dcadec-archive FILE` 换成 `--dcadec PATH` 或 `--ffmpeg PATH`。省略这组选项时，脚本从 `PATH` 查找 `dcadec`。dcadec 与 FFmpeg 的 DCA 解码器有共同技术来源，相同摘要只能证明测量结果可复现。dcadec 源码采用 LGPL-2.1-or-later，工具仅在测量时运行，SDK 和 CLI 均无需链接或随包安装它。分发测量数据及包含这些数据的二进制文件前，需另行核对使用条件。

## TS 103 491 的 ACE 解码表

[TS 103 491 V1.2.1 第 10 章](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=219)给出 ACE 的频带、长时合成、对数增益、向量量化和低频插值表。[提取器](../../tools/extract_dts_ace.py)使用 Poppler 的 `pdftotext` 读取本地 PDF，分别按[固定摘要](dts-ace-pinned.json)校验原文件和生成头文件。

```sh
python3 -B tools/extract_dts_ace.py /path/to/ts_103491v010201p.pdf /tmp/ooa-ace-tables
```

生成的 `ooa_dts_ace.hpp` 只供本地构建使用。`ooa-dts-ace.json` 记录版本、来源、表号、权利声明和摘要。表 10-5 的 44.1 kHz 配置中，频带索引 6、9、10（从 0 起）的 `log_band_size` 与相应频带宽度的二进制对数有出入，提取器保留表中原值。

使用 [SDK 配方](../../docs/SDK_BUILD.md#dts-uhd-ace)时选择 `--config core --with-dts-ace`。直接配置 CMake 时保持 `OOA_BUILD_STREAMS=ON`，指定 `OOA_DTS_ACE_TABLES_DIR=/tmp/ooa-ace-tables` 和[双精度 KISS FFT](../kissfft/pinned.json) 的 `OOA_KISSFFT_PREFIX`。仅供 ACE 使用时可设 `OOA_BUILD_JOC_SIGNAL=OFF`。

ABI 1.23 起，`libooa` 与码流工具使用相同的 ACE 表。SDK 在 `share/OpenObjectAudio/licenses/manifest.json` 的 `dts-ace` 项保留来源和权利声明。单独安装 `stream-tools` 时，来源记录为 `share/OOAStreams/dts-ace/ooa-dts-ace.json`。KISS FFT 的 BSD-3-Clause 许可适用于 FFT 实现，标准数据的使用条件见原始文档。

## TS 103 190-2 的 ISF 系数

TS 103 190-2 V1.2.1 §5.10.3 和 Annex A.2.1 给出六种堆叠环格式到十种目标布局的有符号矩阵。固定版本、附件和包内 C 源文件的摘要见 [isf-pinned.json](isf-pinned.json)。[ETSI 规范](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.02.01_60/ts_10319002v010201p.pdf)

```sh
python3 -B tools/extract_etsi_isf_tables.py /path/to/ts_10319002v010201p0.zip /tmp/ooa-isf
python3 tests/isf_tables_tests.py /path/to/ts_10319002v010201p0.zip /tmp/ooa-isf
```

生成的 `ooa_etsi_isf_tables.hpp` 保留 60 张表的 C float 字面量，提供 `ooa::etsi_ts103190::isf_matrices`。各行按 M/U/L/Z 环分量标识，各列使用 A.27 的全频扬声器身份，顺序沿用附件中对应矩阵的存储顺序。规范表 A.25、A.26 的 50、70、90 后缀在附件中写作 5、7、9。LFE 单独传递。两只顶置扬声器的矩阵使用 Tl/Tr，四只顶置扬声器的矩阵使用 Tfl/Tfr/Tbl/Tbr。9.x.2 在七个地面声道后依次存放屏幕左右 Lscr/Rscr 和顶部 Tl/Tr。9.x.4 先存放四个顶部输出，再存放 Lscr/Rscr。生成目录中的 `provenance.json` 记录来源、权利说明、60 张表的维度及头文件 SHA-256。使用和分发附件数据时适用 ETSI 及其贡献者的权利与授权条件。

## TS 103 190-1 的 AC-4 ASF 码表

[提取器](../../tools/extract_ac4_asf.py)从 [TS 103 190-1 V1.4.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf) 的[电子附件](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p0.zip)读取 18 本 Huffman 码书及表 C.10 的 256 个单精度噪声值，按[固定摘要](ac4-asf-pinned.json)校验 ZIP、包内 C 文件和生成头 `ooa_ac4_asf.hpp`。附件和生成头留在本地构建目录。使用前核对附件权利声明和适用条件。

| 标准表号 | `roots` 下标 | 用途 | 码字数 |
| --- | --- | --- | ---: |
| A.1 | 0 | ASF 比例因子 | 121 |
| A.2 至 A.12 | 1 至 11 | ASF 频谱 | 1,241 |
| A.58 至 A.61 | 12 至 15 | 对白增强，依次为 `DE_HCB_ABS_0`、`DE_HCB_DIFF_0`、`DE_HCB_ABS_1`、`DE_HCB_DIFF_1` | 277 |
| A.62 | 16 | 动态范围控制 `DRC_HCB` | 255 |
| A.13 | 17 | 频谱噪声填充 `ASF_HCB_SNF` | 22 |

每个叶节点保存 `-1 - index`，其中 `index` 为附件中的原始索引。标准函数 `huff_decode_diff` 从索引中减去 `cb_off`，表 A.58 至 A.62 的偏移量依次为 0、31、30、60 和 127。元数据与音频处理范围见 [AC-4 解码说明](../../docs/formats/ac4.md)。

本选项用于本地构建 `libooa` 和 `ooa_streams`。旧版码表目录可沿用原 ZIP，重新生成头文件和 `ooa-ac4-asf.json`，再将 `OOA_AC4_ASF_TABLES_DIR` 指向新目录。先按 [KISS FFT](../kissfft/README.md) 准备 131.2.0 双精度前缀。从源码树根目录运行以下命令，`OOA_AC4_ASF_ARCHIVE` 用于额外的逐码字对照。

```sh
archive=/path/to/ts_10319001v010401p0.zip
tables="$PWD/build/ac4-tables-18"
python3 -B tools/extract_ac4_asf.py "$archive" "$tables"
cmake -S . -B build/asf -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
  -DOOA_BUILD_STREAMS=ON -DOOA_KISSFFT_PREFIX=/tmp/ooa-kissfft \
  -DOOA_AC4_ASF_TABLES_DIR="$tables" -DOOA_AC4_ASF_ARCHIVE="$archive"
cmake --build build/asf --target ooa_streams ooa_ac4_probe_tests ooa_ac4_asf_tests \
  ooa_ac4_synthesis_tests ooa_ac4_resampler_tests
ctest --test-dir build/asf --output-on-failure -R '^ooa\.ac4_'
```

[`tests/ac4_asf_tables.py`](../../tests/ac4_asf_tables.py) 直接编译固定附件的数组，将 1,916 个码字逐位输入生成树，核对解出的索引和消耗的位数，另逐项比对 256 个噪声值。`stream-tools` 安装组件保留 `share/OOAStreams/ac4-asf/ooa-ac4-asf.json` 和 KISS FFT 许可。

## TS 103 190 的 AC-4 A-JOC 码表与 QMF 窗

[`extract_ac4_ajoc.py`](../../tools/extract_ac4_ajoc.py) 从两份本地电子附件和 Part 1 PDF 生成 `ooa_ac4_ajoc.hpp` 和来源记录 `ooa-ac4-ajoc.json`。[固定摘要](ac4-ajoc-pinned.json)涵盖两个 ZIP、包内 C 文件、PDF 和生成头。

- [Part 1 V1.4.1 表 D.3](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=302) 的 `QWIN` 来自上节 ASF 所用的同一附件。生成头中的 `qwin` 按原始顺序保留 640 个单精度系数。
- [Part 1 表 199 至 201](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=235) 给出三个频区的去相关滤波器系数。提取器用 Poppler 的 `pdftotext -layout` 读取 PDF 第 235、236 页。生成头中的 `decorr_k0`、`decorr_k1` 和 `decorr_k2` 以 D0、D1、D2 为行，依次存放 8、5、3 个双精度系数，均从 `a[0]` 开始。
- [Part 2 V1.3.1 表 A.1 至 A.12](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=209) 提供干声与湿声矩阵的十二本 Huffman 码书。[V1.3.1 电子附件](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p0.zip) 与 ISF 使用的 [V1.2.1 电子附件](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.02.01_60/ts_10319002v010201p0.zip)逐字节相同，可复用同一 ZIP。

| 表号 | `roots` 下标 | 参数 | 码字数（粗、细） | `cb_off`（粗、细） |
| --- | --- | --- | --- | --- |
| A.1、A.2 | 0、1 | 干声首个频带 F0 | 51、101 | 0、0 |
| A.3、A.4 | 2、3 | 干声频率差分 DF | 51、101 | 0、0 |
| A.5、A.6 | 4、5 | 干声时间差分 DT | 101、201 | 50、100 |
| A.7、A.8 | 6、7 | 湿声首个频带 F0 | 21、41 | 0、0 |
| A.9、A.10 | 8、9 | 湿声频率差分 DF | 21、41 | 0、0 |
| A.11、A.12 | 10、11 | 湿声时间差分 DT | 41、81 | 20、40 |

`ooa::ac4::ajoc::tree` 的叶节点按 `-1 - index` 保存原始索引，解码时再扣除 `cb_off`。[`ac4_ajoc_tables.py`](../../tests/ac4_ajoc_tables.py) 编译附件中的原始数组，逐一核对 852 个码字的索引、耗位数和 640 个窗系数的 binary32 位模式。测试另用 `pdftotext -raw` 按印刷顺序提取 48 个去相关系数，转为十六进制浮点数，逐项比对生成头中的双精度值。

从 ABI 1.65 的干声表升级时，可复用原有两个 ZIP。准备 Part 1 PDF 和 Poppler 后，将完整码表生成到新目录。

```sh
part1=/path/to/ts_10319001v010401p0.zip
part2=/path/to/ts_10319002v010301p0.zip
pdf=/path/to/ts_10319001v010401p.pdf
ajoc="$PWD/build/ac4-ajoc-12"
python3 -B tools/extract_ac4_ajoc.py "$part1" "$part2" "$ajoc" --part1-pdf "$pdf"
python3 -B tests/ac4_ajoc_tables.py "$part1" "$part2" "$ajoc" --part1-pdf "$pdf"
```

在上节 ASF 构建配置中加入 `-DOOA_AC4_AJOC_TABLES_DIR="$ajoc"`。逐表对照测试使用 `OOA_AC4_ASF_ARCHIVE`、`OOA_ETSI_ISF_ARCHIVE` 和 `OOA_AC4_AJOC_PDF`，分别指向 `$part1`、`$part2` 和 `$pdf`。
