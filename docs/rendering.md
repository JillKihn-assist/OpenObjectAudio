# 场景几何与渲染依赖

## 当前能力

`speaker_layout.hpp` 提供明确的扬声器身份、物理坐标、布局验证与声道重排。`scene.hpp` 提供采样时间轴上的对象位置及幅度增益插值。两者属于内部 C++20 原型，公开场景协议与 ABI 仍在设计中。

当前实现的输出为几何、映射索引和对象状态。扬声器增益计算、PCM 混音、声场渲染、距离补偿及格式元数据适配属于后续 renderer 交付范围。通用场景需要分别表达对象、声道床、HOA、音频引用及增量更新；当前 `ObjectTrack` 只覆盖已知单声道对象信号的时间片段。

## 坐标与身份

物理 Cartesian 坐标为 x 向右、y 向前、z 向上；极坐标使用角度制，方位角正值朝左，仰角正值朝上。`distance` 与 Cartesian 分量使用调用方统一指定的距离单位。参考方向、方位角和层级身份依据 [ITU-R BS.2051-3 §3 与表 1](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2051-3-202205-I!!PDF-E.pdf)。

物理球面转换为：

```text
x = -distance × cos(elevation) × sin(azimuth)
y =  distance × cos(elevation) × cos(azimuth)
z =  distance × sin(elevation)
```

