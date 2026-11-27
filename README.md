# OpenObjectAudio

Open-source object-audio decoding, scene representation, and spatial rendering.

OpenObjectAudio（OOA）面向播放器、音频工具和研究应用，提供独立于 UI 框架的对象音频处理核心与 C 接口。

项目处于研发起步阶段，尚未提供生产可用的 Dolby Atmos 解码器。解码、对象绑定和目标扬声器渲染分别建立验证结果，格式支持以测试证据为准。

## 研发范围

- 以 Dolby Digital Plus / JOC 为首个载体，保留基础音频、对象信号和定时元数据。
- 对象场景采用明确的坐标、声道语义和时间基准。
- 渲染器根据实际扬声器几何输出 PCM，覆盖立体声与带高度声道的布局。
- 流式读取、时间戳、重置与跳转保持可重复。
- 稳定 C 接口服务 C++、Rust 等宿主；Moonwake 是首个计划集成客户端。

## 开发原则

公开标准与可重复的信号验证构成实现依据。成熟基础库按许可作为依赖使用，第三方实现作为对照时保留来源和能力边界。对象重构、语义绑定、空间渲染和用户可见支持状态分别验收。

C++20 是初始核心实现语言。构建产物与下载的外部语料保存在源码目录之外。

## License

Project-authored code is licensed under Apache-2.0. Third-party dependencies and test materials retain their own licenses. Codec patent and trademark rights are separate from the source-code license.
