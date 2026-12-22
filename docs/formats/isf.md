# Intermediate Spatial Format 矩阵渲染

OAMD 的 ISF 槽位保留格式号、M/U/L/Z 环以及环内序号。六种源拓扑来自 TS 103 420 Table 11b，对应 TS 103 190-2 Table 83。`OamdRenderer` 接受带有这些源身份及目标身份的有符号矩阵，与同一场景的声道床、动态对象分别混合。

## 数据和接口

[TS 103 190-2 V1.2.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.02.01_60/ts_10319002v010201p.pdf) §5.10.3、Annex A.2.1 和伴随 C 文件提供六种输入格式乘十种输出布局的 60 张矩阵。系数按输入行、输出列排列，LFE 单独路由。矩阵保留负权重和超单位幅度。例如 SR3.1.0.0 的 M2 到立体声约为 `[+1.3069385, -0.1746927]`。

`OamdIsfMatrixView` 提供输入 `OamdIsfSlot`、输出 `IsfOutputSpeaker` 和行优先系数三个只读 span。调用方需保持 `OamdRenderConfig::isf_matrices` 在 `create()` 调用期间有效。创建过程按扬声器身份筛选候选，验证输入槽身份、尺寸、重复匹配和数值，再复制所选数据。调用返回后即可释放或修改视图缓冲。`reset()` 保留已复制的矩阵。

S420/S448 v2（ID 1）和 OOA room v1（ID 2）按实际目标布局选表。OOA ISF reference v1（ID 3）同时选取实际目标和固定 5.1.4 参考布局的矩阵，按输入格式配对。当实际目标为 5.1.4 时，同一张表同时用作目标矩阵和参考矩阵。参考矩阵的全频发送参与角向控制的残差计算。原生渲染器支持的十种目标中，七种有标准矩阵，ID 4 和 5 在这七种目标上沿用 ID 3。详见 [ISF reference v1](../rendering-isf-reference.md)。

ISF 矩阵的输出身份独立于 S420 床标签。附件的两高度 Tl/Tr 对应此原生 profile 的顶侧 U±090。9.x 的 Lscr/Rscr 是屏幕对。附件的 9.0.2 列序为七个主层、屏幕对、顶部对；9.0.4 为七个主层、四顶部、屏幕对。提取器依据各表实际顺序标记身份，消费方再按目标扬声器顺序映射。

7.1.4 采用 3/4/4 的 `704` 矩阵，11 个全频列对应前方三路、侧后四路及顶层四路。7.1.6、9.1.4 和 9.1.6 均缺少对应的标准矩阵。ID 1 至 3 对通过控制检查的活动 ISF 槽位返回 `missing_isf_matrix`。ID 1、2 遇到超出各自范围的 balance 时先返回 `unsupported_balance`。在 9.1.6 显式选择 [ID 4](../rendering-isf-reference.md#916-近似算法-id-4) 时，渲染器使用 `704` 近似目标矩阵，并从 `504` 取参考发送。显式选择 [ID 5](../rendering-isf-reference.md#有符号重叠算法-id-5) 时，三种布局都从 `704` 的同号系数计算前宽或顶侧发送，参考行仍取自 `504`。

`create()` 遇到无效候选矩阵时返回 `invalid_isf_matrix`。渲染活动 ISF 槽位时，缺少该格式所需的任一矩阵返回 `missing_isf_matrix`。超出所选算法范围的控制组合返回相应诊断。详见 [OAMD 原生房间渲染](../rendering-oamd.md)和[支持范围](../SUPPORT.md#原生渲染算法)。

## 本地提取与构建

附件与生成系数留在 Git 之外。`third_party/etsi/isf-pinned.json` 固定官方归档、C 文件、来源和权利说明。提取器生成 `ooa_etsi_isf_tables.hpp` 与 `provenance.json`；CMake 核对来源及生成头文件摘要。

```sh
python3 tools/extract_etsi_isf_tables.py /path/to/ts_103190_tables.zip /path/to/isf-tables
cmake -S . -B build -DOOA_ETSI_ISF_TABLES_DIR=/path/to/isf-tables
```

使用方把生成头中的 `ooa::etsi_ts103190::isf_matrices` 传给 setup。渲染核心的运行时接口与表来源分离。启用测试时可另设 `OOA_ETSI_ISF_ARCHIVE`，用原 C 编译结果、独立十进制解析及生成视图进行数据核对。标准数据权利与项目原创适配代码分别保留来源说明；正式分发另行核对。[ETSI 数据说明](../../third_party/etsi/README.md)

## 验证范围

60 张矩阵的 6,723 个系数经三种路径逐值核对。逐分量冲激和随机带符号 PCM 验证权重、列顺序及实际物理身份；六种源格式的 46 个 M 行和 26 个 U 行另作 9/9.0.2/9.0.4 跨表物理响应对照。

标准矩阵路径覆盖五种可由当前 JOC 工作器交付的 ISF 格式与七种目标，包含 C/LFE 床、ISF 和动态对象混合、负权重、对象增益、inactive、排列置换、ramp 内切片、EOF 与 reset。浮点输出与独立 double 点积的最大绝对误差为 2.76×10⁻⁷。[9.1.6 近似路径](../VALIDATION.md#916-isf-近似算法-id-4) 另以分层 balance 验证前宽、顶侧的 PCM 和 LFE 隔离。第六种 SR15.9.5.1 需要 30 路输入，当前 JOC 最多交付 16 行，因此该格式的验证范围为元数据与矩阵系数。
