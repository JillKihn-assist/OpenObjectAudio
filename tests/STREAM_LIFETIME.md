# 持续流与生命周期测试

三项测试经 `ooa.h` 长时间读取同一条自写码流：E-AC-3/JOC、ADM/BW64 和 IAMF。三者共用 `lifetime_support.hpp` 中的摘要、参数解析和进程内存快照。

## E-AC-3/JOC

`ooa.stream_lifetime` 验证默认原生 S420/S448 v2 渲染链路。启用固定 FFmpeg、KISS FFT、libear 和 ETSI JOC 表的测试构建会注册该项。构建参数见[项目说明](../README.md)。

```sh
ctest --test-dir /tmp/ooa-build --output-on-failure -R '^ooa\.stream_lifetime$'
/tmp/ooa-build/ooa_stream_lifetime_tests tests/c_api_room.ec3 8192
```

默认 CTest 每周期输入 32 个 AU。完整 SDK 工作流另行输入每周期 8,192 个 AU，相当于 262.144 秒的 48 kHz 源音频，四周期共 1,048.576 秒。三项长测在同一步骤运行，上限为 20 分钟，输出记录在该步骤日志中。测试复用自写的 `c_api_room.ec3`，按连续 JOC 序号生成各 AU 并更新 E-AC-3 CRC，起始序号为 1019，每次由 1023 回绕至 1。程序按 AU 交付一个解码器，每周期要求一次配置确认。

每周期验证解码器起始时钟、PTS、源字节位置、577 样本算法延迟和 1,152 样本滤波尾部，将有效范围累计到准确的输入样本数。素材中两路顶后床分别到达 2.0 的前置、5.1 的环绕、5.1.2 的顶侧和 5.1.4 的顶后，按默认 profile 的路由系数核对真实 PCM，并检查其余扬声器的静音及实际 PCM 顺序。

同一个解码器和四个渲染器各执行两次 reset。两帧从首轮保留到会话销毁后，期间核对其 PCM、源 payload 和定时元数据，再由宿主释放引用。三轮结束后创建全新的解码器和渲染器重放，逐周期核对场景和各布局的 PCM 摘要。摘要用于同一进程内的比对。

显式指定 AU 数时，各程序记录基线和各周期四分位点等进程内存快照，E-AC-3/JOC 另记录暖机点、排空后、解码器 reset 后，以及会话销毁和持有帧释放后的快照。表中的字段均以字节计。

| 平台 | 字段 | 含义 |
| --- | --- | --- |
| macOS | `rss_bytes` | `TASK_VM_INFO.resident_size`，当前驻留集。 |
| macOS | `footprint_bytes` | `TASK_VM_INFO.phys_footprint`，内核归计到进程的物理内存占用。 |
| Linux | `rss_bytes` | `/proc/self/statm` 的 resident 页数乘系统页大小，近似当前驻留集。 |
| Windows | `working_set_bytes` | `PROCESS_MEMORY_COUNTERS_EX.WorkingSetSize`，当前工作集。 |
| Windows | `private_commit_bytes` | `PROCESS_MEMORY_COUNTERS_EX.PrivateUsage`，进程的私有内存提交量，涵盖驻留与非驻留的私有提交内存。 |

在这三个平台，显式采样失败时各项长测返回错误。其他平台运行相同功能验证，内存列标记为 `unavailable`。这些都是当前值，适合在同一平台与构建条件下观察趋势。进程快照涵盖库、宿主缓冲、动态链接库以及分配器缓存，分配器可在释放后保留已提交页面。泄漏判定需要单独的分配追踪。

## ADM/BW64

`ooa.adm_lifetime` 需要 ADM 读取器和场景渲染器。测试在内存中生成 48 kHz、16 位、三轨的 BW64：两个 DirectSpeakers 床声道（M+030/M-030）和一个分 16 个 audioBlockFormat 移动的 Point 对象。PCM 按样本位置计算，读回调可在指定字节注入一次持续的读取失败。两个节目分别为床加对象和仅床。

```sh
ctest --test-dir /tmp/ooa-build --output-on-failure -R '^ooa\.adm_lifetime$'
/tmp/ooa-build/ooa_adm_lifetime_tests 8192
```

默认每周期 48 个单位，每单位 1,536 样本。显式参数指定每周期单位数，最少 48。四个场景渲染器输出 2.0、5.1、5.1.2 和 5.1.4。

1. 以 1,536 样本读取全程，核对每帧不跨越 block 边界、信号与源样本逐一相等，记录各轨和各布局的流摘要、六个窗口的输出及两个持有帧，并检查对象在每个布局中可闻。
2. 回到开头以 997 样本读取，中途注入读取失败：核对诊断的字节位置、源仍失败时错误重复、越过可读末尾的 seek 被拒且位置不变；源恢复后以新 epoch 从原位置续读，摘要与第 1 轮一致。
3. 以新 epoch 打乱顺序 seek 到六个窗口，以 300 样本重放并逐样本对照第 1 轮。
4. 在对象节目中途换到仅床节目，读取时核对对象轨缺席、床逐样本输出到左右前置，再回到对象节目对照窗口。
5. 销毁读取器和渲染器后，用新渲染器重新渲染两个持有帧，逐样本对照第 1 轮，再释放。
6. 新读取器和新渲染器以 4,096 样本读取全程，摘要与第 1 轮一致。

## IAMF

`ooa.iamf_lifetime` 需要 IAMF 适配器和 OAR 渲染器。测试按需生成 LPCM 码流：帧长 960 样本，对象在每个时间单元内移动并衰减，到单元末尾回到起点和 0 dB，第二个混合呈现为立体声床。首单元剪除前 17 样本，末单元剪除后 23 样本。

```sh
ctest --test-dir /tmp/ooa-build --output-on-failure -R '^ooa\.iamf_lifetime$'
/tmp/ooa-build/ooa_iamf_lifetime_tests 8192
```

默认每周期 24 个时间单元，显式参数最少 24。每代读取器重新创建 2.0、5.1、7.1 和 5.1.4 的 OAR 渲染器，各帧的有效区内信号逐一等于 LPCM 字。

1. 以 4,096 字节分块读取全程，记录各布局的流摘要、若干单元的输出和两个持有帧。
2. reset 后以 1,021 字节分块重放，摘要一致。
3. 在中途某单元前插入一个 `obu_size` 超过 8 字节的 OBU：核对 CORRUPT、OBU 阶段和插入处的字节位置，此后 push、receive、finish 均返回 INVALID_STATE；以新 epoch 从首个未交付单元 reset 续读，摘要一致。
4. 以新 epoch 从四处起始单元读取，逐样本对照第 1 轮。
5. 切换到立体声床呈现，床在左右前置的误差小于 2e-5，其余声道接近静音；再切回对象呈现对照。
6. 销毁读取器和渲染器后，以持有帧各自新建渲染器渲染，逐样本对照第 1 轮，再释放。
7. 新读取器以 8,192 字节分块读取全程，摘要一致。

完整 SDK 工作流在 E-AC-3/JOC 长测之后以每周期 8,192 个单位运行两项长测。

E-AC-3/JOC 测试从文件读取自写的 48 kHz 双床槽素材，随后在内存中处理，覆盖所述载体、布局与生命周期。商业渲染对照、其他 JOC/OAMD 工具组合和异常输入另行验证。
