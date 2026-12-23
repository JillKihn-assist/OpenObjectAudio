# 基础解码与宿主接入设计

E-AC-3 同步帧、元数据位区间与子流绑定由 OOA 解析。[原生 PCM 后端](formats/eac3-joc.md#原生-pcm-后端)使用 KISS FFT 进行合成。Full 默认采用 FFmpeg 9.0.2 的浮点解码器。场景重构与渲染由 OOA 完成。公开类型、状态与所有权见[宿主接口](HOST_API.md)。

## 依赖选择

容器由宿主或可选的 libavformat 文件层解封装。核心接收访问单元和时间信息，容器裁剪与编辑列表在渲染后按样本应用。依赖版本与构建配置见[后端配方](../third_party/ffmpeg/README.md)。

FFmpeg[许可说明](https://ffmpeg.org/legal.html)区分默认LGPL与启用GPL部件后的构建。分发配置应固定源码提交/归档哈希、完整configure选项、许可证、对应源码与修改记录。以LGPL构建为目标时使用独立最小配置，保留eac3 decoder、所需parser、avcodec/avutil；根据是否承担容器读取再启用avformat。实际构建后查询有效license/configuration并复核依赖闭包。

2026-11-28本机可用的FFmpeg 9.0.2 Homebrew构建启用了`--enable-gpl --enable-version3`及多个外部codec。该二进制用于离线探针；生产依赖的构建与分发资格单独验收。

## EMDF 承载与节目解码

[ETSI TS 102 366 H.1](https://www.etsi.org/deliver/etsi_ts/102300_102399/102366/01.04.01_60/ts_102366v010401p.pdf)允许 EMDF 位于 auxdata 或音频块的 skipfld。OOA 读取原始同步帧的 [BSI](../src/backends/eac3_header.cpp)、[位分配](../src/backends/eac3_allocation.cpp)和[音频块语法](../src/backends/eac3_regions.cpp)，按位保存字段的起点、长度、原始子流和块编号。每个访问单元可以包含多个区域，完成 PCM 解码和字段校验后一起交付。

早期日志探针在 Apple 样本的 3,076 个 AU 中均定位到第三个音频块的 skip 字段，auxdatae 均为 0。首个字段位于同步帧第 9478 位，长度 226 字节，包含 4 字节同步头和 222 字节容器。全片起点覆盖全部八种字节内偏移。

[解码工作线程](../src/backends/eac3_decoder.cpp)按编码源维护独立的合成历史。[FFmpeg 适配器](../src/backends/ffmpeg_pcm.cpp)使用独立的 libavcodec 上下文。普通 ID 0 同步帧按原样提交。独立节目 ID 1…7、dependent 或需要显式语法的帧使用临时解码副本，保留编码音频并更新受影响的块位置、帧长与 CRC。诊断和元数据的位坐标始终指向原始输入。启用 `cons_noisegen` 时，抖动种子由实际提交的包决定，重封装可能改变低电平噪声。动态增益在 OOA 中按块处理重叠区，浮点舍入可与解码器内部施加增益的结果略有差异。

OOA 按原生 ID 0…7 选择一个独立节目和至多八个 ID 0…7 dependent，包括普通 AC-3 core 与 E-AC-3 dependent 的组合。每子流持有独立噪声及音频历史，按原生 channel map 执行新增或替换；AC-3 的两个 CRC 分区分别验证。多个 dependent 的最后一个提供扩展呈现的 DRC，前序 dependent 保持相应增益字段缺席。每个编码源独立维护 overlap、窗和噪声历史；dependent 可替换 independent 的对应位置，dependent 之间位置相争及多 dependent 双单声道按支持边界返回诊断。最终基础呈现最多 16 个具名位置。未选节目通过完整 AU 结构验证后跳过，所选原始字节、CRC 和身份保持原值。相关源码：[parser限制](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/ac3_parser.c#L130)、[音频block skip入口](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/ac3dec.c#L1262)、[dependent处理](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/ac3dec.c#L1550)。

明确选择公开接口、最小受控补丁或有限补充解析后，固定版本/补丁/许可与维护范围。完整音频语法状态继续归基础后端，源字段定界与payload语义的所有权分别记录。承载位置的支持清单包含auxdata、skipfld及实际覆盖向量。

## 访问单元与时间轴

载体层将输入字节聚合为完整AU，保留原始字节、输入偏移、子流身份、sample rate、block count以及容器PTS/timebase。E-AC-3独立与依赖子流的组合按照创建时presentation selector建立；default选择Programme 1，source_id表达原生independent substream ID。每个session输出一个所选节目及其适用dependent substreams，公共PresentationId在解析后报告。选择超出 0…7 或已确认不存在时返回明确 unsupported 原因；动态切换采用新session/epoch。一个容器packet与一个AU之间的关系由实际解析确定。

基础解码和EMDF/JOC/OAMD解析消费同一AU标识。送入FFmpeg的输入使用符合其padding要求的拥有型packet。每次收取实际AVFrame，读取`nb_samples`、sample rate、`ch_layout`和格式，再建立输出时间区间。PTS缺失时从已知AU样本长度累计，保留“推导时间”标记。

内部时间以源采样率下的64位样本索引表示；容器时间通过有理数转换一次进入该域。metadata更新保留AU内样本偏移与作用区间。基础codec延迟、JOC分析/合成滤波延迟和renderer延迟分别计量，随后组合成已验证的时序关系。

为每个对象PCM区间保存来源AU、重构行和对应metadata区间。绑定根据公开规范的对象essence/定时metadata合同及独立语义向量建立，实际profile兼容与跨实现对照另行报告。完整JOC场景消费非LFE重构essence与已对齐的LFE；对象分支的clip gain在QMF之前作用于全部基础输入和LFE，独立基础呈现保留原PCM。基础PCM承担downmix重构输入或独立基础呈现，普通bed对象按重构绑定取信号。每份贡献只进入目标呈现一次。兼容层PCM可作为显式选择的能力输出，其speaker身份和对象PCM分别描述。

帧的codec_valid区间只包含codec证据可确定的信息；raw内容终点未知时保留unknown。容器首尾trim和复杂edit list保持在宿主，按renderer提供的源sample映射与codec区间、seek目标区间求交。所有必要preroll/padding先进入JOC与renderer历史，最终消费阶段再裁剪一次。后端自动skip样本的策略必须显式控制，并证明保留了所选profile所需历史。

## dialnorm、DRC和重构输入

FFmpeg eac3浮点解码器的已核验选项包括`drc_scale`、`heavy_compr`、`target_level`、`cons_noisegen`和`downmix`。官方[DRC说明](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/doc/decoders.texi)与固定版本[基础解码](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/ac3dec.c)、[E-AC-3解码](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/eac3dec.c)源码共同作为选项语义依据。

| 阶段 | 初始评估配置 | 保留的信息与验证要求 |
| --- | --- | --- |
| JOC重构输入 | `drc_scale=0`、`heavy_compr=0`、`target_level=0`，原生声道布局 | 保留coded dialnorm/DRC、每块时序及原始AU；先验证规范要求的重构输入增益域 |
| 数值回归 | 显式设置`cons_noisegen`并记录取值 | 用含噪声工具的码流验证确定性及精度；选项存在本身仅证明可配置 |
| 兼容层监听输出 | 显式选定dialnorm target与DRC策略 | 记录实际应用的增益；与对应策略的参考PCM比较 |
| 对象渲染输出 | 根据已验证的元数据语义应用增益一次 | 增益的作用对象、作用时间与非线性处理位置均需有向量证明 |

重构前的动态增益或downmix可能改变JOC所需输入关系。初始策略是保留未处理的原生基础PCM和编码元数据，在重构语义验证后确定响度/动态范围的应用位置。每对象增益、逐块DRC与最终限幅的交换关系需要单独验证；全局增益可以交换的数学性质无法直接推广到这些处理。

本地自写6声道音调的普通E-AC-3探针采用dialnorm=-27。`target_level=0`与`target_level=-31`的输出RMS比为0.6299605363，符合该版本实现的`2^(-4/6)`；这也表明该实现的dB近似需要纳入跨codec误差解释。1秒48 kHz输入得到49,152个解码frames，说明raw elementary stream的有效内容长度与codec输出长度需要分别保存。该探针验证选项效应，JOC增益等价与动态DRC向量仍待完成。

## reset与依赖准入

FFmpeg的[send/receive协议](https://ffmpeg.org/doxygen/trunk/group__lavc__encdec.html)允许一个输入产生零个或多个输出；`EAGAIN`要求切换送入/收取方向。EOF向decoder发送空packet并收取至EOF。reset/seek需要清理codec内部历史。

固定版本9.0.2存在必须处理的reset行为：对上述自写6声道流设置`target_level=-31`和`cons_noisegen=1`，调用`avcodec_flush_buffers`后两项读回0，重放PCM与首次解码不同。其[ac3_decode_flush](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/ac3dec.c#L150)清零context后部，与探针观察相符。

同一探针的两种恢复路径均得到逐样本一致结果：flush后重新应用全部显式配置；释放context并以同一配置重新创建。初次接入优先在工作线程重建context，将配置应用集中到初始化流程。后续若采用flush优化，须覆盖每个使用中的选项、codec状态与真实编码工具组合，并固定具有该行为保证的依赖版本。一个普通6声道样本的结果限定于该样本。

## 流式状态、seek和取消

一个session的可变操作由宿主工作线程串行调用。核心处理输入字节、AU与PCM；文件I/O和任务调度由宿主负责。

| 操作/结果 | 建议语义 |
| --- | --- |
| push | 创建时固定AU或byte stream模式；AU原子接受0或全长，byte stream返回准确消费前缀，重试从未消费位置开始 |
| need_input | 已接受的输入等待后续字节/AU；正常进度状态 |
| need_output | 输出队列达到已配置容量，本次消费0字节；宿主先receive再重试相同输入 |
| finish/drain | finish记录持久input_closed事实，可在ConfigPending时调用且幂等；receive处理已接受输入/配置和尾部，最终END |
| reset | decoder清理输入残片、基础codec/QMF/预测历史、metadata缓存及内部待输出项，并重新应用创建时策略；宿主另行协调renderer reset和自己的输出队列，统一设置新epoch |
| seek | 宿主定位可恢复点，reset后预解码，按源样本索引丢弃目标之前输出；保留preroll期间metadata更新 |
| cancel | 宿主递增generation/epoch并停止投递；有界调用结束后丢弃旧epoch的播放结果，再reset或销毁；已移交frame仍保持内存有效 |
| config_changed | 首次与后续配置均由receive交付；pending_config返回类型化config_id/sample rate/呈现/语义/容量；匹配ID确认后继续，保留已接受数据及EOF事实 |

seek恢复点需要能够初始化当前profile的codec与对象历史。精确preroll长度、JOC参数复用和滤波收敛在真实向量上测定；单个AU可解析性与随机访问能力分别报告。取消标志与重建context均在工作线程消费；实时音频线程只读取已准备的PCM。

## 错误分类与输出真实性

错误类别与数值统一采用[API设计](API_DESIGN.md)：参数/状态错误、corrupt、truncated、unsupported、binding unresolved、resource limit、out of memory及dependency error。need input/output、config changed与end属于正常控制结果。取消在首期由宿主epoch与有界调用完成。

错误报告含稳定类别、字节/bit/AU偏移、特性标识及底层诊断码。decoder数据路径的unsupported、binding、资源/内存、语法或后端失败统一进入Error，准确报告接受量并清理内部待输出项；已移交frame继续有效。renderer在完整slice预检失败时保持状态；执行中失败使本次全块PCM失效并进入Error。宿主通过reset或销毁恢复，具体规则以API失败表为准。数据损坏策略采用明确的fail或conceal配置；被隐藏/替代的区间随输出标记，使测试能够分辨正常解码与错误掩蔽。未知绑定状态不改变为resolved；宿主可明确选择基础声道播放能力。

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
