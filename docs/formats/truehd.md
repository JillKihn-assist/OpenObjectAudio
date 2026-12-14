# TrueHD 解码与对象渲染

三个离线工具共用 FBA 访问单元（AU）解析器。`ooa_truehd_probe` 检查声明和 OAMD v0，`ooa_truehd_decode` 导出兼容呈现或第四呈现的源列，`ooa_truehd_render` 按内嵌元数据生成扬声器 PCM。前两者只需要 C++20 标准库与 OOA 核心，渲染另需固定版本 libear。三者均在构建目录使用。安装包和 C ABI 的范围见[支持矩阵](../SUPPORT.md)。

## 使用

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target ooa_truehd_decode ooa_truehd_probe --config Release
build/ooa_truehd_decode input.thd output.s24le
build/ooa_truehd_decode --presentation 2 objects.thd compatibility.s24le
build/ooa_truehd_decode --presentation 3 objects.thd signals.s24le
build/ooa_truehd_probe --embedded-oamd objects.thd
build/ooa_truehd_probe input.thd
build/ooa_truehd_probe --units --require-dynamic objects.thd
build/ooa_truehd_probe --oamd program.bin objects.thd
build/ooa_truehd_probe --oamd program.bin --anchor-au 1 --sample-offset 7 objects.thd
```

## 文件工具与容器

带文件 I/O 的 [FFmpeg 前缀](../../third_party/ffmpeg/README.md)启用本地容器输入。FFmpeg 负责解封装，PCM 和对象信号由 OOA 还原。安装的 `ooa` 通过 [C ABI 1.7](../HOST_API.md#truehd-的-c-接口) 读取同一音轨。解码可用 `read` 或 `full` SDK，渲染需要相应后端。

```sh
ooa tracks movie.mkv
ooa programmes movie.mkv --stream 1
ooa inspect movie.mkv --stream 1 --output stream.jsonl
ooa decode movie.mkv --stream 1 --base --output compatible.wav
ooa decode movie.mkv --stream 1 --scene --output columns.wav
ooa render movie.mkv --stream 1 --target 7.1.4 --output room.wav
ooa render movie.mp4 --target binaural --binaural-filters oar-direct --output ears.wav
```

`--stream` 是容器中从零起算的全局流索引。有多个可选音轨时用 `tracks` 查看后指定。裸流只有流 0。`programmes` 列出首个 major sync 的呈现和物理子流掩码。`inspect` 按 AU 报告裸流字节坐标、展开的重启时钟和有效帧数，优先检查第四呈现。`decode --base` 读取呈现 2（允许复制低阶兼容音频），`decode --scene` 输出呈现 3 的槽位信号。`render` 要求带对象控制的第四呈现。WAVE 采用浮点 PCM，列顺序沿用 OOA，配套的 `.jsonl` 记录所选轨号、列身份、延迟和渲染设置。WAVE 掩码无法表达该列序时使用零掩码。

三个独立工具也接受 MKV 和 MP4。检查器的字节位置和标称样本数针对完整编码音轨。解码和渲染工具的 `--start-sample`、`--frames` 针对容器裁剪后的连续有效帧。每个包需含完整 AU。解码器处理所有 AU，包括编辑范围以外的音频，保留预测器、对象控制和双耳滤波历史。导出端先补偿处理延迟，再取编码器有效范围与容器区间的交集，最后按用户范围截取。

| 封装 | 验证范围 |
| --- | --- |
| MKV | `A_TRUEHD`，支持单包多 AU，以及 Xiph、固定长度和 EBML lacing。每个 Block 的正负 `DiscardPadding` 按整个块分配一次。`CodecDelay` 与块首裁剪重叠时取交集。检查有时间戳的块首相对编码时钟的偏差，允许一个刻度的量化误差。 |
| MP4 | `mlpa`，按轨道 ID 关联样本。支持无编辑或一个正时长、非负起点、速率 1× 的 v0/v1 媒体编辑。媒体起点使用轨道时基，段时长使用电影时基。按半开区间的两个绝对端点确定采样边界。 |
| 本地分片 MP4 | 48 kHz 媒体时钟的单轨完整文件。初始化段后连续排列 `moof/mdat`，每片一个 `traf/trun`，每个样本一个 40 帧 AU。片号从 1 开始，`tfdt` 从 0 连续递增。尾部需要完整 `mfra/mfro` 及每片一项的 v1 `tfra`，三种序号各一字节且均为 1。支持省略编辑表或零起点、零时长、1× 占位项。 |

当前文件路径要求连续的编码时间线。复合编辑、多轨分片、中插 `sidx`、无尾索引的片段及在线流仍在验证范围外。分片索引检查文件内的一致性，确认原节目完整性还需外部长度或散列。

## 第四呈现渲染

按[构建说明](../../README.md)准备 libear 和可选的 [ISF 矩阵](isf.md)。扬声器渲染独立于 FFmpeg、KISS FFT 和 JOC。裸流输入从字节 0 的 48 kHz FBA major sync 开始。示例导出整段 7.1.4 和从第 2 秒起的一秒 5.1。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DOOA_LIBEAR_PREFIX="$LIBEAR" -DOOA_ETSI_ISF_TABLES_DIR="$ISF_TABLES"
cmake --build build --target ooa_truehd_render --config Release
build/ooa_truehd_render --target 7.1.4 objects.thd room.f32le
build/ooa_truehd_render --target 5.1 --start-sample 96000 --frames 48000 objects.thd excerpt.f32le
```

输出为无文件头的小端交织 float32。每列源整数乘以 `2⁻²³` 后混音，保留叠加产生的峰值，电平可超出 ±1。仅创建新文件。切片按有效 PCM 帧从零计数，起点包含在内，省略帧数时取至流尾。命令行从流首重放并检查完整输入，越界、解码或写入失败时删除本次部分输出。

| `--target` | PCM 列顺序 |
| --- | --- |
| `2.0` | L R |
| `5.1` | L R C LFE Ls Rs |
| `7.1` | L R C LFE Ls Rs Lb Rb |
| `5.1.2` | L R C LFE Ls Rs Tsl Tsr |
| `5.1.4` | L R C LFE Ls Rs Tfl Tfr Tbl Tbr |
| `7.1.2` | L R C LFE Ls Rs Lb Rb Tsl Tsr |
| `7.1.4` | L R C LFE Ls Rs Lb Rb Tfl Tfr Tbl Tbr |
| `9.1.6` | L R C LFE Ls Rs Lb Rb Lw Rw Tfl Tfr Tsl Tsr Tbl Tbr |