`to_cartesian` 和 `to_polar` 实现该物理转换。ADM 的 Cartesian 对象元数据使用专门的感知空间转换；适配 ADM 时应采用 [BS.2127 §10 对应的 libear conversion API](https://github.com/ebu/libear/blob/2db69f8fcea0bc5db8a78e14a9c2ae6ed4283c15/include/ear/conversion.hpp)，同时处理位置及 extent。

命名角色与 custom ID 决定扬声器身份，位置决定实际几何。`top_front`、`top_side`、`top_middle` 是独立角色；宿主适配器依据真实端点语义建立映射。custom 角色使用正整数 ID，允许任意有效方向和正距离。LFE 的位置可省略，LFE 的信号路由由独立身份表达。

`validate_layout` 检查身份唯一、坐标有限、角度范围和位置完整性。其职责是验证几何描述；具体 renderer 的三角剖分、层数、共面位置及标准安装范围由 renderer 准入规则检查。

## 布局预设

列表顺序就是对应 PCM 声道顺序。以下预设方向的距离均为 1，LFE 无默认方向。实际扬声器距离、延迟校准与 bass management 由后续宿主配置负责。

| 预设 | 通道 | 顺序与标称位置（方位角，仰角） | 标准关系 |
| --- | ---: | --- | --- |
| `stereo` | 2 | L(+30,0)、R(−30,0) | BS.2051 A / 0+2+0 |
| `surround_5_1` | 6 | L、R、C(0,0)、LFE、Ls(+110,0)、Rs(−110,0) | BS.2051 B / 0+5+0，含 LFE |
| `itu_2_5_0` | 8 | 5.1 后接 Ltf(+30,+30)、Rtf(−30,+30) | BS.2051 C / 2+5+0，含 LFE |
| `surround_5_1_2_top_side` | 8 | 5.1 后接 TSL(+90,+30)、TSR(−90,+30) | OOA 组合预设；高度位置取 U±090 |
| `surround_7_1_2_top_side` | 10 | L、R、C、LFE、SL(+90,0)、SR(−90,0)、RL(+135,0)、RR(−135,0)、TSL、TSR | OOA 组合预设；水平层取 BS.2051 I，高度取 U±090 |

BS.2051 表 5 的 2+5+0 使用 U±030；表 10 的 U±090 表示侧上方。`5.1.2` 和 `7.1.2` 的数量表示必须附带角色、顺序和位置，才能确定 renderer 输出与设备端点的关系。

`make_channel_permutation(source, target)` 生成 `source_for_target`，语义为 `output[t] = input[source_for_target[t]]`。它要求布局通道数、身份和方向性扬声器的位置一致，位置比较采用相对 Cartesian 容差 1e−9。LFE 重排依据身份，实际低音扬声器位置由校准与 bass management 处理。改变方向或缺失角色时返回明确错误；升配、降混和几何变化交给 renderer。按向量顺序直接接入同数量声道，或把前上方音频仅换成侧上方标签，都无法通过该验证。

## 时间与对象信号引用

`ObjectScene.sample_rate` 定义每秒采样帧数，`ObjectSegment` 采用有符号 64 位采样帧时间。区间为 `[begin_frame, end_frame)`，负值支持 preroll；相邻区间共享边界由后一区间负责，时间空隙返回空状态。改变采样率或播放 epoch 时，调用方建立对应的新场景时间基准。

`ObjectTrack.id` 是场景内身份，`pcm_channel` 是调用方提供的对象 PCM 引用。格式适配器负责证明该对应关系。两者的数字可独立取值，对象身份与作者 stem 身份分别处理。当前验证要求一个对象轨道引用一个独立 PCM 通道；额外 PCM 可属于独立床通道。此原型尚待通用 SceneFrame 与音频引用模型替换。

`sample_object` 在经过验证且保持只读的轨道上执行 O(log N) 查找，使用物理 Cartesian 位置线性插值与线性幅度增益。增益 0 为静音、1 为单位增益；距离仅描述位置。时间差通过整数计算保留大时间戳下的单帧精度。该函数无分配、无锁、无 I/O；构造、修改和验证场景在工作线程进行。

该线性轨迹定义适用于 OOA 的基础行为验证。ADM block 的 `jumpPosition`、插值时长及 loudspeaker-gain ramp 需要独立适配；对象轨迹插值和 renderer 增益插值分别进行验收。

## 成熟 renderer 选择

建议以 **libear 作为可选 C++ ADM 渲染依赖，以 Python EAR 作为离线参考实现**。两者的格式边界是 ADM / ITU ADM Renderer；JOC、OAMD、IAB 等输入仍需要各自的元数据适配与语义证据。

本次审阅的固定版本：

| 项目 | 固定提交 | 许可与用途 |
| --- | --- | --- |
| [EBU libear](https://github.com/ebu/libear/tree/2db69f8fcea0bc5db8a78e14a9c2ae6ed4283c15) | `2db69f8fcea0bc5db8a78e14a9c2ae6ed4283c15`，源码版本 0.9.0 | [Apache-2.0](https://github.com/ebu/libear/blob/2db69f8fcea0bc5db8a78e14a9c2ae6ed4283c15/LICENSE)，C++ 增益计算与 DSP 组件 |
| [EBU ADM Renderer](https://github.com/ebu/ebu_adm_renderer/tree/5bb17b4278e8e67f24f90efb7a81a8aea7aed4f3) | `5bb17b4278e8e67f24f90efb7a81a8aea7aed4f3` | [三条款 BSD 式许可，含明确专利权保留条款](https://github.com/ebu/ebu_adm_renderer/blob/5bb17b4278e8e67f24f90efb7a81a8aea7aed4f3/LICENSE)；Python 参考 renderer，提供 ADM 时序、Cartesian、zone、channel lock 与 screen 行为的比对依据 |

### libear 可复用范围

| 属性/能力 | 固定版本实现证据 | 适配要求 |
| --- | --- | --- |
| 极坐标对象位置、gain | `GainCalculatorObjects` 根据元数据计算增益 | 动态元数据逐段计算并按照格式时序形成增益轨迹 |
| width / height / depth | `PolarExtentPanner` 参与对象增益计算 | 保留 ADM 单位与范围，验证点源、扩展源、距离变化 |
| diffuse | 返回 direct / diffuse 两组增益 | 组合延迟补偿、decorrelator 与 DSP 后验收 |
| ADM Cartesian | `conversion` 可转换位置和 extent；对象增益器对原生 Cartesian 返回 `not_implemented` | 显式转换并验证转换后的效果，原生 Cartesian renderer 另行评估 |
| divergence / zoneExclusion / channelLock / screenRef / screenEdgeLock | 官方支持表与实现标明未实现 | 准入阶段返回属性级能力错误，扩展实现须经 Python EAR 对照 |
| 标准扬声器与 custom geometry | 支持 BS.2051 及受限的相似分层布局 | 记录 nominal 与 actual position；OOA top-side 组合与任意 custom 布局需要独立资格测试 |
| PCM 时序 | 提供 GainInterpolator、DelayBuffer、BlockConvolver 等组件 | 宿主组装完整 DSP 路径，明确延迟、尾部、分段与 reset |

实现证据：[对象增益源码](https://github.com/ebu/libear/blob/2db69f8fcea0bc5db8a78e14a9c2ae6ed4283c15/src/object_based/gain_calculator_objects.cpp)、[支持表](https://github.com/ebu/libear/blob/2db69f8fcea0bc5db8a78e14a9c2ae6ed4283c15/docs/index.rst)、[DSP 组成](https://github.com/ebu/libear/blob/2db69f8fcea0bc5db8a78e14a9c2ae6ed4283c15/docs/dsp.rst)、[布局要求](https://github.com/ebu/libear/blob/2db69f8fcea0bc5db8a78e14a9c2ae6ed4283c15/docs/loudspeaker_layouts.rst)。

`GainCalculatorObjects::calculate` 使用临时 Eigen 动态向量，初始化及异常也需要明确边界。生产接入时应在工作线程计算增益和准备状态，实时线程只执行经过内存与延迟验证的 DSP。任意 custom 布局的行为在 upstream 文档中被列为可能随版本变化，因此版本固定与实际几何测试必须同时保留。

libear 的构建依赖包含 Boost、Eigen、xsimd 与 KISS FFT。接入时固定这些版本，保留各自许可及 notices，并记录静态或动态链接方式。目前依赖处于源码评估阶段，库内的场景基础仍只依赖 C++20 标准库。

### 验收顺序

1. 将明确的角色和 nominal/actual geometry 转为 renderer 布局，逐个验证 2、6、8、10 声道及目标 custom 几何。
2. 用静止点源、越过前后/高低边界的连续运动、extent 和 gain 变化对比固定 Python EAR；记录完整增益向量与 PCM 误差。
3. 按源格式实现元数据时序，覆盖分段输入、跳转、间隙、reset、插值结束及延迟尾部。
4. 每种元数据属性均具备来源语义、能力判定及错误路径；zone/screen 等扩展通过对应参考样例后进入支持矩阵。
5. JOC、OAMD 或其他发行格式的映射验证独立进行，公开标准 renderer 的一致性与特定厂商 renderer 的等价性分别报告。

当前测试覆盖几何数值、身份映射、每路独立脉冲重排及场景采样时序。libear 完整 DSP 接入、硬件声场和厂商参考渲染属于待验证范围。
