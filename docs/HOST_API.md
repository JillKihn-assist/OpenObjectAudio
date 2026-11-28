# 宿主接口与文件工具

库版本 0.1.0，开发函数表 ABI 1.0。接口处于预发布验证阶段，稳定兼容承诺按[路线图](ROADMAP.md)的发布门槛冻结。

## 构建和安装

`ooa_shared` 构建共享库 `libooa`，唯一公开入口为 `ooa_get_api`。C11 宿主使用 `ooa/ooa.h`，通过函数表管理 decoder、frame 和 renderer。核心的静态 C++ 模块仍用于库内开发。

默认构建可创建、持有和检查合成场景帧。解码会话需要固定 FFmpeg 与 KISS FFT；完整 JOC 场景需要经校验的 ETSI 码表与 QMF 窗。renderer 需要固定 libear，ISF 另外需要标准矩阵。各项来源与构建步骤见 [README](../README.md) 的依赖链接。

文件 CLI 复用同一 C 函数表。其 FFmpeg 前缀通过 `tools/build_ffmpeg_backend.py --with-file-io` 构建，仅启用本地文件协议；Boost.Program_options 与 Boost.JSON 通过 `tools/build_cli_boost.py` 从固定 1.92.0 本地源码包构建。

```sh
cmake -S . -B /tmp/ooa-build -DCMAKE_BUILD_TYPE=Release \
  -DOOA_FFMPEG_PREFIX=/path/to/ffmpeg-file-prefix \
  -DOOA_KISSFFT_PREFIX=/path/to/kissfft-prefix \
  -DOOA_LIBEAR_PREFIX=/path/to/libear-prefix \
  -DOOA_ETSI_TABLES_DIR=/path/to/etsi-tables \
  -DOOA_ETSI_ISF_TABLES_DIR=/path/to/isf-tables \
  -DOOA_CLI_BOOST_PREFIX=/path/to/cli-boost-prefix
cmake --build /tmp/ooa-build --parallel
ctest --test-dir /tmp/ooa-build --output-on-failure
cmake --install /tmp/ooa-build --prefix /tmp/ooa-install
```

当前在 macOS arm64 验证了构建、C11 宿主链接与安装迁移。安装提供共享库、C 头文件、CMake 包及启用时的 `ooa` 命令。安装目录相对于前缀时，可整体迁移安装目录。宿主以 `find_package(OpenObjectAudio 0.1.0 EXACT CONFIG REQUIRED)` 查找，再链接 `OOA::ooa`。发布打包还需收集对应构建的依赖许可、notice 与源码材料。

## 状态推进

1. 以 `ooa_get_api(OOA_ABI_MAJOR, OOA_ABI_MINOR, sizeof(api), &api)` 获取表。检查返回状态、字段完整写入长度和所需函数指针。
2. 清零配置并填写 `struct_size`，选择 `OOA_INSPECT`、`OOA_BASE_AUDIO` 或 `OOA_COMPLETE_SCENE`，设置初始 epoch。意图区分结构检查、基础声道 PCM 和完整原生场景。
3. `decoder_push` 接受 AU 或任意字节分块，返回实际接受数。`OOA_NEED_OUTPUT` 时先调用 receive，再重投尚未接受的字节。
4. `decoder_receive` 返回帧、`OOA_NEED_INPUT`、`OOA_CONFIG_CHANGED` 或错误。配置变化时读取 `decoder_pending_config`，按其采样率和语义准备消费路径，再确认相同 config ID。
5. 首次确认使用创建时的 epoch；后续配置边界使用新 epoch。旧配置的滤波尾部先交付，再出现新配置。宿主持有的旧帧继续有效，其播放资格由宿主 epoch 判断。
6. 输入结束后调用 `decoder_finish`，继续 receive 并处理期间的配置确认，直至 `OOA_END`。错误通过 diagnostic 定位阶段、AU、字节/位或样本；数据路径失败后用新 epoch reset 或销毁。

`finish` 可在等待配置确认时发生，EOF 状态保留。错误 ID、重复当前 epoch、非法时间基等调用错误保持既有待处理状态。reset 清空解码、滤波、元数据历史并把源样本时钟置零。精确随机访问需要宿主的预滚或已验证状态恢复；当前接口提供从已知起点重放所需的样本与 PTS 映射。

## 帧、时间和输出

帧拥有 PCM 与元数据。receive 返回一个引用，`frame_retain` / `frame_release` 管理生命周期。getter 中的指针在该帧至少保留一个引用期间有效，decoder reset 或销毁保持已交付帧的内容。单个 decoder 或 renderer 的可变操作在工作线程串行执行。当前 `OOA_CAP_REALTIME` 为 false，设备回调消费宿主提前准备的 PCM。

