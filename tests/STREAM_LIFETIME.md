# E-AC-3/JOC 持续流与生命周期测试

`ooa.stream_lifetime` 验证默认原生 S420/S448 v2 渲染链路。启用固定 FFmpeg、KISS FFT、libear 和 ETSI JOC 表的测试构建会注册该项。构建参数见[项目说明](../README.md)。

```sh
ctest --test-dir /tmp/ooa-build --output-on-failure -R '^ooa\.stream_lifetime$'
/tmp/ooa-build/ooa_stream_lifetime_tests tests/c_api_room.ec3 8192
```

默认 CTest 每周期输入 32 个 AU。完整 SDK 工作流另行输入每周期 8,192 个 AU，相当于 262.144 秒的 48 kHz 源音频，四周期共 1,048.576 秒。长测步骤上限为 10 分钟，输出记录在该步骤日志中。测试复用自写的 `c_api_room.ec3`，按连续 JOC 序号生成各 AU 并更新 E-AC-3 CRC，起始序号为 1019，每次由 1023 回绕至 1。程序按 AU 交付一个解码器，每周期要求一次配置确认。

每周期验证解码器起始时钟、PTS、源字节位置、577 样本算法延迟和 1,152 样本滤波尾部，将有效范围累计到准确的输入样本数。素材中两路顶后床分别到达 2.0 的前置、5.1 的环绕、5.1.2 的顶侧和 5.1.4 的顶后，按默认 profile 的路由系数核对真实 PCM，并检查其余扬声器的静音及实际 PCM 顺序。

同一个解码器和四个渲染器各执行两次 reset。两帧从首轮保留到会话销毁后，期间核对其 PCM、源 payload 和定时元数据，再由宿主释放引用。三轮结束后创建全新的解码器和渲染器重放，逐周期核对场景和各布局的 PCM 摘要。摘要用于同一进程内的比对。

显式指定 AU 数时，程序记录基线、暖机点、各周期的四分位点、排空后、解码器 reset 后，以及会话销毁和持有帧释放后的进程内存快照。表中的字段均以字节计。

| 平台 | 字段 | 含义 |
| --- | --- | --- |
| macOS | `rss_bytes` | `TASK_VM_INFO.resident_size`，当前驻留集。 |
| macOS | `footprint_bytes` | `TASK_VM_INFO.phys_footprint`，内核归计到进程的物理内存占用。 |
| Linux | `rss_bytes` | `/proc/self/statm` 的 resident 页数乘系统页大小，近似当前驻留集。 |
| Windows | `working_set_bytes` | `PROCESS_MEMORY_COUNTERS_EX.WorkingSetSize`，当前工作集。 |
| Windows | `private_commit_bytes` | `PROCESS_MEMORY_COUNTERS_EX.PrivateUsage`，进程的私有内存提交量，涵盖驻留与非驻留的私有提交内存。 |

在这三个平台，显式采样失败时长测返回错误。其他平台运行相同功能验证，内存列标记为 `unavailable`。这些都是当前值，适合在同一平台与构建条件下观察趋势。进程快照涵盖库、宿主缓冲、动态链接库以及分配器缓存，分配器可在释放后保留已提交页面。泄漏判定需要单独的分配追踪。

测试从文件读取自写的 48 kHz 双床槽素材，随后在内存中处理，覆盖所述载体、布局与生命周期。商业渲染对照、其他 JOC/OAMD 工具组合和异常输入另行验证。
