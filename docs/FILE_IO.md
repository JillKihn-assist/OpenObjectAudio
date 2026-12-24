# 本地文件读取与导出

`libooa_io` 提供文件接口 ABI 1.1。目录可列出容器里的其他音轨。裸 E-AC-3 从文件起点的同步字识别，支持逐帧 16 位字交换。目录的采样率与声道数来自首个同步帧，选中节目的实际布局以解码结果为准。PCM 读取和导出使用 [Full SDK](SDK_BUILD.md)。

| 输入 | 文件 | 渲染选择 |
| --- | --- | --- |
| E-AC-3/JOC | 裸流、MKV、MKA | 可重建、绑定和渲染的节目，ID 0–7，默认 0 |
| TrueHD | FBA 裸流（可带 16 字节时间戳）、MKV、MKA、普通及分片 MP4 | 48 kHz 第四呈现，布局见[支持矩阵](SUPPORT.md)。其他呈现的信号解码见[底层接口](formats/truehd.md) |

CLI 和 `libooa_io` 共用原生 Matroska 与 MP4 索引。上表列出文件游标的输入范围。CLI 还可按 MP4 编辑列表解码 E-AC-3。目录保留全局流号，未识别的编码名称留空。

Matroska 的 `DiscardPadding` 按整个 Block 结算一次。带裁剪的 E-AC-3 Block 和 TrueHD Block 在还原帧头后最多 64 MiB。TrueHD 文件游标按原文件的字节区间跳转，使用帧头剥离压缩的音轨可通过 CLI 顺序解码。

## Python

将 SDK 下的 `share/OpenObjectAudio/python` 加入 Python 模块搜索路径。以下示例使用 [full SDK](SDK_BUILD.md) 和一条含 JOC 的音轨。

```python
import ooa

lib = ooa.Library.from_prefix("/opt/ooa")
for track in lib.probe("movie.mkv").streams:
    print(track.index, track.codec, track.language, track.sample_rate)

# 选中全局流号 2，列出其首个完整访问单元中的独立节目。
print(lib.probe("movie.mkv", stream=2).programmes)
with lib.open("movie.mkv", stream=2, programme=0, layout="7.1.4") as audio:
    print(audio.sample_rate, [s.name for s in audio.speakers])
    audio.seek(seconds=1.5)
    while (block := audio.read(1024)) is not None:
        print(block.start_sample, block.sample_count, block.planes[0][0])

result = lib.render_file("room.ec3", "mix.wav", layout="5.1")
print(result.path, result.frame_count)
```

