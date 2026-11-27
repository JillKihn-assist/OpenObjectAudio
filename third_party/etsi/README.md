# ETSI TS 103 420 电子附件

V1.2.1 的电子附件提供 Annex A.1 的六棵 JOC Huffman 树，以及 §7.4 的 QMF 原型窗口 QWIN（`prot64`）。固定来源、压缩包及包内 C 文件的 SHA-256 见 [pinned.json](pinned.json)。[ETSI 规范](https://www.etsi.org/deliver/etsi_ts/103400_103499/103420/01.02.01_60/ts_103420v010201p.pdf)

从仓库根目录运行以下命令，将本地固定版本附件转换为 C++ 头文件、JSON 数值和来源记录。输出目录可设在构建目录或临时目录中。

```sh
python3 tools/extract_etsi_tables.py /path/to/ts_103420v010201p0.zip /tmp/ooa-etsi
```

`ooa_etsi_tables.hpp` 保留六棵树的表名和 `prot64` 的原始 C float 字面量。树的正值指向子节点，负值编码符号 `-node-1`。根节点下标为零。`tables.json` 中的窗口值先舍入至 IEEE 754 binary32。`provenance.json` 记录版本、来源及两份输出的 SHA-256。CMake 将参与编译的头文件与生成记录和固定摘要核对，官方表测试通过其绝对路径包含该文件。已有输出可用同一条命令重新生成。提取和构建均可离线执行。

规范及附件保留 ETSI 及其贡献者的权利。项目的 Apache-2.0 许可适用于提取工具及项目自有代码。ETSI Directives 第 53 版 Annex 6 §9.2 涵盖软件版权默认授权、贡献时声明的例外及专利权区分。使用或分发附件数据时应根据具体用途核对相应条款并保留来源。[ETSI Directives](https://portal.etsi.org/directives/53_ETSI_directives_sep_2026.pdf) · [ETSI IPR](https://www.etsi.org/resources/intellectual-property-rights/)
