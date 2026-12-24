# 基础解码与宿主接入设计

OOA 从 AC-3 / E-AC-3 同步帧还原基础声道 PCM，定位元数据并绑定子流。[原生 PCM 后端](formats/eac3-joc.md#原生-pcm-后端)使用双精度 KISS FFT 进行合成。JOC 重构、场景绑定和渲染分别报告结果。公开类型、状态与所有权见[宿主接口](HOST_API.md)。

## 输入路径

- 宿主自行解封装时，向核心提交完整访问单元（AU）或连续字节流。宿主负责容器编辑、跳转和播放队列。
- CLI 和 [`libooa_io`](FILE_IO.md) 共用[原生读取器](../src/container/reader.cpp)解析 MOV、MP4 和 Matroska，按包索引读取压缩数据。文件层按源样本时钟处理编辑列表和块级裁剪。各入口的格式范围见[支持矩阵](SUPPORT.md#载体与节目)。
- [外部 PCM 对照](formats/eac3-joc.md#原生-pcm-验证)单独调用 FFmpeg 命令行。标准 SDK 的构建依赖见[材料清单](SDK_BUILD.md#外部材料)。

## EMDF 承载与节目解码

[ETSI TS 102 366 H.1](https://www.etsi.org/deliver/etsi_ts/102300_102399/102366/01.04.01_60/ts_102366v010401p.pdf)允许 EMDF 位于 auxdata 或音频块的 skipfld。OOA 读取原始同步帧的 [BSI](../src/backends/eac3_header.cpp)、[位分配](../src/backends/eac3_allocation.cpp)和[音频块语法](../src/backends/eac3_regions.cpp)，按位保存字段的起点、长度、原始子流和块编号。每个访问单元可以包含多个区域，完成 PCM 解码和字段校验后一起交付。

早期日志探针在 Apple 样本的 3,076 个 AU 中均定位到第三个音频块的 skip 字段，auxdatae 均为 0。首个字段位于同步帧第 9478 位，长度 226 字节，包含 4 字节同步头和 222 字节容器。全片起点覆盖全部八种字节内偏移。

[解码器](../src/backends/eac3_decoder.cpp)按原生 ID 0…7 选择一个独立节目及其至多八个依赖子流，支持 AC-3 核心与 E-AC-3 依赖子流的组合。整个 AU 先验证分帧和组内顺序，随后只对选中节目检查 CRC、解码并记录元数据。各编码源独立保存噪声、窗重叠和增益历史。

依赖子流按原始声道映射增加或替换位置。最终呈现最多 16 个具名位置。两个依赖子流争用同一位置，或多依赖子流组中出现双单声道时，解码器按[节目拓扑](PROFILE.md#排除项与诊断)报告原因。

## 访问单元与时间轴

[解码会话](../src/decoder_session.cpp)在创建时选定节目，默认独立 ID 为 0。帧中的 `presentation_source_id` 为原生 ID，`presentation_id` 为原生 ID 加一。切换节目需要新会话和新 epoch。选择值超出 0…7 或已确认节目缺席时，返回 `OOA_UNSUPPORTED`。

基础 PCM 与 EMDF、JOC、OAMD 解析共用 AU 标识。时间组的起点对应独立 ID 0，同组各节目沿用该时间锚点。来源字节位置指向所选节目。媒体时间用有理数表示，后续时间按源采样率和样本数外推。帧内更新保留样本偏移和作用区间。详见[帧、时间和输出](HOST_API.md#帧时间和输出)。

解码有效区间 `codec_valid` 的两端分别标记是否已知。解码器与渲染器先处理预卷和填充以建立历史，交付时才将有效区间、容器可听区间和请求范围求交。裸流的有效内容长度可能未知，滤波延迟和尾部另计。

## dialnorm、DRC 和重构输入

[基础解码选项](../src/backends/eac3_decoder.hpp)默认采用 `drc_scale=0`、`heavy_compr=false`、`target_level=0` 与 `cons_noisegen=true`。C 会话使用这组默认值，帧的增益记录报告前三项。噪声种子来自恢复标准字节序的原始同步帧。

各源独立保留 dialnorm。存在多个依赖子流时，最后一个提供扩展呈现的动态范围词。内部启用动态增益时，解码器按 KBD 窗分离相邻音频块的重叠分量，分别施加增益后合成。

[对象分支](formats/eac3-joc.md#对象分支的-clip-gain)在 QMF 分析前恢复 clip gain。独立 LFE 采用相同增益并按滤波延迟对齐。基础呈现保留原 PCM。普通床与动态对象按[重构行绑定](formats/joc-scene-binding.md)取信号，渲染器再应用 OAMD 对象增益。

### 旧版 FFmpeg 9.0.2 测量

2026-11-28 的 Homebrew 命令行探针使用启用了 `--enable-gpl --enable-version3` 的本机构建。自写六声道 E-AC-3 音调采用 dialnorm 为 −27 的设置。将 `target_level` 从 0 改为 −31 后，RMS 为原来的 0.6299605363，符合当时实现的 `2^(-4/6)`。1 秒 48 kHz 输入产生 49,152 帧。

同一输入在旧版 libavcodec 探针中设置 `target_level=-31`、`cons_noisegen=1` 后，调用 [`avcodec_flush_buffers`](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/ac3dec.c#L150) 令两项读回 0，重放 PCM 发生变化。重新应用配置或重建上下文后，重放结果逐样本一致。该记录仅描述当时的解码器及这条输入。

## 流式状态、跳转与取消

同一会话的可变操作由宿主工作线程串行调用。核心处理输入字节、AU 与 PCM。文件访问由宿主或文件组件负责。

| 操作/结果 | 建议语义 |
| --- | --- |
| push | 创建时固定AU或byte stream模式；AU原子接受0或全长，byte stream返回准确消费前缀，重试从未消费位置开始 |
| need_input | 已接受的输入等待后续字节/AU；正常进度状态 |
| need_output | 仍有输入、配置或输出待处理，本次消费 0 字节。宿主先调用 receive 再重试相同输入 |
| finish/drain | finish记录持久input_closed事实，可在ConfigPending时调用且幂等；receive处理已接受输入/配置和尾部，最终END |
| reset | decoder清理输入残片、基础codec/QMF/预测历史、metadata缓存及内部待输出项，并重新应用创建时策略；宿主另行协调renderer reset和自己的输出队列，统一设置新epoch |
| seek | 宿主定位可恢复点，reset后预解码，按源样本索引丢弃目标之前输出；保留preroll期间metadata更新 |
| cancel | 宿主递增generation/epoch并停止投递；有界调用结束后丢弃旧epoch的播放结果，再reset或销毁；已移交frame仍保持内存有效 |
| config_changed | 首次与后续配置均由receive交付；pending_config返回类型化config_id/sample rate/呈现/语义/容量；匹配ID确认后继续，保留已接受数据及EOF事实 |

恢复点需要能重建解码、JOC 和渲染历史。宿主调用核心时自行管理取消和旧 epoch 的队列，调用文件接口时可用[跳转取消回调](FILE_IO.md#时间与错误)。实时音频线程只读取已准备的 PCM。

## 错误分类与输出真实性

错误类别与数值统一采用[API设计](API_DESIGN.md)：参数/状态错误、corrupt、truncated、unsupported、binding unresolved、resource limit、out of memory及dependency error。need input/output、config changed与end属于正常控制结果。取消在首期由宿主epoch与有界调用完成。

诊断给出失败阶段和可用的字节、位、AU 或样本位置。解码数据路径失败后，宿主使用新 epoch 重置或销毁会话，已交付帧继续有效。需要基础声道 PCM 时，宿主显式选择 `OOA_BASE_AUDIO`。[绑定失败](PROFILE.md#排除项与诊断)与基础解码失败各有独立的状态和阶段。

## Decoder所有权约束

以下是decoder接口的局部评审约束，供统一[API设计](API_DESIGN.md)采用。函数名、状态枚举和结构布局由统一设计维护，并在实现后冻结。

| 对象 | 所有者与有效期 |
| --- | --- |
| session handle | 创建方持有，使用OOA配对销毁函数释放；一次可变调用期间保持存活 |
| 输入bytes | 宿主持有；push返回前复制/消费已接受部分，返回后库保留自己的数据 |
| 输出PCM与metadata | decoder移交不可变引用计数SceneFrame；只读view借用frame，在最后一次release前有效。decoder reset/destroy保持已移交frame有效 |
| 可选copy-out | 宿主可在工作线程复制PCM与描述到自己的连续缓冲；renderer输出直接写入调用者缓冲 |
| frame引用 | 工作线程创建、管理引用并执行最后一次release；跨线程读取时预先持有引用 |
| 容量查询 | 可在创建/配置时提供最大输入、输出和metadata容量；不足时返回所需容量并保持待输出数据 |
| 字符串诊断 | 写入调用者缓冲或通过长度查询读取；公开接口避免跨模块释放字符串 |
| 配置结构 | struct_size保持实际容量；输出written_size/required_size单独报告；可扩展元素数组使用显式字节stride，固定值数组保持固定尺寸 |
| speaker/object描述 | 包含稳定身份、有序输出映射和定义明确的坐标/单位；复杂结构通过数量+数组传递 |
| 错误与异常 | C++异常在C边界转换为稳定错误；底层错误码单独携带 |

decoder生产PCM和metadata的工作线程路径可以分配。首期renderer在工作线程执行；获得实时资格的后续实现采用提前准备的场景、几何和容量，公开方法的实时资格逐项声明。跨线程PCM队列、设备重启和效果链属于宿主职责。

## 发布前验证顺序

1. 用原生解析器验证 EMDF 实际承载及位范围；完成presentation选择、dependent substream、基础PCM、原生声道映射、dialnorm/DRC、截断损坏和reset配置保存；保留独立基础decoder对照。
2. 测定基础PCM与JOC/QMF输入的样本/增益关系，覆盖首帧、短block、依赖子流和尾部。确定对象PCM与OAMD的样本时域。
3. 按[验证规范](VALIDATION.md)用独立规范语义向量验证绑定，再建立真实profile兼容矩阵；外部参考等价按可取得证据另行报告。
4. 在2/6/8/10声道真实缓冲上验收布局、context、chunk、drain、seek、reset、取消、宿主trim求交，以及EOF与配置确认组合。
5. 形成真实消费者后冻结decoder C ABI，增加C编译/链接与所有权生命周期测试，随后进行宿主效果链接入。