- `stream` 与 CLI 的 `--stream` 相同，视频也占编号。只有一条可用的未加密音轨时可省略。多条候选时，错误中列出可选流号。TrueHD 省略 `programme`，读取器报告 `audio.programme == 3`。
- `probe(path)` 读取目录，未知值为 `None`。E-AC-3 指定 `stream` 或 `programme` 才探测首个完整访问单元。TrueHD 指定 `stream` 时 `programmes` 为空。目录采样率是容器声明值，输出以 `audio.sample_rate` 为准。后续帧仍需逐帧验证。
- `layout` 使用[原生 JOC 布局](SUPPORT.md#扬声器布局)或 `binaural`。双耳需要 48 kHz 和对应的 `oamd_binaural` 或 `truehd_binaural` 能力。文件接口采用核心默认渲染规则，遇到缺失的对象绑定或无法处理的控制会报告错误。
- `read(n)` 返回 1 到 n 帧，允许短读。每个声道是一份 Python 持有的 `array('f')`，关闭后仍可使用。正常排空时返回 `None`，此时 `audio.frame_count` 为最终长度。此前长度可为 `None`。

## TrueHD 时间线与索引

```python
with lib.open("film.mkv", stream=2, layout="7.1.4", index_path="film-2.idx") as audio:
    print(audio.frame_count, audio.stats.index_reused)
    audio.seek(sample=48000)
    block = audio.read(1024)
    print(audio.stats)

lib.render_file("film.mkv", "excerpt.wav", stream=2, layout="5.1",
                start_sample=48000, frame_count=96000, index_path="film-2.idx")
```

打开时可取得剪辑后的总帧数。每次引用同一段媒体都有自己的输出区间，空编辑生成指定时长的静音。Matroska 保留 Block 级裁剪。双耳预卷和尾部补偿在编码时钟上进行，跳转使用剪辑后的可听位置。

- 默认在内存建表。首次打开扫描完整压缩音轨，从最后一个主同步点解码到末尾以核对终止填充。只有一个主同步点时，这一步会解码全轨。渲染和对象绑定按读取进度验证。
- `index_path` 指向调用方管理的本地文件。索引保存字节位置、可听区间和媒体时钟。复用要求文件身份、大小、修改及变更时间、流号、呈现和版本一致。索引版本 3 还校验 MP4 的完整 `moov` 内容，覆盖编辑列表和采样表。裸流和 Matroska 各取首尾最多 64 KiB。该校验用于发现时间戳粒度内的改写，覆盖范围外的原地修改仍依赖文件属性变化。校验失败时重建已识别的索引。其他文件受保护。磁盘索引上限 256 MiB，应放在应用可控目录。相邻的新索引与 WAV 同批发布。
- `audio.stats` 报告磁盘命中标志 `index_reused`、建表扫描的基本流字节数 `scan_bytes`、读取与预卷请求的基本流字节数 `read_bytes`、累计预卷帧数 `preroll_frames` 和当前内存检查点数 `checkpoints`。这些指标单独计量建表扫描与播放，容器头、末段长度核对及物理存储读放大另计。
- 解码器、滤波器和运动历史只在当前游标内保存。检查点按需创建，初始间隔 24,000 帧，达到 128 个时保留起点并逐步加大间距。重开可以省去建表扫描，首次远距离跳转仍可能需要从头预卷。切换布局时可复用同一份磁盘索引。

## 时间与错误

所有位置以每声道输出采样帧计，从零开始。裸流保留 JOC 滤波器响应，Matroska 选取编码有效区间，按码流采样率换算 CodecDelay，每个 Block 的 DiscardPadding 只应用一次。双耳渲染补偿延迟。相同码流的裸流和封装文件可以具有不同的零点和总长度。

`seek(sample=N)` 和 `seek(seconds=T)` 二选一。秒数乘输出采样率后向下取整。返回值是下一帧的位置，可恰好定位到末尾。TrueHD 从目标之前的可用检查点恢复。JOC 当前块内的可听区间按内存索引定位，其他位置从首个访问单元重新解码和预卷。候选读取器准备成功后才替换旧状态。跳转失败或取消会保留原位置和未交付的 PCM。

`seek(sample=N, cancel=callback)` 在预卷过程中同步调用无参数回调。返回真会以 `OOA_IO_CANCELLED` 结束，Python 回调异常原样传回。阻塞的文件读取可能推迟下一次检查。每个游标在工作线程串行使用，多个游标可并行。输入文件在游标存续期间应保持不变，跳转时会复核文件身份。

`ooa.Error.diagnostic` 给出操作阶段、消息和可用的字节位置。解复用位置指向容器读取处，解码和渲染位置按所选基本流计算。核心给出诊断时还提供 `core_stage`、`detail` 和已知的 `bit`。消费过程中遇到错误，后续读取保留这次错误，成功跳转可重新读取。

`render_file` 独立打开输入。`start_sample` 默认为 0，`frame_count` 省略时导出到末尾。指定长度时必须完整读到该区间。目标为新建的浮点 WAVE，临时文件写完后在目标目录通过硬链接发布。目标已存在、文件系统缺少硬链接能力或输出范围越界时，调用失败并清理临时文件。

## C11 宿主

```cmake
find_package(OpenObjectAudio CONFIG REQUIRED COMPONENTS io)
target_link_libraries(player PRIVATE OOA::ooa OOA::ooa_io)
```

包含 [ooa/io.h](../include/ooa/io.h)。以 `ooa_io_get_api(1, 1, sizeof(io), &io)` 获取 `ooa_io_api_v1`。向 `probe`、`open` 和 `render_file` 传入已加载核心的 `ooa_get_api`，JOC 需要核心 ABI 1.6，TrueHD 需要 1.7 及相应渲染能力。文件 ABI 1.0 客户端仍可传入原函数表和配置大小。ABI 1.1 在 `ooa_io_config` 末尾增加 `index_path`，在函数表末尾增加 `stats`，后者仅适用于 TrueHD。两个库均应保留到所有游标关闭。

结构体清零后填入 `struct_size`。自动选轨使用 `OOA_IO_AUTO_STREAM`，导出到末尾使用 `OOA_IO_ALL_FRAMES`。目录回调的字符串仅在回调期间有效。宿主分配 `ooa_audio_buffer`，可用逐声道步长写入交错缓冲区。零容量返回 `OOA_BUFFER_TOO_SMALL` 并保留位置。完整调用见 [C11 消费示例](../tests/io_host.c)。