`--profile` 默认采用 [`native-room-s420-s448-v2`](../rendering-oamd.md)。可选 [`ooa-room-v1`](../rendering-ooa-room.md) 和 [`ooa-isf-reference-v1`](../rendering-isf-reference.md)。活动的 ISF 槽位需要相应矩阵。9.1.6 上只有显式选择 `ooa-isf-916-approx-v1` 才会从 7.1.4 近似计算 ISF，其余模式遇到该组合返回 `missing_isf_matrix`。床和动态对象可直接渲染至 9.1.6。TrueHD 明确提供 LFE 和 LFE2 两列时，各自按对象增益送入同一 LFE，立体声目标丢弃两者。JOC 的低频绑定条件单独定义。

### 耳机输出

在上述扬声器构建中配置 [liboar](../../third_party/oar/README.md) 和 [libiamf](../../third_party/iamf/README.md) 的固定前缀后，`ooa_truehd_render` 可输出 L、R 两列双耳 PCM。先按上述 profile 渲染至 7.1.4，再把各列按扬声器身份送入 liboar 的虚拟扬声器。此路径使用声道床的空间信息，未应用每个对象独立的耳机混音指令。启用 AAC 的 libiamf 要求匹配其构建收据的 FFmpeg 前缀。

```sh
cmake -S . -B build -DOOA_OAR_PREFIX="$OAR" -DOOA_IAMF_PREFIX="$IAMF" \
  -DOOA_FFMPEG_PREFIX="$FFMPEG"
cmake --build build --target ooa_truehd_render --config Release
build/ooa_truehd_render --target binaural --filters oar-direct objects.thd headphones.f32le
```

`--filters` 可选 `oar-ambient`（默认）、`oar-direct` 或 `oar-reverberant`。文件工具保留滤波历史，补偿 256 帧处理块产生的 255 采样延迟，末尾排空滤波器并裁至源音频的有效长度。截取范围使用补偿后的时钟。C++ 的 `TruehdRenderer` 交付扬声器 PCM，双耳处理由文件工具调用现有场景后端完成。

### 事件与状态

每个载荷使用唯一的默认对象元素和同载荷的控制参数。默认要求显式外层偏移、稳定槽位、严格递增的事件起点。外层持续时间、对象备选元素、多个候选对象元素和起点冲突会返回错误。扩展区须与 Evolution 声明相符。内层长度之后至奇偶校验字节之前仅接受零填充。

已知编码器将零外偏写成字段缺省时，可显式传 `--assume-au-offset`，对应 C 配置 `assume_au_offset=1` 和 C++ `TruehdRenderer::create(config, true)`。该约定以承载 AU 首样本为外层锚点，保留内层偏移和块因子。显式 `frame_aligned=false` 的无偏移载荷仍拒绝。原始输出和检查器始终保留缺省状态。此选择已用下文独立编码器验证，其他编码器需要各自核对。

1. 按 `AU.output_sample + Evolution.sample_offset + update.start_sample` 定位事件。`update.start_sample` 已包含内层偏移和块因子。外层相加采用下文的实现对照规则。进入播放队列的只有未来的增益矩阵，两个偏移相加最多提前 4094 个采样。
2. 首事件前保持静音。零时长立即切换。时长 D 的事件在起点推进首个 `1/(D+1)` 步，在起点加 D 处到达端点。新事件从上一采样实际应用的增益继续。无新载荷的重启点保留渐变、待生效更新和对象历史。
3. 解码器按终止字段裁剪尾部。事件可在最后一个有效采样开始，未结束的渐变止于音频末尾。整条流缺少事件或仍有尚未开始的事件时，`finish()` 分别返回 `missing_embedded_oamd` 或 `oamd_update_out_of_range`。

[`TruehdRenderer`](../../include/ooa/truehd_renderer.hpp) 在宿主工作线程运行。给 `create` 提供采样率 48000 的 `OamdRenderConfig`。C++ 宿主可传目标屏幕、置换扬声器顺序，或用 `first_target` 在首次激活时直接应用目标。每次 `push` 后按 `consumed_bytes` 继续送入剩余字节。每个 `unit_ready` 结果拥有至多 40 帧平面 PCM，携带 `epoch`、AU 字节位置和展开后的输出时钟。错误后用 `reset(new_epoch)` 从流首重新开始。

宿主需要重复跳转时，可保存 `clone(new_epoch)` 和下一个未消费字节的位置。副本独立拥有预测器、部分 AU、元数据前驱、待生效事件和渐变进度，仅读取共享的目标配置。恢复时从保存的字节位置继续送入同一流，丢弃目标前的输出。宿主控制保留副本的数量。文件工具按顺序处理，未生成持久化索引。

## 原生 PCM 解码

[`TruehdDecoder`](../../include/ooa/truehd_decoder.hpp) 接受从 major sync 开始的连续 48 kHz 裸流。调用方在工作线程串行调用 `push`，每次按 `consumed_bytes` 重新提交余下输入。返回 `unit_ready` 时可读取本次结果拥有的 `frames × channels` 个有符号整数。文件尾调用 `finish`，截断和解码失败保留出错 AU 的起点。新节目或跳至独立重启点时先 `reset`。

### 选择兼容呈现

`--presentation 0`、`1`、`2` 分别请求标称 2、6、8 路呈现。C++ 构造参数对应 `TruehdPresentation::two_channel`、`six_channel`、`eight_channel`。`reset` 保留选择。呈现可以复用低阶音频，例如标称 8 路呈现复制 5.1 时实际交付 6 路。返回结果中的 `presentation` 是请求或自动选中的索引，`substream_mask` 是实际使用的物理子流，`speakers` 按 PCM 列给出静态存储的扬声器身份。

默认模式对一、二、三条物理子流分别选择索引 0、1、2，要求该呈现引用末条子流。**四子流文件需显式选择呈现**。工具检查所有子流的外层结构，只解码所选掩码对应的音频块。请求索引 3 时，文件必须声明第四呈现。

