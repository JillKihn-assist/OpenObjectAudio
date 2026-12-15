# ETSI 标准表

## TS 103 420 电子附件

V1.2.1 的电子附件提供 Annex A.1 的六棵 JOC Huffman 树，以及 §7.4 的 QMF 原型窗口 QWIN（`prot64`）。固定来源、压缩包及包内 C 文件的 SHA-256 见 [pinned.json](pinned.json)。[ETSI 规范](https://www.etsi.org/deliver/etsi_ts/103400_103499/103420/01.02.01_60/ts_103420v010201p.pdf)

从仓库根目录运行以下命令，将本地固定版本附件转换为 C++ 头文件、JSON 数值和来源记录。输出目录可设在构建目录或临时目录中。

```sh
python3 tools/extract_etsi_tables.py /path/to/ts_103420v010201p0.zip /tmp/ooa-etsi
```

`ooa_etsi_tables.hpp` 保留六棵树的表名和 `prot64` 的原始 C float 字面量。树的正值指向子节点，负值编码符号 `-node-1`。根节点下标为零。`tables.json` 中的窗口值先舍入至 IEEE 754 binary32。`provenance.json` 记录版本、来源及两份输出的 SHA-256。CMake 将参与编译的头文件与生成记录和固定摘要核对，官方表测试通过其绝对路径包含该文件。已有输出可用同一条命令重新生成。提取和构建均可离线执行。

规范及附件保留 ETSI 及其贡献者的权利。项目的 Apache-2.0 许可适用于提取工具及项目自有代码。ETSI Directives 第 53 版 Annex 6 §9.2 涵盖软件版权默认授权、贡献时声明的例外及专利权区分。使用或分发附件数据时应根据具体用途核对相应条款并保留来源。[ETSI Directives](https://portal.etsi.org/directives/53_ETSI_directives_sep_2026.pdf) · [ETSI IPR](https://www.etsi.org/resources/intellectual-property-rights/)

## TS 102 114 的 DTS Core 解码表

[TS 102 114 V1.6.1](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf) 附录 D.1、D.2.1、D.3、D.5、D.8 给出比例因子、量化步长、联合编码增益、Huffman 码和合成滤波器。构建工具使用 Poppler 的 `pdftotext -layout` 读取本地 PDF。输入及生成头文件的 SHA-256 见 [dts-pinned.json](dts-pinned.json)。

```sh
python3 -B tools/extract_dts_tables.py /path/to/ts_102114v010601p.pdf /tmp/ooa-dts-tables
```

生成器逐表校验索引和码树，按 [V1.2.1 第 76 页](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.02.01_60/ts_102114v010201p.pdf#page=76) 补齐 D.65 末四项，按[第 97 页](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.02.01_60/ts_102114v010201p.pdf#page=97) 还原 D.129 中缺失的负号。D.3 的半分贝步进按线性值复算并核对印刷精度。`provenance.json` 记录两处校订、增益公式和输出摘要。PDF 和生成表保留在本机构建目录。标准表的权利声明与仓库自有代码的许可分别记录。

## TS 103 190-2 的 ISF 系数

TS 103 190-2 V1.2.1 §5.10.3 和 Annex A.2.1 给出六种堆叠环格式到十种目标布局的有符号矩阵。固定版本、附件和包内 C 源文件的摘要见 [isf-pinned.json](isf-pinned.json)。[ETSI 规范](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.02.01_60/ts_10319002v010201p.pdf)

```sh
python3 -B tools/extract_etsi_isf_tables.py /path/to/ts_10319002v010201p0.zip /tmp/ooa-isf
python3 tests/isf_tables_tests.py /path/to/ts_10319002v010201p0.zip /tmp/ooa-isf
```

生成的 `ooa_etsi_isf_tables.hpp` 保留 60 张表的 C float 字面量，提供 `ooa::etsi_ts103190::isf_matrices`。各行按 M/U/L/Z 环分量标识，各列使用 A.27 的全频扬声器身份，顺序沿用附件中对应矩阵的存储顺序。规范表 A.25、A.26 的 50、70、90 后缀在附件中写作 5、7、9。LFE 单独传递。两只顶置扬声器的矩阵使用 Tl/Tr，四只顶置扬声器的矩阵使用 Tfl/Tfr/Tbl/Tbr。9.x.2 在七个地面声道后依次存放屏幕左右 Lscr/Rscr 和顶部 Tl/Tr。9.x.4 先存放四个顶部输出，再存放 Lscr/Rscr。生成目录中的 `provenance.json` 记录来源、权利说明、60 张表的维度及头文件 SHA-256。使用和分发附件数据时适用 ETSI 及其贡献者的权利与授权条件。
