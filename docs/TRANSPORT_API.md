# IEC 61937 离线封装接口

`ooa_transport_host` 将完整的压缩音频访问单元（AU）封装为 IEC 61937 数据突发（burst）。C11 宿主使用 `<ooa/transport.h>` 和独立的 ABI 1.0 函数表。共享库只有一个入口 `ooa_transport_get_api`，可独立于 `libooa` 安装和加载。

宿主负责解封装、划分 AU 和选择输出路径。封装器在工作线程上运行，允许分配内存。它只生成字节流，不打开音频设备。HDMI 接收端能力、实际直通和硬件时序需单独验证。接口范围限于已有编码流，不提供 PCM 解码、对象渲染或 PCM 转 MAT 2.0。

## 安装与链接

从源码根目录构建并显式安装 `transport` 组件。

```sh
cmake -S . -B build -DOOA_BUILD_STREAMS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --target ooa_transport_host
cmake --install build --config Release --component transport --prefix /path/to/sdk
```

宿主配置时将安装前缀加入 `CMAKE_PREFIX_PATH`，在宿主的 CMake 工程中链接目标。

```cmake
find_package(OOATransport CONFIG REQUIRED)
target_link_libraries(player PRIVATE OOA::transport_host)
```

## 输入和载波

每个句柄在创建时选定一种格式。每次 `push` 提交一个非空、完整的 AU，数据在调用期间有效。

| 格式 | 一个 AU 的内容 | 成功时的载波 |
| --- | --- | --- |
| `OOA_TRANSPORT_AC3` | 单帧 AC-3，或每个子流各六个音频块的 E-AC-3。短帧组合要求主子流块数一致，并从同步边界开始。支持 32、44.1、48 kHz。 | 双通道。AC-3 为源采样率、1,536 帧，E-AC-3 为源采样率的 4 倍、6,144 帧。 |
| `OOA_TRANSPORT_DTS_CORE` | 一个正常 DTS core 帧，含 512、1,024 或 2,048 个采样。支持 14/16 位和两种字节序。 | 双通道，沿用源采样率和帧长。 |
| `OOA_TRANSPORT_DTS_HD` | 正常 48 kHz 大端 16 位 core 帧，含 512 或 1,024 个采样，按需补零至 32 位边界，再接一个含可识别音频组件的 ExSS 0。整个 AU 须能装入单个周期。 | 八通道、192 kHz，分别为 2,048 或 4,096 帧。 |
| `OOA_TRANSPORT_TRUEHD_MAT` | 一个 TrueHD FBA AU。首个 AU 须含 major sync。保持采样率和流顺序，以首个 `input_timing` 为时钟起点。 | 八通道、3,840 帧。44.1 kHz 系列用 176.4 kHz，48 kHz 系列用 192 kHz。 |

同一条流的载波频率保持固定。E-AC-3 每个同步帧包含的音频块数在 AU 内及相邻 AU 之间保持一致。例如，前一个 AU 包含两个三块帧时，下一 AU 仍须由两个三块帧组成。改变频率或分组前先排空并重置句柄。TrueHD 时钟导致数据重叠或需要插入空周期时，封装器会拒绝该 AU。

封装器按格式检查帧边界和传输字段。JOC 等扩展随压缩负载传递。成功封装仅说明输入满足相应的封装条件。

`ooa_transport_burst.bytes` 含完整前导、负载和填充，按小端 16 位载波字交错排列。`byte_count = carrier_frames × carrier_channels × 2`，周期秒数为 `(double)carrier_frames / carrier_rate_hz`。载波通道数描述传输字排列，与节目声道布局无关。宿主须保持字节原样，避开音量、重采样和 PCM 混音路径。

`pc` 和 `pd` 分别是原始 burst-info 与 length-code。AC-3 和 DTS core 的 `pd` 按位计，E-AC-3 和 TrueHD MAT 按字节计。DTS-HD 的 `pd` 包含包装头及载波帧对齐填充，排除八字节 IEC 前导。交付整个周期时始终使用 `byte_count`。

## 调用和生命周期

1. 将主版本、最低次版本、函数表容量和地址传入 `ooa_transport_get_api`。主版本须一致，最低次版本须在库支持范围内，容量至少为完整 1.0 表。成功后 `written_size` 是写入字节数。失败时输出表保持原值。
2. 用 `create` 创建句柄。一个句柄由宿主串行调用。成功的 `push` 消费整个 AU。AC-3、E-AC-3 和 DTS 每次返回一个周期。TrueHD MAT 每次返回零到两个周期，即使为零也应提交下一个 AU。
3. 按顺序消费 `bursts[0 .. burst_count)`。宿主持有结果结构，`bytes` 和 `error` 指向库内存，借用至同一句柄下一次 `push`、`finish`、`reset` 或 `destroy`。跨调用保存或异步交付前复制所需内容。
4. 流结束时调用一次 `finish`。TrueHD MAT 会填充并返回尚未发出的最后一个周期，空的 TrueHD 流会被拒绝。成功后重复调用返回零个周期。此时继续 `push` 需要先 `reset`。
5. `reset` 保留格式，丢弃待输出数据，重置时钟和输入字节位置。卸载库之前用创建句柄的函数表调用 `destroy`。

