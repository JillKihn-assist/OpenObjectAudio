# OAMD 原生渲染的准备与执行测试

`ooa.oamd_realtime` 与 `ooa.oamd_realtime_measure` 与 `ooa.oamd_renderer` 同条件注册：构建启用固定 KISS FFT、libear 和 ETSI JOC 表。接口合同见[原生渲染的准备与执行](../docs/rendering-oamd.md#准备与执行)，各渲染路径的审计见[实时路径审计](../docs/rendering.md#实时路径审计)。

## 等价与分配测试

`ooa_oamd_realtime_tests` 用两个同配置的渲染器处理同一组 JOC 绑定帧：一个调用 `process`，另一个用 `prepare` 生成计划后由 `OamdRenderPlan::execute` 写出。

- 5.1 与 7.1.4 目标上的中心床时间线，含跨包、跨切片和中途打断的增益斜坡，整包切分和两种随机切分，两种冷启动策略；16 槽 9.1.6 床到 9.1.6 目标，每个样本都处在斜坡中；LFE 平面与两路 JOC 行到 5.1。
- 全部帧先准备，再在另一线程由后向前执行；另用一个计划逐帧准备、执行、复用。输出与 `process` 逐位相同，区间和平面数一致。
- 冷启动切片从进行中的斜坡开始，计划带有同一相位。
- 每次 `execute` 期间统计本线程的 `operator new`，要求为零。
- 未准备或已移出的计划、平面数不符、空平面指针返回 `invalid_bound_frame`，不写任何样本。`prepare` 失败（不连续、数值溢出、drain 之后）清空计划，渲染器保持原位置和增益，随后的帧与参考逐位相同。

## 回调测量

`ooa_oamd_realtime_measure` 模拟设备回调。工作线程解码自写 JOC 流、按周期切片并提前准备计划，经单生产者单消费者环形队列交给回调线程；帧引用由工作线程释放。回调线程按时钟等待每个周期起点，执行下一个计划到预分配的平面，再把计划交回。启动前先填满队列，相当于宿主预先缓冲。

内容为 16 槽 9.1.6 床（S448 Table 6 配置 7），每个 1536 样本包含两次 767 样本的增益斜坡，因此每个输出样本都经插值，相当于该布局下的最大矩阵（16 输入 × 16 输出）与持续插值。

| 参数 | 缺省 | 含义 |
| --- | --- | --- |
| `--period` | 256 | 每次回调的样本数（48 kHz） |
| `--seconds` | 10 | 媒体时长 |
| `--queue` | 4 | 计划数，即工作线程最多提前的周期数 |
| `--layout` | `9.1.6` | 目标布局：`2.0`、`5.1`、`7.1.4`、`9.1.6` |

程序输出一行 JSON：

| 字段 | 含义 |
| --- | --- |
| `os`、`compiler`、`build` | 平台、编译器和是否 Release（`NDEBUG`） |
| `budget_us` | 一个周期的时长 |
| `execute_us` | `execute` 用时的 p50、p90、p99、p99.9 与最大值（微秒） |
| `wake_late_us` | 回调线程晚于周期起点醒来的时间，反映系统调度，与库无关 |
| `prepare_us` | 工作线程 `prepare` 用时，供对照，不计入回调 |
| `deadline_misses` | 回调结束晚于周期终点的次数 |
| `underruns` | 回调时没有已准备计划的次数 |
| `allocations_in_callback` | 回调中的 `operator new` 次数 |
| `priority` | 回调线程获得的优先级：Linux/macOS 请求 `SCHED_FIFO`，Windows 请求 `THREAD_PRIORITY_TIME_CRITICAL`；被拒绝时注明原因并以普通优先级运行 |

用时只作记录，不影响退出码。回调中出现分配、`execute` 或 `prepare` 返回错误时退出码为 1，参数错误为 2。CTest 以 `--seconds 1` 运行，检查的是零分配和无错误。

回调线程忙等每个周期起点并让出时间片，因为休眠会按调度节拍或定时器合并推迟。真实宿主由设备回调驱动，`wake_late_us` 与 `deadline_misses` 因此只说明本机调度条件下的余量；`execute_us` 才是声明实时能力所依据的执行耗时。

## 在目标机器上复测

CI 运行器是共享虚拟机，其数据只作参考。声明实时能力需要在目标机器上以 Release 构建测量。用 `tools/build_sdk.py build --config full --variant release` 构建后：

```sh
# Linux / macOS
for period in 128 256 512; do
  "$BUILD/full-release/ooa_oamd_realtime_measure" --period "$period" --seconds 60
done
```

```powershell
# Windows
foreach ($period in 128, 256, 512) {
  & "$env:BUILD\full-release\Release\ooa_oamd_realtime_measure.exe" --period $period --seconds 60
}
```

Linux 上请求 `SCHED_FIFO` 需要 `rtprio` 资源限制或 `CAP_SYS_NICE`；没有时 `priority` 记为被拒绝，测量照常进行。记录时保留整行 JSON，并注明 CPU 型号、电源模式和同时运行的负载。

## CI 参考记录

三个完整 SDK 工作流在 Release 构建后各运行一次周期 128、256、512 的 9.1.6 测量（每次 10 秒）和一次 256 样本的 5.1 测量，整行 JSON 留在该步骤日志中。以下数字仅来自 CI 共享运行器，不作为实时能力依据。

9.1.6（16 输入 × 16 输出），`execute` 耗时为 p50 / p99 / 最大值（微秒），超时为 `deadline_misses`：

| 平台 | 编译器 | 优先级 | 128 样本（2667 μs） | 256 样本（5333 μs） | 512 样本（10667 μs） | 超时 |
| --- | --- | --- | --- | --- | --- | --- |
| Linux x64 | GCC 13.3 | 普通（`SCHED_FIFO` 被拒绝） | 35 / 51 / 67 | 69 / 73 / 99 | 137 / 162 / 318 | 0 / 0 / 0 |
| Windows x64 | MSVC 19.52 | `time_critical` | 17 / 34 / 50 | 33 / 59 / 73 | 84 / 127 / 206 | 0 / 0 / 0 |
| macOS arm64 | Apple clang 21 | `SCHED_FIFO` | 22 / 89 / 3271 | 46 / 151 / 2200 | 82 / 295 / 795 | 343 / 20 / 0 |

5.1（16 × 6）在 256 样本时：Linux 26 / 37 / 39，Windows 18 / 26 / 45，macOS 21 / 72 / 921。三平台回调中的分配均为零，Linux 与 Windows 无欠载。macOS 一行来自回调线程先休眠再忙等的早期版本，其超时主要由休眠返回过迟造成（醒来延迟的 p99 达数毫秒），执行耗时的长尾也反映共享虚拟机的抢占；改为全程忙等后 macOS 运行器两次都未能分配，尚无新数据。
