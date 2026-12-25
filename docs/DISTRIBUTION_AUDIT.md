# 发行包的第三方组件与标准表

**Full 仍有待确认的再分发条件。** [Homebrew、Debian](DISTRIBUTION.md) 和 [SDK](SDK_BUILD.md) 默认把标准表、测量数据和第三方实现编入二进制。公开发行前，按目标地区和具体用途记录下表中的权利依据、适用版本与核对结果。缺少依据的组件留在本地构建范围。

## Full 组件与随包材料

下列路径以 `share/OpenObjectAudio/licenses/` 为起点。[安装规则](../cmake/OOAInstallNotices.cmake)将来源和摘要写入 `manifest.json`。固定归档、补丁和实际静态库各有独立摘要，复核时按对应字段比对。

| 组件与来源 | 随包材料和复核要点 |
| --- | --- |
| [OOA](../LICENSE)、[libear 0.9.0](../third_party/libear/pinned.json)、[libadm 0.14.0](../third_party/adm/pinned.json)、[libbw64 0.10.0](../third_party/bw64/pinned.json)、Abseil 20250512.1 | 按 [Apache-2.0 §4](https://www.apache.org/licenses/LICENSE-2.0) 保留原许可、适用的署名和 NOTICE，分发修改过的源文件时显著标明改动。核对 `libear/libear/NOTICE`、ADM 和 BW64 补丁、`adm.common_definitions_sha256`。 |
| [AAC-LC](../third_party/aac-lc/pinned.json) 与 [MPEG-H FD](../third_party/mpegh-aac/pinned.json) | 两组表来自 Apache-2.0 的 libxaac `797de4d1`。源码归档含改写的头文件，二进制包在 `aac-lc/`、`mpegh-aac/` 保留 LICENSE、NOTICE 和来源。 |
| [Eigen 3.4.0](../third_party/libear/pinned.json) | libear 与 OAR 均启用 `EIGEN_MPL2_ONLY`。按 [MPL-2.0 §§3.1–3.4](https://www.mozilla.org/en-US/MPL/2.0/) 提供受覆盖的对应源码及修改，向二进制接收者说明获取方式。核对[固定归档](https://gitlab.com/libeigen/eigen/-/archive/3147391d946bb4b6c68edd901f2add6ac1f31f8c/eigen-3147391d946bb4b6c68edd901f2add6ac1f31f8c.tar.gz)的可下载性和摘要，必要时随包提供。 |
| Boost 1.92.0、RapidXML 1.13、Expat 2.11.0、[zlib 1.4](../third_party/zlib/pinned.json) | `libear/boost`、`adm/`、`zlib/` 保留许可。Boost 按 [BSL-1.0](https://www.boost.org/LICENSE_1_0.txt) 及逐文件声明处理，RapidXML 可选 BSL 或 MIT，Expat 按 MIT 保留版权与许可。[zlib](https://zlib.net/zlib_license.html) 源码须保留声明并标明修改。 |
| [KISS FFT 131.2.0](../third_party/kissfft/pinned.json)、libear 内嵌 KISS FFT、xsimd 12.1.1、libopus 1.5.2、libFLAC 1.5.0、PFFFT `0aec0327` | 两份 KISS FFT 分别见 `qmf-kissfft/`、`libear/kissfft/`。按各自 [BSD 三条款](https://opensource.org/license/bsd-3-clause)或 FFTPACK 条款保留版权、条件和免责声明，遵守名称使用限制。保留 `oar/pffft/LICENSE-header.h` 和 `iamf/libiamf/` 中的 Speex、WAV writer 声明。 |
| [libiamf 2.0.1](../third_party/iamf/pinned.json) 与 [liboar](../third_party/oar/pinned.json) `a7a5cc89` | 两者分别附 BSD-3-Clause-Clear 的 LICENSE 和 AOM PATENTS。OAR 内嵌双耳滤波器的文件与摘要见 [binaural-filters.json](../third_party/oar/binaural-filters.json)，原始测量数据集来源待确认。 |

## 标准表与测量数据

| 范围 | 编入的材料 | 发行前需确认 |
| --- | --- | --- |
| Full | [TS 103 420](../third_party/etsi/pinned.json) JOC 与 QWIN、[TS 103 190-2 V1.2.1](../third_party/etsi/isf-pinned.json) ISF | 分别核对电子附件的贡献者条款及合规实现范围。AC-4 系数用于 E-AC-3 与 TrueHD 场景时另核对跨规范用途。 |
| Full | [TS 102 366](../third_party/etsi/eac3-aht-pinned.json) AHT、[TS 102 114](../third_party/etsi/dts-pinned.json) Core 与 Express | 核对 PDF 表格提取、转换及编译分发依据。DTS V1.6.1 两处 Huffman 校订另引 [V1.2.1](../tools/dts_huffman.py)。 |
| Full | [DTS 脉冲测量](../third_party/etsi/README.md#dts-core-响应测量)的 ADPCM、高频 VQ、64 倍 LFE 响应 | dcadec 0.2.0 仅在缺少测量文件时用于生成。按其 [LGPL-2.1 §0](https://github.com/foo86/dcadec/blob/v0.2.0/COPYING.LGPLv2.1) 单独评估输出内容与原库的关系，核对测量数据和包含它的二进制的分发条件。 |
| 可选 | [DTS ACE](../third_party/etsi/dts-ace-pinned.json)、[AC-4 ASF](../third_party/etsi/ac4-asf-pinned.json)、[A-JOC](../third_party/etsi/ac4-ajoc-pinned.json) | 分别核对 TS 103 491、TS 103 190-1 和 Part 2。A-JOC 用 Part 2 V1.3.1，与 ISF 的 V1.2.1 附件摘要相同，两版的[版权声明](../third_party/etsi/NOTICE.md)各自保留。 |
| 本地 MPEG-H 扩展 | [HOA 方向、Huffman、向量码本](../third_party/mpegh-hoa/README.md)及 [FDP](../third_party/mpegh-fdp/README.md) | [Fliege 900 点](https://www.personal.soton.ac.uk/jf1w07/nodes/nodes.html)的再分发许可待确认。libmpegh ROM 另按 BSD-3-Clause-Clear 及 [LICENSE2](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/LICENSE2) 核对专利和名称限制。自定义构建需补齐随包版权、条款、免责声明及来源记录。 |

[ETSI Directives v54，Annex 6](https://portal.etsi.org/directives/54_ETSI_directives_dec_2026.pdf#page=53) §15(14) 定义软件范围。逐项判定 C 附件及 PDF 数值表是否落入该定义。§9.2.1(c) 涉及实施评估与符合性判断，§9.2.2 将用途扩展到合规实现，并列出贡献者另作书面承诺的例外。需核对具体贡献和[实际实现范围](SUPPORT.md)。源码内直接编写的[频带边界](../src/qmf_bands.hpp)等常量另按其规范出处审查。

## 专利、商标与认证

- 编解码专利按功能和地区核对。[Apache-2.0 §3](https://www.apache.org/licenses/LICENSE-2.0) 限定贡献者授权范围。ETSI §9.2.4 将软件版权许可与专利分开，[ETSI 声明数据库](https://www.etsi.org/resources/intellectual-property-rights/)提供检索线索。Opus 另见随包 `iamf/opus/COPYING` 列出的声明。
- 依赖 [AOM Patent License 1.0](https://raw.githubusercontent.com/AOMediaCodec/oar/a7a5cc890ee088e71ff6dc13628e6e7fe74a1481/PATENTS) 时，先按 §§2.3、2.6 核对必选规范覆盖与组件用途，再按 §§1.1–1.3 核对直接授权与终止条件。适用时，发行方须按同一许可提供其必要专利权利要求的授权，并在实现源码根目录及二进制随附材料中分别提供许可全文。当前安装目录含 PATENTS，源码分发仍需核对根目录。
- [Dolby](https://www.dolby.com/brand) 与 [DTS](https://dts.com/patents-mobile/) 等名称用于说明格式。商标、徽标、产品认证和厂商背书各需对应依据。

## 逐包复核

macOS arm64 Release 的 Full 安装核对了 21 项输入。加上 `--with-ac4-ajoc --with-dts-ace` 后共 24 项，含 ASF。两次安装均核对了主库目录下的 40 份许可与署名文件、CLI 的 Boost 许可及 `stream-tools` 与主库的 ETSI 声明。Eigen 本地归档摘要匹配，公开下载测试返回 HTTP 403，分发前需验证接收者能取得对应源码。

1. 按实际构建参数运行 `python3 -B tools/build_sdk.py materials --config full --check DIR`，启用扩展时追加同一组参数。GoogleTest 供 OAR 配置使用，Poppler 用于读取 PDF，[FFmpeg](../third_party/ffmpeg/README.md) 仅供可选对照或离线测量，[libmysofa](../third_party/mysofa/README.md) 属独立实验目标。另发工具、源码缓存或测试材料时单独核对其许可。
2. SDK 按[验包步骤](SDK_BUILD.md#验包)检查文件摘要及许可目录。Homebrew 另查 `share/OpenObjectAudio/cli-licenses/` 和两个 C++ SDK 的 `share/OpenObjectAudio{Adm,Iamf}/licenses/`。Debian 运行库的声明在 `/usr/share/doc/libooa0/licenses/`，完整清单和补丁在开发包，CLI 另带 `share/OOAStreams/`。[安装测试](../packaging/debian/test_install.py)核对拆包后的声明与实际库摘要。
3. 对每份交付物保存版本、配置、源码及补丁获取方式、最终摘要和上述权利核对记录。构建材料匹配只能证明输入一致。
