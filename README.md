# OpenObjectAudio

Open-source object-audio decoding, scene representation, and spatial rendering.

OpenObjectAudio（OOA）面向播放器、音频工具和研究应用，目标是提供独立于 UI 框架的对象音频处理核心 `libooa` 与版本化 C 接口。

项目处于内部原型阶段。当前代码提供 E-AC-3 固定头与访问单元检查、合成对象场景和扬声器几何工具。生产级基础音频解码、JOC 重构、对象绑定和空间渲染仍处于设计与验证阶段，格式支持以各阶段的测试证据为准。

## 研发范围

- 以 Dolby Digital Plus / JOC 为首个载体，保留基础音频、对象信号和定时元数据。
- 对象场景采用明确的坐标、声道语义和时间基准。
- 渲染器根据实际扬声器几何输出 PCM，覆盖立体声与带高度声道的布局。
- 流式读取、时间戳、重置与跳转保持可重复。
- 稳定 C 接口服务 C++、Rust 等宿主；Moonwake 是首个计划集成客户端。

## 设计文档

- [顶层架构](docs/ARCHITECTURE.md)：模块职责、流式场景、时间、内存、线程与能力边界。
- [C ABI 草案](docs/API_DESIGN.md)：目标接口、所有权和状态推进规则。
- [研发路线图](docs/ROADMAP.md)：阶段产物与发布门槛。
- [解码器集成](docs/DECODER_INTEGRATION.md)、[E-AC-3 / JOC](docs/formats/eac3-joc.md)、[渲染](docs/rendering.md)：候选依赖与已核对的技术范围。
- [验证方案](docs/VALIDATION.md)：语料来源、行为测试与分阶段证据。

## 当前实现

| 模块 | 当前范围 |
| --- | --- |
| `BitReader` | 有界位读取、跳过和字节对齐 |
| E-AC-3 检查 | 固定前缀到 `bsid`、连续同步帧定界、调用方提供的完整访问单元的子流顺序与块数检查 |
| 场景原型 | 合成对象轨迹、整数 sample 时间、位置与线性增益插值、PCM 通道绑定检查 |
| 扬声器几何 | 物理坐标换算、2/6/8/10 通道布局、按扬声器身份与几何建立通道排列 |
| 语料清单工具 | 来源和使用条件记录、文件大小与 SHA-256 校验 |

`include/ooa/*.hpp` 是实验性内部 C++ 接口，可随原型演进。当前 CMake 的 `ooa` 静态目标用于当前原型的开发与测试；版本化 C ABI、安装包和稳定宿主接口按设计草案及真实消费者验证后交付。访问单元检查的有效性范围限于已解析前缀和结构；完整 BSI、CRC、音频 payload、EMDF/OAMD 和 JOC 处理列入后续阶段。

## 构建与测试

需要 CMake 3.20+、支持 C++20 的编译器，以及运行测试所需的 Python 3.9+。当前核心只使用 C++ 标准库；测试在本地处理合成数据与临时文件，运行时保持无声执行。

从仓库根目录执行，构建产物保存到源码目录之外：

```sh
cmake -S . -B /tmp/openobjectaudio-build/release -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/openobjectaudio-build/release --parallel
ctest --test-dir /tmp/openobjectaudio-build/release --output-on-failure
```

CTest 注册访问单元、场景与几何、语料清单三组行为测试。只构建静态核心时可设置 `-DBUILD_TESTING=OFF`，此时 Python 依赖也随测试关闭。

Clang、AppleClang 或 GCC 开发构建可同时启用 ASan 和 UBSan：

```sh
cmake -S . -B /tmp/openobjectaudio-build/sanitize \
  -DCMAKE_BUILD_TYPE=Debug -DOOA_ENABLE_SANITIZERS=ON
cmake --build /tmp/openobjectaudio-build/sanitize --parallel
UBSAN_OPTIONS=halt_on_error=1 \
  ctest --test-dir /tmp/openobjectaudio-build/sanitize --output-on-failure
```

## 开发原则

公开标准与可重复的信号验证构成实现依据。成熟基础库按许可作为依赖使用，第三方实现作为对照时保留来源和能力边界。对象重构、语义绑定、空间渲染和用户可见支持状态分别验收。

C++20 是初始核心实现语言。构建产物与下载的外部语料保存在源码目录之外。

## License

Project-authored code is licensed under Apache-2.0. Third-party dependencies and test materials retain their own licenses. Codec patent and trademark rights are separate from the source-code license.
