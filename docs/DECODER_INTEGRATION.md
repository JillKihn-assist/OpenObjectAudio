# 基础解码与宿主接入设计

本文定义E-AC-3基础解码接入的候选方案和验证条件。decoder C ABI在真实解码、状态与所有权行为稳定后发布；本文中的状态名称为设计语义，统一公开契约由[API设计](API_DESIGN.md)维护。已实现的场景几何内部原型以其头文件为准。

## 依赖选择

基础E-AC-3采用FFmpeg的libavcodec浮点解码器作为首选依赖，目标版本固定为9.0.2（libavcodec 63.1.102）的评估基线。libavutil提供样本、声道布局和时间类型。容器解复用由宿主或可选libavformat适配层完成；核心接收E-AC-3访问单元和时间信息；容器trim/edit list由宿主或CLI保留并在渲染后处理。JOC/OAMD解析与重构保留自己的规范、实现和测试。

该分工保留成熟基础codec，同时让对象语义与渲染的支持范围可独立审查。系统codec适合作基础层交叉验证；公开系统API的对象输出能力按实际平台验证。自行重写完整E-AC-3会扩大编码工具与数值验证面，当前先以依赖接入测试确定必要缺口。

FFmpeg[许可说明](https://ffmpeg.org/legal.html)区分默认LGPL与启用GPL部件后的构建。分发配置应固定源码提交/归档哈希、完整configure选项、许可证、对应源码与修改记录。以LGPL构建为目标时使用独立最小配置，保留eac3 decoder、所需parser、avcodec/avutil；根据是否承担容器读取再启用avformat。实际构建后查询有效license/configuration并复核依赖闭包。

2026-11-28本机可用的FFmpeg 9.0.2 Homebrew构建启用了`--enable-gpl --enable-version3`及多个外部codec。该二进制用于离线探针；生产依赖的构建与分发资格单独验收。

## EMDF承载与后端导出准入

[ETSI TS102366 H.1](https://www.etsi.org/deliver/etsi_ts/102300_102399/102366/01.04.01_60/ts_102366v010401p.pdf)允许EMDF位于auxdata或音频block的skipfld。M1先在固定后端检查公开payload/side-data出口，再评估在现有音频语法入口加入受控导出hook；该路径复用成熟后端已计算的位置和长度。

固定9.0.2最小LGPL构建的日志探针在公开Apple样本全部3,076个AU的第三个音频block（0-based 2）观察到skip字段，auxdatae均为0。首AU的skip起点为syncframe bit 9478，整个skip字段226bytes，其中4bytes为同步头、222bytes为声明container；全片起点模8覆盖0–7。auxdata-only范围无法覆盖该样本。相同源码/编译配置下，原版与日志hook输出的逐plane float32哈希一致；当前只是区域提取与PCM不变性证据，EMDF合规与对象语义另行验证。生产准入记录原始syncframe/AU、bit offset/length、归一payload有效bit数及其哈希，并比较导出hook启用前后的基础PCM。源bit范围与归一字节由独立提取验证，payload语法再由OOA解析。

原版公开API在该样本仅交付downmix side-data。首个实现候选为固定后端的私有C shim与同步region observer：由现有skip/aux语法边界导出有序region，OOA持有原始AU并在worker调用返回前复制所需描述或payload。每次输入事务在成功解码后提交region，后端失败/concealment使该事务失效；一AU可有多个region及payload。正式typed side-data可作为后续上游接口方向。该私有后端边界与公开libooa ABI分别维护。

固定后端当前按原生 ID 0…7 选择一个独立节目和至多八个 ID 0…7 dependent，包括普通 AC-3 core 与 E-AC-3 dependent 的组合。每子流持有独立噪声及音频历史，按原生 channel map 执行新增或替换；AC-3 的两个 CRC 分区分别验证。多个 dependent 的最后一个提供扩展呈现的 DRC，前序 dependent 保持相应增益字段缺席。每个编码源独立维护 overlap、窗和噪声历史；dependent 可替换 independent 的对应位置，dependent 之间位置相争及多 dependent 双单声道按支持边界返回诊断。最终基础呈现最多 16 个具名位置。未选节目通过完整 AU 结构验证后跳过，所选原始字节、CRC 和身份保持原值。相关源码：[parser限制](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/ac3_parser.c#L130)、[音频block skip入口](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/ac3dec.c#L1262)、[dependent处理](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/ac3dec.c#L1550)。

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

## TrueHD 适配器的依赖边界

TrueHD（MLP FBA）的基础解码、Evolution 帧与 OAMD 解析采用固定的 Rust crate truehd 0.9.0（Apache-2.0，经它使用 oamd 0.1.3）。该 crate 是作者定位为研究用途的完整解析与解码实现，提供逐 presentation 的 PCM、声道标签、major sync 信息与 Evolution payload；OOA 不自写 TrueHD 解码。接入点是 [third_party/truehd/shim](../third_party/truehd/README.md) 中的私有 Rust shim：静态库、C ABI、只在 `-DOOA_TRUEHD=ON` 时由 Cargo 以 `--locked` 构建，依赖闭包的版本、SHA-256 与许可记在 `pinned.json`。crate 在不可信输入上的 panic 由 shim 捕获为依赖错误。

职责划分：crate 负责同步、parity/CRC、子流与 restart 语法、矩阵与预测解码、`lossless_check` 与 presentation 解析；shim 负责按 crate 的 `StreamDecoder` 规则维护样本时间线与 epoch，并保留 payload 原始字节；OOA 负责 OAMD 的独立解析（与 E-AC-3/JOC 共用同一解析器）、槽位与 PCM 声道的绑定、状态与错误分类。OAMD 时间由所在 AU 起点、Evolution `smploffst` 与对象元素自身的偏移组成，与 crate 作者的 truehdd 工具导出 DAMF 时相同。seek 由宿主在 `reset()` 后从 major sync 送入；需要元数据在 seek 目标处可用时，从更早的 major sync 预解码。范围、证据与未覆盖项见 [TrueHD 对象音频](formats/truehd.md)。

## 发布前验证顺序

1. 用固定FFmpeg构建验证EMDF实际承载/导出及bit范围；完成presentation选择、dependent substream、基础PCM、原生声道映射、dialnorm/DRC、截断损坏和reset配置保存；保留独立基础decoder对照。
2. 测定基础PCM与JOC/QMF输入的样本/增益关系，覆盖首帧、短block、依赖子流和尾部。确定对象PCM与OAMD的样本时域。
3. 按[验证规范](VALIDATION.md)用独立规范语义向量验证绑定，再建立真实profile兼容矩阵；外部参考等价按可取得证据另行报告。
4. 在2/6/8/10声道真实缓冲上验收布局、context、chunk、drain、seek、reset、取消、宿主trim求交，以及EOF与配置确认组合。
5. 形成真实消费者后冻结decoder C ABI，增加C编译/链接与所有权生命周期测试，随后进行宿主效果链接入。
