# DTS 裸流、兼容声道与固定高度呈现

`ooa_streams` 在工作线程按访问单元（AU）处理裸流。文件工具可选取容器中的编码轨，随机定位与预卷由输入端负责。构建树提供 C++20 接口和文件工具，宿主可用 [C ABI 1.8](../HOST_API.md#dts-的-c-接口)读取具名声道场景。已有压缩流的传输见[独立封装接口](../TRANSPORT_API.md)。

## 使用

在仓库根目录运行。解析和打包只需 CMake 与 C++20 编译器。解码使用[既有 FFmpeg 9.0.2 配方](../../third_party/ffmpeg/README.md)生成的同一个前缀。

```sh
python3 tools/build_ffmpeg_backend.py --archive /path/to/ffmpeg-9.0.2.tar.xz --output /tmp/ooa-ffmpeg
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DOOA_FFMPEG_PREFIX=/tmp/ooa-ffmpeg
cmake --build build --target ooa_streams --parallel
build/ooa_streams inspect dts input.dts
build/ooa_streams decode dts input.dts output.f32le
build/ooa_streams decode dts-bed input.dts bed.f32le
build/ooa_streams pack dts-hd input.dts output.iec
```

工具与运行库可通过单独的安装组件一起迁移。先完成默认构建，再运行 `cmake --install build --config Release --component stream-tools --prefix /path/to/tools`。头文件及 CMake 导入目标通过 [transport 组件](../TRANSPORT_API.md#安装与链接)安装。两个组件均独立于默认 SDK 安装。

省略 `OOA_FFMPEG_PREFIX` 或使用尚未启用 `dca` 的旧前缀时，工具提供 `inspect` 和 `pack`。以 `--help` 查看当前构建可用的命令。

- `inspect dts` 每个 AU 输出一行 JSON。偏移与长度以原文件字节计，`core_bytes` 包含物理打包开销。资产的采样率与位深是声明的上限。XLL 尾部长度包含对齐填充，`xll_tail_word` 为对齐后的首个大端 32 位字。该值仅供进一步解析。
- `decode dts` 解码当前可验证的声道呈现。`decode dts-bed` 显式选择兼容声道，跳过高度展开。每种模式均写出小端 float32 交织 PCM，满幅为 1。按输出 JSON 的 `speakers` 数组解释通道顺序。7.1 顺序为 FL、FR、FC、LFE、Lss、Rss、Lsr、Rsr，7.1.4 追加 TFL、TFR、TBL、TBR。
- `backend_profile` 是基础解码器的标识，`height_units` 是实际还原四路高度的 AU 数，`fallback_units` 统计检测到的恢复或降级。文件中多种后端标识记作 `mixed`。采样率或扬声器身份变化时停止，删除本次创建的文件。输出路径必须是新文件。
- `pack dts` 只接收独立 Core。`pack dts-hd` 保留 Core、对齐字节和扩展子流。IEC 61937 输出是压缩数据载波，禁止按 PCM 播放。

## 声道流预卷

跳转到使用 Core 残差的 XLL 帧时，先提供同一条流上连续的前置 AU。多声道集的首个恢复帧可能只提供兼容床，解码器用它建立历史，随后从目标位置输出已还原的声道。预卷期间仍校验扩展和声道绑定。

```sh
ooa_streams decode dts input.dts output.f32le --preroll 1
ooa_streams decode dts movie.mkv track.f32le --coded-stream 1 --preroll 12
```

`--preroll N` 从输入起点按编码顺序解码 N 个完整 AU 并丢弃其 PCM。指定时报告另列 `preroll_units`，其余统计只计算输出的 AU。输入须在预卷后至少剩一个完整 AU。默认值 0 保留全部输出，遇到无法直接恢复高度的首帧返回错误。连续流的起点、预卷量和编辑时间由宿主选择。没有更早的输入时，`dts-bed` 可单独读取兼容声道。

[ABI 1.12](../HOST_API.md#dts-声道预卷) 与 [Python](../PYTHON.md#dts-声道预卷) 可将前置 AU 和正式输入分别提交。该接口作用于 Core 与 DTS-HD。DTS-UHD 点对象使用[检查点](dts-uhd-objects.md#按区间导出)恢复元数据和渲染状态。

## 读取容器中的原始轨道

用 `--with-file-io` 构建同一 FFmpeg 前缀，工具可在命令末尾接受 `--coded-stream N`。N 是 MKV、MP4 或 MOV 的从零开始的绝对流索引，计入视频和字幕。示例从第二条流提取 DTS 编码序列参与检查、解码或封装，磁盘无需中转裸流。

```sh
build/ooa_streams inspect dts movie.mkv --coded-stream 1
build/ooa_streams decode dts album.mp4 track.f32le --coded-stream 1
build/ooa_streams pack dts-hd movie.mkv track.iec --coded-stream 1
```

`--coded-stream` 按解封装顺序读取原始包，保留编码预卷和结束填充，忽略 MP4 编辑列表与 Matroska 裁剪。诊断偏移从选中流的首字节起算，时间以编码采样为准。该模式适用于码流检查和载荷对照。按播放时间导出时需要另行处理容器时间轴。工具从 AU 与解码结果确定扬声器布局，容器的声道数字可能只描述兼容床。

## 实现边界

| 层 | 输入与行为 | 证据范围 |
| --- | --- | --- |
| [物理帧](../../include/ooa/dts_probe.hpp) | Core 的大端、小端、14 位、16 位打包，ExSS 头部与长度 | 从给定帧边界读取。帧内出现的同步字节不触发重同步 |
| [DTS-HD](../../include/ooa/dts_hd.hpp) | ExSS 头 CRC、呈现与资产索引、组件导航、XLL v1 头和单频带 NAVI | 多资产检查与解码选取分开。仅在第一处声明的 XLL 同步、完整帧且可验证所有分段时报告尾部 |
| [访问单元](../../include/ooa/dts_access_unit.hpp) | 单个 Core、单个 ExSS 0、或大端 16 位 Core 加 0–3 个零字节对齐和 ExSS 0 | 按 32 位边界关联子流。多 ExSS、时长冲突和截断有明确诊断 |
| [基础 PCM](../../include/ooa/dts_decoder.hpp) | FFmpeg 9.0.2 的 `dca`，每个输入 AU 一帧输出，按真实扬声器重排 | 非零向量覆盖 Core、ES、96/24、HRA、MA 与 Express。XLL 无损测试含 16/24 位与 48/96/192 kHz。IMAX 的独立声道证据待补 |
| [四路高度](../../src/dts/height.cpp) | OOA 原生解析 XLL 尾部的固定四声道组，按整数域逆折叠交付 7.1.4 | 限下述 48 kHz、24 位配置。动态对象、任意位置元数据与其他折叠参数另行验证 |
| [DTS-UHD](dts-uhd.md) | 独立 `inspect dts-uhd`，验证一种 Profile 2 声道混合的帧目录和连续帧时钟 | ACE 载荷按长度保留。[XLL 点对象](dts-uhd-objects.md)由独立的对象路径解码 |

流式调用 `inspect_dts_access_unit(bytes, at_end)` 时，`need_more` 保留全部前缀。连续文件可能需要下一帧的头部来确定当前 Core 是否附带扩展。独立包传入 `at_end=true`，并核对 `consumed_bytes` 等于包长。每条流持有一个 `DtsDecoder`，同一实例串行调用，结果拥有 PCM 和扬声器表。切流、错误或跳转后重置解码器并从可独立解码的位置预卷。

## 固定 7.1.4 的数值规则

[ETSI TS 102 114 V1.6.1](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf) 第 5、7、8 节分别描述 Core、扩展子流及 XLL。标准的声道组语法和预测公式用于还原整数采样。额外包头和四路绑定依据编码前后信号对照，范围限定到已验证的组合。

1. 单个 48 kHz Core 与 ExSS 0，每 AU 512 样本，一个完整 XLL v1 帧，两个声道集，兼容床掩码 `0x084b`。时钟、延迟、流 ID 和后端返回的 7.1 扬声器身份必须匹配。
2. 通过主 XLL 的分段导航定位对齐后的扩展。只接受已验证的 22 字节包头及绑定，检查 CRC、四路独立声道组、独立 NAVI 和分段边界。支持 2–256 个等长分段，每段 2–256 个样本，分段数为 2 的幂。支持单频带的[高低位拆分与校验](#xll-采样精度)。额外频带待验证。
3. [原生高度解码器](../../src/dts/height.cpp)还原定长或 Rice 残差，应用固定预测或自适应线性预测、成对去相关和声道重排。四路签名由逐声道激励验证。
4. 高度信号采用 24 位存储，先按有效位数左对齐到 24 位，再依次将 TFL、TFR、TBL、TBR 的折叠分量从 FL、FR、Lsr、Rsr 减去。高度采样为 `h` 时，分量是 `(23170 × h + 16384) >> 15`，采用算术右移。最后除以 8388608 得到浮点 PCM。越界、跨帧的 XLL 或未验证的绑定返回错误。
5. 多声道集使用 Core 残差时，冷启动首帧可能只有恢复后的兼容信号。自动高度路径要求预卷，显式兼容床可交付恢复帧并标记降级。中途丢失高度组会使自动路径失败。单组残差也可能缺失滤波历史，`fallback_units=0` 无法代替预卷。静音样本本身没有判定作用。

## XLL 采样精度

[原生 XLL 解码器](../../src/dts/xll.cpp)由 [DTS-UHD 对象](dts-uhd-objects.md)与固定高度扩展共用。对象支持 16 或 24 位存储，高度扩展要求 24 位存储。有效位数为 16 至存储位宽。依据 [TS 102 114 表 8-4](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=124)，分配码的长度取决于存储位宽与声道集数。浮点 PCM 的归一化按有效位数计算。

[§§8.4–8.6](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=137) 的单频带数据以 NAVI 中每段、每组的长度为界。先解出高位并完成跨段预测和成对去相关，再按原始声道顺序合入无符号低位。支持固定与逐声道可变分割。每段的低位字节数必须与声道位宽及样本数一致。按公共头指示分别核对高位、低位的 CRC16。制作端若已削减位宽，解码器按剩余码字和削减量恢复量级，丢弃的低位信息无法还原。

[§8.3.2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=129) 的 WAV 移位文字和 [§8.6.1](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=149) 的输出字组装方向有差异。OOA 对照有符号母带与独立解码路径，按后者将有效整数左对齐到存储位宽。对于 20 位高度采样，先乘 16，再在 24 位域中对折叠分量舍入。[高度测试](../../tests/dts_decoder_tests.cpp)覆盖正负半单位边界和 16、18、20、24 位高度信号。

[拆分码流测试](../../tests/dts_uhd_xll_tests.cpp)从两路双极性波形生成预测残差，涵盖极值、逆序配对、跨段继承、四种频带校验模式及位宽调整。完整构建还将同一组残差封成常规 ExSS 立体声，逐样本比对原生对象路径和 FFmpeg DCA 的输出。该对照验证波形恢复，私有对象关联和运动时序需另行验证。

## 复验

默认的 C++ 测试用自写比特流检查分帧、CRC、残差、声道身份、恢复与重置。`tests/streams_oracle.py` 可用单独安装的 FFmpeg 命令行生成 Core 信号，比较 PCM 与压缩载波。该工具仅在运行对照时使用。

独立编码对照使用 [harlettizer 8315155](https://github.com/harletty/harlettizer/tree/831515549097b155e852a07a6b0d5645781f0484) 的外部制样工具（GPL-3.0-or-later）。其代码只链接临时生成器。下列命令需支持 edition 2024 的 Rust，输出在临时目录。

```sh
hz=/path/to/harlettizer
work=$(mktemp -d)
rustc --edition=2024 -O --crate-name hz_core --crate-type rlib "$hz/crates/hz-core/src/lib.rs" --out-dir "$work"
rustc --edition=2024 -O --crate-name hz_dca --crate-type rlib "$hz/crates/hz-dca/src/lib.rs" --extern hz_core="$work/libhz_core.rlib" --out-dir "$work"
rustc --edition=2024 -O tests/fixtures/dts_reference.rs --extern hz_dca="$work/libhz_dca.rlib" -L dependency="$work" -o "$work/generate"
"$work/generate" "$work/vectors"
python3 -B tests/dts_reference.py build/ooa_streams "$work/vectors"
python3 -B tests/streams_oracle.py build/ooa_streams --ffmpeg /path/to/ffmpeg
# 文件配置另验多轨选择与编码序列
python3 -B tests/streams_tracks.py build/ooa_streams "$work/vectors" --ffmpeg /path/to/ffmpeg
```

[制样程序](../../tests/fixtures/dts_reference.rs)先保存母带，再编码。主向量依次单独激励每一路，然后同时激励所有声道。额外八组覆盖分段数、单最低有效位、极值、脉冲、反相和静音。[验证程序](../../tests/dts_reference.py)按扬声器身份重排后逐字节比较，另检查冷启动与中途缺失高度的输出回滚。[AndroidX 抽取测试](https://github.com/androidx/media/pull/2485)两条静音流各 94 个 AU，用于验证分帧、兼容床和传输。[双轨容器对照](../../tests/streams_tracks.py)在 MKV、MP4、MOV 中各检查一条固定 7.1.4 和一条 7.1 流，从第 12 个 AU（从 0 计）开始的输出与完整顺序解码的相应片段逐字节比较。商业发行音轨、独立对象参考及功放输出另行验收。

### 其他参考信号

[dcadec 测试集 8665d57](https://github.com/foo86/dcadec-samples/tree/8665d5718888f2b9192516f86014cc3642ed653a) 提供 19 份有独立参考 WAV 的信号。[测试脚本](../../tests/dts_corpus.py)从容器中提取 `STRMDATA`，按 `AUPR-HDR` 的原始延迟、原长裁切，按扬声器身份对齐。

- 9 份 XLL 无损信号的 61 个声道与独立 WAV 逐位一致。
- 另外 10 份覆盖 Core、ES、96/24、HRA。与 FFmpeg 9.1 的标量声道输出逐样本一致。两者共享解码器来源。对独立 WAV，LFE 的主要差异可由 FIR 与 IIR 插值选择复现，XCh 侧环绕大误差集中在反折叠前超满幅的样本。OOA 保留后端的浮点余量。
- Express 的单独实验使用[自写 ExSS 和 LBR 码流](../../tests/dts_express.py)，包含五条独立音调与一路 LFE 数据，核对 48 kHz、5.1、每帧 4096 个样本的通道身份。另一份 [AndroidX 测试流](https://github.com/androidx/media/pull/275)接近静音，单独用于分帧。

```sh
python3 -B tests/dts_corpus.py build/ooa_streams /path/to/dcadec-samples --ffmpeg /path/to/ffmpeg
```