源样本索引、媒体 PTS/DTS 和字节位置分开表示。PTS 使用整数 tick 与有理时间基，滤波输出的媒体起点按精确采样偏移换算。`source_pts` 与 `dts` 保留所属 AU 内最近一次显式提供的原始时标。字节流模式可在同一 AU 内的各主时间组更新时标。后续组的媒体 PTS 按样本数外推。`codec_valid` 分别标识两端是否已知，`filter_tail`、delay 和 tail 长度保留算法贡献。宿主应先渲染所有维持历史所需的帧，再将 codec、容器及 seek 范围求交。

`renderer_process` 每次消费一个完整不可变帧，把平面 float32 写入调用方的声道指针与 stride。容量不足时返回所需帧数并保持 renderer 状态。输出顺序通过 `renderer_speaker` 查询，与创建配置一致。输出布局按扬声器身份和几何匹配；8 路与 10 路分别可能代表不同空间布局。

JOC 尾部由 decoder_receive 交付并经过 renderer；当前直接声 renderer 的 drain 结束处理并返回 END。布局变更创建新 renderer，所需增益历史由宿主预滚重建。基础音频回退必须通过显式意图选择。

## 原生信息和能力

接口逐项提供信号、元素、定时更新、原始 payload、来源、控制、问题及增益记录。原生属性与有效端点同时可读，包括属性来源、粗位置、差分操作数、精细调整、zone、screen、size、snap、divergence 与其候选时间前驱。检查意图可返回尚未完成信号绑定的原生信息，字段中的 known / origin 描述其可用程度。

检查意图成功解析 JOC 时，`frame_gain` 提供一条 `OOA_GAIN_CLIP` 记录，包含原始 `raw_x/raw_y` 和所选 `policy`，独立 JOC 载荷也可查询。检查记录的 `applied` 与 `ramp_known` 均为零。重构记录通过这两个标志标明实际应用的目标增益和斜坡。

能力查询表示此构建包含哪些模块。实际输入是否满足完整场景条件由解码会话准入，目标渲染是否支持所需属性由 renderer 诊断。原生 renderer 当前报告 `native_room_s420_s448_v2`；其[目标、warp 和床/ISF 边界](rendering-oamd.md)构成当前支持范围。`OOA_COMPLETE_SCENE` 成功说明该帧的必需信号与绑定完整，具体目标仍需完成渲染验收。

## CLI

```sh
ooa capabilities
ooa inspect input.ec3 --output report.jsonl
ooa decode input.ec3 --base --output base.wav
ooa decode input.ec3 --scene --output signals.wav
ooa render input.ec3 --target 5.1.4 --output rendered.wav
```

原生渲染目标为 `2.0`、`5.1`、`5.1.2`、`5.1.4`、`7.1`、`7.1.2`，其中 `5.1.2` 和 `7.1.2` 使用顶侧扬声器。通用场景渲染另可选 `5.1.2-top-front`，对应 ITU 2+5+0 顶前布局。`render --base` 显式请求基础声道呈现。文件输入覆盖已启用的 AC-3/E-AC-3 裸流及 MOV/MP4、Matroska、WAVE 解复用范围，多个候选音轨要求先选出单轨文件。

音频输出配有 `FILE.wav.jsonl`，记录输入包、原生与有效属性、信号和扬声器身份、配置、源时间与实际导出切片。配置记录在确认成功后写入，epoch 与该配置的帧一致。配置变化产生带 config ID 的后续 WAVE。标准 WAVE mask 无法完整表达的输出通过 sidecar 保留身份与顺序。

MOV/MP4 以完整六块 AU 交付。Matroska、WAVE 适配器复用核心同步帧读取器，把主同步字所在的包映射到源样本区间，再通过 C 接口的字节流模式组装和解码。一个包可覆盖多个 AU，也可只包含一个短时间组或同步帧的续片。包记录保留 ES 起点、样本范围和文件位置；WAVE 的文件位置指向负载首字节，Matroska 的文件位置指向所在块。包的时间戳用于包内首个主时间组，独立标时的短组保留原时标和跳变。

裸流导出保留实际解码范围及滤波前后缀，作者内容终点标为未知。容器导出按可见的包时间、skip/discard 与有效范围求交，报告实际写出的源样本区间。输出先暂存，成功排空并完成文件后再写入最终路径；已有目标需显式 `--overwrite`。

[C 渲染示例](../examples/c_render.c)只创建合成 PCM 并输出数字。测试中的 C11 与独立 ctypes 消费者验证函数表、实际 PCM、容量、所有权和状态转换；自动测试保持无声、无原生窗口。