`OOA_TRANSPORT_OK` 表示成功。失败时没有可消费的周期。

| 状态 | 宿主处理 |
| --- | --- |
| `OOA_TRANSPORT_INVALID_ARGUMENT` | 检查格式、必需指针和输入长度。修正参数后可重试。 |
| `OOA_TRANSPORT_ABI_MISMATCH` | 检查请求版本和表容量。 |
| `OOA_TRANSPORT_REJECTED` | `error` 是以 NUL 结尾的诊断文本。`error_offset` 从创建或重置后的首字节算起，指向出错帧或边界。恢复前先重置。 |
| `OOA_TRANSPORT_INVALID_STATE` | 句柄已结束或已失败。重置后从新流边界开始。 |
| `OOA_TRANSPORT_OUT_OF_MEMORY`、`OOA_TRANSPORT_INTERNAL_ERROR` | 创建失败时句柄为空。处理过程中失败时重置或销毁句柄。 |

## C11 示例

下例将已分帧的输入写入宿主打开的二进制文件。最后一次循环排空尾部周期。

```c
#include <ooa/transport.h>
#include <stdio.h>

typedef struct { const uint8_t* bytes; uint32_t size; } access_unit;

int write_stream(FILE* file, uint32_t format, const access_unit* units, size_t count) {
    ooa_transport_api_v1 api;
    ooa_transport* handle;
    if (ooa_transport_get_api(OOA_TRANSPORT_ABI_MAJOR, OOA_TRANSPORT_ABI_MINOR,
                              sizeof(api), &api) != OOA_TRANSPORT_OK)
        return -1;
    if (api.create(format, &handle) != OOA_TRANSPORT_OK) return -1;
    int rc = -1;
    for (size_t i = 0; ; ++i) {
        ooa_transport_result r;
        ooa_transport_status status = i == count
            ? api.finish(handle, &r)
            : api.push(handle, units[i].bytes, units[i].size, &r);
        if (status != OOA_TRANSPORT_OK) {
            if (r.error) fprintf(stderr, "%llu  %s\n", (unsigned long long)r.error_offset, r.error);
            goto done;
        }
        for (uint32_t j = 0; j < r.burst_count; ++j) {
            const ooa_transport_burst* b = &r.bursts[j];
            if (fwrite(b->bytes, 1, b->byte_count, file) != b->byte_count) goto done;
        }
        if (i == count) break;
    }
    rc = 0;
done:
    api.destroy(handle);
    return rc;
}
```

## 文件工具与物理格式

构建树和 `stream-tools` 安装组件的 `ooa_streams pack` 通过以上 C 函数表工作。格式参数为 `ac3`、`eac3`、`dts`、`dts-hd` 或 `truehd`，随后是输入路径和新的输出路径。文件配置可以在末尾指定 [`--coded-stream N`](formats/dts.md#读取容器中的原始轨道)。输出为包含前导、载荷和间隔的完整周期，JSON 报告单位数、周期数、载波率、通道数和文件长度。

```sh
build/ooa_streams pack eac3 tests/c_api_room.ec3 room.iec
build/ooa_streams pack truehd movie.thd movie.iec
```

- AC-3 和 DTS Core 的 Pd 为有效位数，奇数长度末字节放在最后一个载波字的高位。E-AC-3 以字节计，保留主子流 bsmod 和原有 JOC 数据。短帧从 convsync 或 blkid 边界开始。非零 bsmod 与奇数 DTS 长度可能和 FFmpeg 9.1 的 spdif 封装不同。
- DTS Core 需要留出前导与四个零子帧。512 样本对应 2048 字节载波周期，已占满周期的原始 DTS 帧无法再放入前导。DTS-HD Type IV 保留整个 AU，512 与 1024 样本的上限分别为 32732 与 65500 字节。[IEC 61937-5 修订说明](https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14/IEC-61937-5-2006-AMD1-2019.pdf#page=5)
- TrueHD 使用 [FBA 的 input_timing](https://developer.dolby.com/globalassets/technology/dolby-truehd/dolbytruehdhighlevelbitstreamdescription.pdf#page=20)，按 16 位模时钟定位 AU，允许跨过中间标记和周期边界。时间重叠或空周期返回错误。`finish` 排出最后一个周期。[IEC 61937-9](https://preview.sist.si/sist-preview/22795/80fd06255a29447e9a2d41989a9cfa47/IEC-61937-9-2017.pdf#page=9)

macOS 的 `ooa_hdmi` 列出 HDMI 与 DisplayPort 输出流的[可用物理格式](https://developer.apple.com/documentation/coreaudio/audiohardwarestream/availablephysicalformats)。运行 [`ooa_hdmi --check room.iec`](formats/hdmi.md) 可先校验载波，再逐流比对当前及可用的物理和虚拟格式。工具只读设备属性。`experimental_candidate` 仅表示字段与[公开观测](https://github.com/mpv-player/mpv/issues/18783)一致。工具保留设备上报的格式、采样率范围与查询错误，`passthrough` 始终为 `untested`。宿主需要在已确认的压缩格式下验证时钟与接收端，禁止将压缩载波送入常规 PCM 输出。