| 实际布局 | 物理子流掩码 | C++ 输出顺序 | s24le 文件顺序 |
| --- | --- | --- | --- |
| 单声道 | 1 | C | FC |
| 立体声 | 1 | L R | FL FR |
| 5.1(side) | 2、3 | L R C LFE Ls Rs | FL FR FC LFE SL SR |
| 7.1 | 4、5、6、7 | L R C LFE Ls Rs Lb Rb | FL FR FC LFE BL BR SL SR |
| 5.1.2 顶前 | 4、5、6、7 | L R C LFE Ls Rs Tfl Tfr | FL FR FC LFE SL SR TFL TFR |
| 5.1.2 顶侧 | 4、5、6、7 | L R C LFE Ls Rs Tsl Tsr | FL FR FC LFE SL SR TSL TSR |

掩码从低位起对应子流 0、1、2。掩码 4 只使用子流 2，掩码 5 使用 0 和 2，掩码 6 使用 1 和 2，掩码 7 使用全部三条。按表 10–11，8 路声道掩码 `0x4f` 配合标志位 11 为零表示 7.1，`0x1f` 按该位区分顶前和顶侧。**7.1 的 C++ 结果沿用 OOA 的侧环绕在前顺序，裸文件按常用的后环绕在前顺序交织**。文件工具打印实际列名。

[`ooa_truehd_decode`](../../tools/truehd_decode.cpp) 只创建新文件，输出无文件头的 24 位小端交织 PCM。每个样本占三个字节，保持编码整数电平，跳过 DRC 和响度归一化。输入须在字节 0 对齐首个 AU，各重启点须保持选中呈现的列身份。解码出错时移除本次创建的部分输出。

### 第四呈现的源信号

`--presentation 3` 和 `TruehdPresentation::fourth` 启用实验性 48 kHz 路径。掩码 8、12、14、15 分别引用子流 3、2+3、1+2+3 和 0+1+2+3。解码器按各段重启头的范围拼接连续源列，应用第四段的矩阵、输出移位与 `ch_assign`。使用低阶的原始预测结果，低阶呈现自身的矩阵仅影响显式选择该呈现的解码。

`fourth_slots` 的每个元素对应一列输出整数，`speakers` 留空。文件工具按此顺序输出并打印列名。动态专用节目的可选 LFE 排在最前。混合节目先输出床，再输出按环与序号排列的 ISF，最后输出动态信号。列名代表编码后的信号身份，`Obj1` 表示本节目的第一个动态信号。上游空间聚类可能已合并制作工程中的对象。扬声器输出由第四呈现渲染器计算。

`0x31EC` 首块可更新矩阵。所有行先给出目标列、精度、移位、旁路位数、噪声字段和源列掩码，然后按行读取系数。掩码最低位对应源列 0。每行最多 3 个旁路位和一个 4 位噪声量级。插值使用同一 AU 的采样序号，跨块连续。设 `a` 为基准行与当前信号的点积，`d` 为增量行点积，均已应用系数精度及移位。第 `i` 帧、噪声值为 `n` 时，在量化和加旁路位之前的值为 `floor(a + floor(d) × 819 × i / 32768 + n)`。下一 AU 的基准系数按完整增量推进。增量非零位宽时，分数位数减去系数移位再加增量精度至多 18。AU 内第二块重设矩阵、超出已验证精度或系数范围会返回错误。

### 块解码与校验

- [原生块解码器](../../src/truehd_decoder.cpp)按重启字区分语法。`0x31EA` 每个子流段 1–4 块，`0x31EB` 与 `0x31EC` 为 1–2 块，每块至少 8 帧，合计 40 帧。按存在掩码更新块长、矩阵、移位、量化和各路编码参数。重启点清空预测历史，普通块继承未更新的参数。
- [残差](../../src/truehd_residual.hpp)采用定长或三套 Huffman 前缀码。FIR 最多 8 阶、IIR 最多 4 阶，总阶数至多 8，联合启用时共用预测移位。系数宽度加缩放位数最多 16 位。支持显式 IIR 初态。两个点积相加并移位得到预测值，按量化步长向下取整后加残差。FIR 保存矩阵处理前的样本，IIR 保存该样本与量化前预测值的差。
- 所需子流按源列连续拼接。低阶矩阵的系数和旁路位照常消耗，只有最高参与子流的矩阵作用于输出。每行先累加再量化，随后加旁路位，依次原位运算。兼容呈现每块最多 8 行，分数精度至多 14 位。第四呈现最多 16 行。输出左移 0–7 位。`0x31EA` 追加两列噪声输入，`0x31EB` 和 `0x31EC` 使用各行噪声量级。
- [矩阵噪声](../../src/truehd_dither.hpp)由重启头的 23 位种子推进。按多项式 x²³ + x⁵ + 1，每次取高 16 位并前进 16 步。`0x31EA` 每帧将高、低两个有符号字节乘以 2 的 `dither_shift` 次方。`0x31EB/EC` 每 AU 用 32 对字节查表生成 64 项。自末行起从 1 计数为 r，AU 内采样从 0 计数为 i，索引为 `(r + (2r+1) × i) mod 64`。量级 0 关闭噪声，其他量级将表值乘以 `2^(scale−7)`。
- `lossless_check` 按移位后的矩阵列累计，随后按 `ch_assign` 重排。进入下一个重启点时核对上个区间的 PCM 校验字节。单独起读时跳过首个前驱校验，末段没有后继重启头。仅在完整块结束并对齐后识别终止字段，所选各子流须声明相同的流尾裁剪量。需要整文件成功的调用方应等待 `finish`。
- 当前要求预测还原、矩阵更新和最终移位的结果均落在有符号 24 位内。其他采样率、显式 FIR 初态、额外块保护和负输出移位返回错误。

[Dolby 高层码流说明](https://developer.dolby.com/globalassets/technology/dolby-truehd/dolbytruehdhighlevelbitstreamdescription.pdf#page=18)给出块边界、重启头和终止字段。`block_header()` 与 `block_data()` 的内部规则依据自写码流、已知整数信号及外部编解码器的黑箱对照验证，证据范围限于已测编码工具组合。

## 内嵌 OAMD

`ooa_truehd_probe --embedded-oamd` 以单一稳定节目为单位检查全部 AU，要求至少一个匹配的 OAMD。第四呈现的 PCM 解码也使用同一[读取路径](../../src/truehd_probe.cpp)，允许仅含音频的段。需要保留元数据时读取 C++ 结果的 `oamd` 字段，包含本 AU 新增的原始载荷字节、解析后的元素、外层配置和保护码。没有新载荷时该字段为空。调用方可在下一次 `push`、`reset` 或销毁解码器后继续读取之前的结果。

- 以 major sync 标志 `0x1000` 和已校验的 EXTRA_DATA 为入口。按扩展区内的 12 位字节数限定 Evolution v0，复用 EMDF 载荷语法，读取 ID 11。该标志在 2018 年高层说明中属于保留位，具体用法来自独立实现对照。普通 EMDF 的同步字和保护要求保持不变。Evolution 接受字节对齐的零填充。若声明长度为奇数字节，允许计入奇偶校验前的整字对齐填充，至多 15 个零位。外偏限单组 11 位，续位为 1 时拒绝。
- 每 AU 接受一个可唯一识别的 OAMD。检查床实例和扬声器、ISF 格式与环内序号、动态对象序号。重复 ID、截断、未知列顺序或槽位不符会失败。选择兼容呈现时对第四呈现的载荷内容保持独立。
- `embedded_oamd` 记录 AU、样本位置、载荷大小、密钥编号及保护码。保护字段的存在与认证结果分别报告，当前 `protection_verified` 为假。分组、去重和密钥验证仍待实现。
- 有显式外层偏移且默认对象元素唯一时输出 `embedded_oamd_update`，起点按本 AU 输出时钟、外层偏移、OAMD 偏移和块因子计算。偏移缺失时报告 `null` 并保留载荷。检查器按标称帧数在 EOF 核对更新范围，消费流式记录时须确认最终 `summary` 和退出状态。完整的渐变历史与实际流尾裁剪需在场景层处理。

## 头部与外部元数据检查

输出为 JSON Lines，默认每个 major sync 一条记录。文件开头如有 16 字节 SMPTE 头，先输出原始十六进制，后续偏移从文件首字节计。成功读到文件尾时输出 `summary`，其中 `scope` 为 `headers`。结构或对照失败时报告首个出错 AU 的字节位置并返回 1，参数、文件访问或外部载荷错误返回 2。

| 选项 | 检查范围 |
| --- | --- |
| `--units` | 同时列出 minor sync。每条记录包含文件偏移、AU 字节数、FIFO 时间、输出起点、各子流去掉校验尾部的字节数，以及非填充扩展区的总字节数。 |
| `--require-fourth` | 每个 major sync 都须声明第四呈现。允许纯声道床。 |
| `--require-dynamic` | 每个 major sync 的第四呈现都须包含动态对象。缺第四呈现和缺动态对象分别报告。 |
| `--oamd program.bin` | 用 OOA 的 OAMD 解析器读取一份独立 v0 载荷（最多 1 MiB）。每个 major sync 逐列对照床实例与扬声器、ISF 格式与环内序号、动态对象序号。仅核对声明，外部载荷的来源需另验。 |
| `--anchor-au N --sample-offset S` | 与 `--oamd` 一起给出。48 kHz 下用第 N 个 AU 的起点加上非负的外层偏移 S（采样数）作为锚点。N 从 0 起算，包含 minor sync。要求唯一的默认对象元素。 |

每条 `external_oamd_update` 的 `begin_sample` 等于锚点加 OAMD 样本偏移和 `32 × block_offset_factor`。`end_sample` 为标称渐变终点，`target_au` 为事件起点所在的 AU，`active_columns` 使用从 0 起算的输出列号。事件起点须落在标称流范围内，渐变终点可以越过流尾。例如 AU 1 的首样本为 3040，外层偏移 7，OAMD 偏移 16，块偏移因子 1，事件起点为 3095，64 个采样的渐变结束于 3159。该检查使用显式提供的时间和载荷。

`presentation_masks` 按 2、6、8、16 声道呈现排列，位 0 代表子流 0，零代表缺席。`fourth_slots` 展开第四呈现的输出顺序。例如表 19 后的 14 路示例给出 `C LFE M1 M2 M3 M4 M5 M6 M7 U1 U2 U3 Obj1 Obj2`，其中动态对象只有两路。

[原生解析器](../../src/truehd_probe.cpp)以已知 AU 边界开始，按需接收字节，最多暂存一个 8190 字节 AU。首个 AU 须含 major sync，文件检查器 `ooa_truehd_probe` 另按 §5 检查后续间距。解码与渲染工具接受连续裸流，校验重启时钟和源列身份。采样率在整条流内固定，44.1/48、88.2/96、176.4/192 kHz 每 AU 分别推进 40、80、160 个采样。`output_sample` 从首个重启头的 16 位时间开始累计，后续各子流重启时间按模 65536 验证。呈现配置仅在完整 AU 验证通过后更新。

覆盖范围包括 major sync CRC、目录校验半字节、重启同步字与 CRC、带保护的子流奇偶校验与 CRC、非填充 EXTRA_DATA 长度与奇偶校验。检查器保留扩展区与压缩块的原始字节。`nominal_samples` 包括流尾填充，实际导出以解码器处理终止字段后的帧数为准。

## 可重复验证

[独立编码器对照](../../tests/truehd_harlettizer.py)使用 [harlettizer 的固定版本](https://github.com/harletty/harlettizer/tree/b623e525b3c46d26386f00531bae0a17b3a6e842)在独立测试进程中编码自写 PCM。测试读取已有的本地源码，使用 Rust 2024 工具链，OOA 与 SDK 均不链接该编码器。测试包含阶跃、分列正弦、错位冲激和确定性噪声，交叉 9、12、14、16 列与三种外层偏移。48 条码流各 8,017 帧，共核对 4,906,404 个源整数和 2,308,896 个 5.1 输出样本。可选 `--remux` 用 FFmpeg 分别封装 MKV 与 MP4，经独立工具检查源整数，再对照主 CLI 的 WAVE 负载。该组验证实际压缩码流互操作，商业发行音轨和独立商业渲染器仍待核对。

```sh
python3 -B tests/truehd_harlettizer.py build /path/to/harlettizer --remux
python3 -B tests/truehd_dither.py build/ooa_truehd_decode --ffmpeg
```

[噪声向量](../../tests/truehd_dither.py)按独立的多项式长除法核对种子推进。增加 `--reference PATH --measure` 可用外部解码器重测全部 256 个量级表项。参考程序接收裸流路径和呈现编号，在标准输出写入交织 s24le。用单行静音矩阵、量级 7 和种子 `i × 128`，首帧目标列给出第 i 项。0x31EB 在同一 AU 内改变行数时，OOA 和 truehd 0.9.0 按块应用，FFmpeg 9.1 对照显示末块配置作用于整个 AU。此组合仍需外部参考确认。

[容器测试](../../tests/truehd_containers.py)和[分片测试](../../tests/truehd_fragmented.py)覆盖轨道选择、时基量化、跨块裁剪、短编辑、断片与损坏尾部。[主 CLI 测试](../../tests/truehd_cli.py)经 C 函数表导出 WAVE 和 JSONL，校验双耳时钟和失败时原文件的保留。

[对象渲染](../../tests/truehd_render.py)逐个激励八种布局的扬声器，核对重排、跨载荷 divergence、渐变中断、流尾和截取范围。[时钟测试](../../tests/truehd_render_clock.py)的 5,184 个 AU 跨过四次回绕和 168 处 major sync，按独立公式核对 207,360 帧 5.1 PCM。[工作线程测试](../../tests/truehd_renderer_tests.cpp)从不完整 AU、待激活和渐变中点恢复，并在重置或销毁原实例后核对时间和全部输出样本。

[ISF 测试](../../tests/truehd_render_isf.py)按独立列序读取固定系数，验证三种环格式与七个标准目标、显式 9.1.6 近似、16 路床、双低频和混合节目。可选 `--ffmpeg` 对照使用 FFmpeg 编码部分信号块，自写第四呈现和 OAMD，按编码前整数与目标角色验证 7.1.4 和 9.1.6 的输出。这些向量检验 OOA 公开的增益与时序规则，商业编码器与渲染器的对照仍需配对素材。

[双耳测试](../../tests/truehd_render_binaural.py)对 7.1.4 的 12 路分别激励，再同时送入带符号信号。三组滤波器逐样本对照场景 C 接口的一次性声道床输入，并核对左右侧冲激的能量分布、短于处理块的音频与跨重启截取。两条路径共用 liboar，对照范围为路由、分块和时间对齐。

[第四呈现向量](../../tests/truehd_fourth.py)覆盖 3、12、14、16 列，验证四种子流组合、非自逆重排、两块插值、显式增量变化、旁路位、列 15 的负样本校验、内嵌 OAMD 和错误隔离。可选 `--ffmpeg` 在临时目录生成 9 路和 10 路组合码流。两组各 1,920 帧，共 36,480 个声道样本。10 路向量的第三子流在 7.1 矩阵处理前后具有不同数值，可检出将低阶混音当作第四呈现输入的错误。

`--sweep` 以有理数计算插值预期值，覆盖 110 组系数与增量、32 组移位与旁路、12 组列置换，共 50,160 个声道样本。`--reference PATH` 可再调用外部对照工具。该工具读取唯一的裸流路径参数，显式解码索引 3，在标准输出写入按槽位交织的 s24le。实测对照使用下文固定的 truehd 0.9.0，要求返回数组中存在第四项。对照程序独立构建，仅用于测试。自写向量与组合编码块的结果尚需商业发行音轨和独立制作参考补充。

[预测与生命周期](../../tests/truehd_decoder_tests.cpp)使用自写的单声道递增序列检查跨块预测、分块、选择性参数、重启、校验和尾部裁剪。[残差向量](../../tests/truehd_residual_tests.cpp)覆盖三套前缀码的全部 49 个有效符号。[矩阵向量](../../tests/truehd_matrix.py)以两条自写 5.1 码流验证跨子流依赖、分数系数、旁路位与非自逆声道置换。常规测试均可离线运行。

[八路测试](../../tests/truehd_eight.py)覆盖四种子流掩码、两块结构、跨列矩阵、非自逆置换、噪声依赖、检查字节、重启和等宽布局变化。手写四子流样本的第四段仅用于验证边界和显式选择。顶前与顶侧身份按格式标志及 C++ 角色核对。

可选八路对照使用 FFmpeg 9.1 分别编码 5.1 和立体声，再把立体声压缩块移到第 6、7 列，沿用原有 FIR 参数和残差，重写第三子流的重启头、矩阵寻址和校验字段。噪声、定频、扫频三组各 1,920 帧。OOA 和 FFmpeg 分别读取组合后的 7.1 码流，46,080 个声道样本与原始信号一致。显式选择 0 和 1 另外核对前两路和前六路。这些组合流由测试生成，商业编码器与发行音轨仍待独立验证。

可选[逐样本对照](../../tests/truehd_pcm.py)先用 FFmpeg 编码和回读，确认编码往返保留原始信号，再让 OOA 解码相同文件并逐字节比较。使用 FFmpeg 9.1 在三种布局各测 6 条流，覆盖静音、满幅脉冲、分声道正弦、相关 16 位信号、末 AU 仅 1 帧有效、长流时钟回绕。另从每条长流的第 61,440 帧重新起读。18 条完整流加 3 条重启片段共 710,127 个声道样本（包含重复检查的尾段），全部一致。此结果仅适用于上述向量和兼容呈现。

[增量测试](../../tests/truehd_stream_tests.cpp)覆盖任意字节拆分、截断、EOF 与重置。[文件测试](../../tests/truehd_probe.py)用整数多项式长除法生成带校验的自写头部，覆盖四种子流组合、纯床、动态对象、混合场景、三种 ISF、槽位冲突、配置切换与时钟回绕。合成向量中的音频块仅用于定界。

另测 1,280 帧的立体声整数斜坡（从 n = 0 起，左路 n，右路 n − 2）时，FFmpeg 9.1 编码往返在第 2 帧左路即发生偏差。OOA 与 FFmpeg 解码同一文件的输出逐字节相同。该向量单列为编码往返差异，未计入上面的无损样本数。

可选对照命令在临时目录生成多音信号，调用本机 `ffmpeg` 编码并用 `ffprobe` 读取包表。两者只用于测试。FFmpeg 9.1 在六档采样率下生成的九份立体声或 5.1 文件共 4,539 个 AU，逐包字节偏移、长度、起始采样和总标称时长一致。这组文件仅覆盖兼容呈现。

```sh
python3 -B tests/truehd_probe.py build/ooa_truehd_probe --ffmpeg
python3 -B tests/truehd_pcm.py build/ooa_truehd_decode --channels 1 2 6
python3 -B tests/truehd_eight.py build/ooa_truehd_decode --ffmpeg
python3 -B tests/truehd_fourth.py build/ooa_truehd_decode build/ooa_truehd_probe --ffmpeg --sweep
python3 -B tests/truehd_render.py build/ooa_truehd_render --ffmpeg
```

## 载体和呈现

[Dolby TrueHD 高层码流说明](https://developer.dolby.com/globalassets/technology/dolby-truehd/dolbytruehdhighlevelbitstreamdescription.pdf)（2018-02-07，§§2–5）定义 FBA 的访问单元（AU）、子流目录、呈现组合及输出顺序。[Dolby Atmos Renderer 指南](https://professional.dolby.com/siteassets/content-creation/dolby-atmos/dolby_atmos_renderer_guide.pdf#page=265)说明编码前的空间聚类。TrueHD 的无损范围是送入编码器的空间编码信号，制作工程中的对象可能已经合并。2、6、8 声道兼容呈现可单独播放，重构第四呈现后只消费该呈现的输出。

| 边界 | 识别与验证 |
| --- | --- |
| 裸流 | AU 长度为 12 位字数乘 2 字节。major sync 的 `format_sync` 位于 AU 偏移 4，FBA 为 `0xF8726FBA`，FBB 为另一种 MLP 语法。按 AU 边界、目录、校验和重启头确认同步。§5 的文件还允许开头有 16 字节 SMPTE 时间戳。 |
| Matroska | [`A_TRUEHD`](https://www.matroska.org/technical/codec_specs.html#a_truehd) 的每个 Matroska frame 对应一个 AU，初始化数据为空。分离 lacing 后恢复 frame 边界，保留 Block 时间与裁剪范围。 |
| ISO BMFF | [Dolby 封装说明 §§2.4–2.8](https://developer.dolby.com/globalassets/technology/dolby-truehd/dolby-truehd-mlp-bitstreams-within-the-iso-base-media-file-format.pdf#page=8)规定 `mlpa`、`dmlp`，每个 track sample 一个 AU。忽略入口中的固定声道数和样本位数，按 32 位整数解释采样率。以 major sync 验证 `stss` 候选与分片首样本。 |

FBA 的 `substream_info` 最高位标记 16 声道呈现存在，实际路数为 `16ch_channel_count + 1`。按 §§4.2、4.4 表 13–19，用 `extended_substream_info` 选择参与重构的子流，同时核对表 16 对较低呈现的约束。第四呈现可能只含扬声器信号。单独取第 4 条子流、识别 Atmos 标记或观察到 16 列缓冲都无法确定对象内容。

## 外部对照与候选后端

以下接口评估独立于原生检查器。首组对照使用 [truehdd 0.8.0，提交 e004cb7](https://github.com/truehdd/truehdd/tree/e004cb7965c6d8ac79a3a59484650f8f789291d9) 中的 [Rust 库 truehd 0.9.0](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/Cargo.toml#L1-L30)。[工作区锁文件](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/Cargo.lock#L596-L604)选用 [oamd 0.1.3](https://github.com/truehdd/oamd/blob/91cd1d47db430c189ac9fa8575147ca7a7ef5406/Cargo.toml)。两库均为 Apache-2.0，保留各自 LICENSE、[truehd NOTICE](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/NOTICE) 和 [oamd NOTICE](https://github.com/truehdd/oamd/blob/91cd1d47db430c189ac9fa8575147ca7a7ef5406/NOTICE)。作者将其定位为[研究实现](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/README.md#L4-L7)，[功能表](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/README.md#L71-L97)列出 DRC 只解析，seek、元数据插值及对象渲染由消费者负责。

| 候选 | 接口和取舍 |
| --- | --- |
| [FFmpeg n9.0.2](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/mlpdec.c#L408-L419) | 标记 `AV_PROFILE_TRUEHD_ATMOS` 后把解码子流上限设为索引 2。可另构建为基础 PCM 对照。[OOA 当前配方](../../tools/build_ffmpeg_backend.py)没有启用 TrueHD 解码。[许可](https://ffmpeg.org/legal.html)随构建选项核对，该文件为 LGPL-2.1-or-later。 |
| [LibTrueHD 75d2090](https://github.com/superuser404notfound/LibTrueHD/blob/75d2090039f09a52ac7bcc81e78fb2dafb1371af/include/truehd_atmos.h#L1-L38) | C API v2 可交付平面 float、元素和更新，采用借用缓冲及自动跳过损坏数据的策略。[MIT 包装层的固定分支](https://github.com/superuser404notfound/LibTrueHD/blob/75d2090039f09a52ac7bcc81e78fb2dafb1371af/Cargo.toml#L1-L31)默认关闭矩阵插值，影响带插值的对象 PCM。可参考接口，和 truehd 共用解码来源。 |
| [SpatialAudioBridge fb8f48c](https://github.com/kristofferR/SpatialAudioBridge/blob/fb8f48ce4dcabfa288057f47a79f740cc6cac899/Rust/SpatialAudioCore/include/SpatialAudioCore/SpatialAudioCore.h#L17-L31) | C 回调交付目标 PCM，可参考[中途接入和恢复测试](https://github.com/kristofferR/SpatialAudioBridge/blob/fb8f48ce4dcabfa288057f47a79f740cc6cac899/docs/validation.md#L17-L26)。[核心清单](https://github.com/kristofferR/SpatialAudioBridge/blob/fb8f48ce4dcabfa288057f47a79f740cc6cac899/Rust/SpatialAudioCore/Cargo.toml)为 Apache-2.0，另依赖 truehd 分支和 dca。 |
| [oadec 9592dc1](https://github.com/blast1see/oadec/blob/9592dc198e078647ff8e9ea0c5ed90c45185571d/crates/oadec-truehd/src/lib.rs#L40-L57) | 另一套 Rust 解码器，导出 `Decoder`、`MultiDecoder`、呈现和 ISF 身份。工作区 [0.14.0，GPL-3.0-only](https://github.com/blast1see/oadec/blob/9592dc198e078647ff8e9ea0c5ed90c45185571d/Cargo.toml#L19-L25)，定位为外部差分工具，保留独立的原始信号参考。 |

## 无媒体接口实测

以 Rust 1.100.1 编译上述 truehd 库，依赖版本与工作区锁文件一致。下表仅调用公开的[呈现映射](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/mod.rs#L103-L136)和[选择逻辑](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/mod.rs#L209-L256)。对每对输入调用 `PresentationMap::with_substream_info`，将 `[false, false, false, true]` 交给 `effective_presentations` 与 `substream_mask_by_required_presentations`。掩码 bit 0 指子流 0。

| `substream_info` | `extended_substream_info` | 索引 3 的掩码 | 实际索引 | 所需子流掩码 |
| --- | --- | --- | --- | --- |
| 0xC8 | 0 | 0x8 | 3 | 0x8 |
| 0xC8 | 1 | 0xC | 3 | 0xC |
| 0xE8 | 2 | 0xE | 3 | 0xE |
| 0xFC | 3 | 0xF | 3 | 0xF |
| 0x7C | 0 | 0 | **2** | 0x7 |

最后一行展示了自动回退。严格对象模式应核对实际索引。为保留该信息，可用 [`Decoder::decode_presentations`](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/decode.rs#L79-L121) 读取按有效索引返回的数组。单结果接口会直接选取首个有效输出。

第二组探针以 FBA、`substream_info=0xC8` 为上下文，给 [`ChannelMeaning::read`](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/structs/channel.rs#L40-L116) 输入自写十六进制字段。各行均以 `0000000000000001` 开头，表内列出其后的字节。将解析结果放入声明四条子流的 `MajorSyncInfo`，比较 [`StreamDescription::from_access_unit`](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/describe.rs#L259-L285) 和 [`AccessUnit::get_channel_labels(3)`](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/structs/access_unit.rs#L368-L376)。

| 后续字节 | 声明的组成 | 实测 |
| --- | --- | --- |
| `2f9ed3880c82` | C、LFE、10 路 ISF、2 个动态对象 | 两个接口的标签都只有 C、LFE，动态对象计数字段的原始值为 1 |
| `2f9ef08bfe00` | 16 路纯声道床 | [`has_object_presentation`](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/describe.rs#L154-L163) 为真，`carries_objects()` 为假 |
| `1f9ea194` | 单 LFE 床与 10 路 ISF | 摘要标签为空，AU 标签为 LFE |
| `1f9e2c00` | 首路 LFE 与 2 个动态对象 | 两个接口都给出 LFE |

第三组只验证 OAMD v0 的节目字段。用 `ObjectAudioMetadataPayload::read` 读自写的零元素载荷 `17 80` 和 `12 24 00`，前者解析为 LFE 加 11 个动态对象，后者为 10 路 ISF。[oamd 0.1.3 的 `b_dyn_object_only_program()`](https://github.com/truehdd/oamd/blob/91cd1d47db430c189ac9fa8575147ca7a7ef5406/src/payload.rs#L139-L161) 分别返回假、真，和两组载荷内的标志恰好相反。应按原始载荷和 [OAMD 节目结构](oamd.md#2-位序与节目槽位)核对。另需注意，truehd 功能表中“跳过床对象元素”的描述与锁定依赖有差异，[oamd 已尝试解析该元素](https://github.com/truehdd/oamd/blob/91cd1d47db430c189ac9fa8575147ca7a7ef5406/src/payload.rs#L434-L445)，解析成功也只说明取得了字段。这些测试只覆盖字段与接口行为，未解码压缩音频。

## 第四呈现的外部对照路径

以下步骤用于审查外部参考值的来源和时间语义，原生解码器独立构建。

1. 用 `Extractor` 分帧，[Parser](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/parse.rs#L163-L225) 与 Decoder 使用相同的呈现请求。保留 major sync、restart header、AU 偏移、原始 Evolution 载荷及诊断，及时取走分支记录。直接使用 [StreamFrame](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/stream.rs#L198-L215) 会失去原始载荷和部分配置。
2. 解码器已执行[矩阵插值、移位及 `ch_assign` 重排](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/decode.rs#L784-L861)。以[返回值](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/decode.rs#L916-L939)的 `sample_length × channel_count` 读取 `pcm_data[样本][输出列]`，按有符号 24 位整数留存参考，转平面 float 时除以 `2²³`。按连续配置、实际呈现、输出列标识信号，保留到 AU 的追溯关系。
3. 动态专用模式的可选 LFE 占第 0 列。混合模式按表 18 的床位序、表 19 的 ISF 环序、动态对象序号展开。ISF 码 2、3、4 分别对应 7+3、9+5、7+5+3 路，按 M/U/L 依次展开。其他码在此载体保留。[OOA 的通用 ISF 表](../../src/oamd_isf_format.hpp)范围更宽。表 18 位 9 指定 LFE2，已用独立激励核对 TrueHD 的源列和渲染路由。
4. 上游用 [`flags & 0x1000`](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/structs/extra_data.rs#L124-L156) 识别 Evolution，用 [payload ID 11](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/decode.rs#L470-L498) 读取 OAMD。2018 年说明将该标志位列为保留，§4.8 只规定 EXTRA_DATA 外层结构。将这条路径标为实现证据。保留[包装字段与载荷字节](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/structs/evolution.rs#L11-L106)，逐项核对槽位类型、顺序、总数、分组和覆盖区间。区分本 AU 无新更新、解析失败、前驱缺失和节目冲突。后端可对损坏 OAMD 只发警告并继续输出 PCM。

## 时间和随机访问

48 kHz 的标称 AU 为 40 个采样。按 Dolby §§2.7、4.6、4.7，`input_timing` 用于 FIFO，restart 的 `output_timing` 是输出首样本编号模 65536。连续区间展开回绕，以输出位置推进 minor AU，按实际有效长度处理流尾。单独保留容器 PTS、裁剪与配置边界。上游的[累计样本计数](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/stream.rs#L488-L505)跳过重复 AU，亦未计入 [`gap_before`](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/decode.rs#L193-L216)。拼接处需利用外部时间依据另行判定。

48 kHz 更新时刻的候选公式为 `AU 输出首样本 + Evo.smploffst + OAMD.sample_offset + 32 × block_offset_factor`。其中后两项依据 [TS 103 420 V1.2.1 §5.3](https://www.etsi.org/deliver/etsi_ts/103400_103499/103420/01.02.01_60/ts_103420v010201p.pdf#page=24)，TrueHD 的外层锚点取自 [truehdd 的 DAMF 导出实现](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/src/damf.rs#L413-L441)。其[单块示例](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/src/damf.rs#L1056-L1071)把 3040、7、16、1 映射到 3095，事件落在下一 AU。自写载荷已覆盖非零外层偏移、多更新和跨 AU 的标称渐变终点。缺省偏移与实际轨迹仍需配对参考。按 40 样本递进 AU，按事件时间推进 OAMD。

seek 索引应保存可重启的 major sync 字节位置、展开后的采样位置和配置。恢复对象状态还需要能独立起算的元数据，以及跨越目标位置的渐变起点、终点和待生效更新。先从能恢复两者的较早位置重置解析器、解码器及元数据历史，预解至目标样本再切片。缺少快照时可从流首重放作基准。对比连续解码和 seek 的首样本、全部后续事件及各路 PCM，覆盖无新载荷的 major sync 和渐变中点。

## 语料与最小验收

最有用的公开线索是 oadec 的[手写场景及来源清单](https://github.com/blast1see/oadec/blob/9592dc198e078647ff8e9ea0c5ed90c45185571d/crates/oadec-cli/tests/fixtures/README.md#L1-L13)。[场景 JSON](https://github.com/blast1see/oadec/blob/9592dc198e078647ff8e9ea0c5ed90c45185571d/crates/oadec-cli/tests/fixtures/authored-scene.json)和[编码任务](https://github.com/blast1see/oadec/blob/9592dc198e078647ff8e9ea0c5ed90c45185571d/crates/oadec-cli/tests/fixtures/fixture-thd.xml#L20-L36)的 SHA-256 与清单一致。输入为 48 kHz、96,000 个采样、静音 LFE 加 6 个对象，含 5 个可辨识频率和 3 次脉冲。DEE 5.2.1 配置 12 个空间簇。以下数值来自对固定提交中两段 JSON 记录的读取，媒体摘要由上游提供，未在 OOA 下载或解码媒体。

- [码流记录](https://github.com/blast1see/oadec/blob/9592dc198e078647ff8e9ea0c5ed90c45185571d/crates/oadec-cli/tests/golden/authored-scene-mlp.txt#L4-L23)给出 2,400 个 AU、22 个 major sync、`0xFC/3` 和 LFE 加 11 个动态对象。第四子流的 [0x31EC 重启头与 124 个插值块](https://github.com/blast1see/oadec/blob/9592dc198e078647ff8e9ea0c5ed90c45185571d/crates/oadec-cli/tests/golden/authored-scene-mlp.txt#L320-L342)可用于检查矩阵插值。
- [OAMD 记录](https://github.com/blast1see/oadec/blob/9592dc198e078647ff8e9ea0c5ed90c45185571d/crates/oadec-cli/tests/golden/authored-scene-mlp.txt#L1284-L1358)含 63 个单块载荷，13 个块的偏移因子为 1。渐变时长合计 `62 × 1536 + 768 = 96000`，与 `2400 × 40` 一致。外层偏移全为 0。该样本无法检验非零外层偏移、活跃 LFE 或 ISF。保护字段的[上游验证状态](https://github.com/blast1see/oadec/blob/9592dc198e078647ff8e9ea0c5ed90c45185571d/crates/oadec-cli/tests/golden/authored-scene-mlp.txt#L99-L116)为未尝试。

oadec 记录了合成来源，纳入语料前还需确认具体素材的使用和再分发条件。truehd 的[测试清单](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/Cargo.toml#L9-L12)说明部分测试依赖不可分发的码流与转储。其[纯床参考摘要](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/tests/decode_verify.rs#L574-L613)可供设计对照。OOA 仅登记有明确条件的本地语料或自写合成信号。代码许可、素材权利、专利、商标和产品认证分开审查。

| 验收阶段 | 最小证据 |
| --- | --- |
| V1–V2 载体和兼容呈现 | 完整 AU 与任意分块的目录、位置和选择一致。覆盖缺第四呈现、纯床、截断、CRC 错误与配置变化。按扬声器身份和统一位深、增益对比独立基础 PCM。 |
| V3 第四呈现 | 经授权的编码后逐列整数参考或第二套解码器差分，逐样本比对有效长度、插值块和通道重排，分别记录参考来源。另查重启校验、dialnorm、DRC 和已应用的增益。 |
| V4 绑定 | 已知两条运动轨迹及独立 LFE 激励，交换两列、交换元数据、移动一个采样均应检出。比较跨 AU 更新、回绕、短尾、reset 和 seek。来源声轨与空间聚类后的列分开记录。 |
| V5–V6 渲染与宿主 | 对 2/6/8/10 路逐扬声器核对时序、方向和增益。覆盖长流空间上限、返回帧生命周期、跨平台安装与旧 ABI 消费。混合床与 ISF 另需逐分量激励和独立矩阵对照。 |

原生路径复用 [OAMD 解析器](../../include/ooa/oamd.hpp)、[增益计算](../../src/renderers/oamd_gains.cpp)和[增益插值](../../src/renderers/oamd_mix.cpp)。TrueHD 以第四呈现的槽位和展开后的采样时钟驱动渲染。JOC 继续通过 [JocBoundFrame](../../include/ooa/joc_scene_binding.hpp) 提供信号行与旁路 LFE。两个入口各自维护时间线和信号来源。
