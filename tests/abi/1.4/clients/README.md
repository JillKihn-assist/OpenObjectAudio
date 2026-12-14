# ABI 1.4 宿主

本目录保存 ABI 1.4 发布时（提交 `e8e099fc1ec2f41954a8ba3aa0047194edfc6534`）随仓库提供的全部 C 宿主，以及它们所读输入的写入程序。宿主用同一提交的 [`ooa.h`](../ooa/ooa.h) 编译，在当前库上运行，验证按 ABI 1.4 写成的程序不经修改即可使用新版本。

| 文件 | 原路径 | 内容 |
| --- | --- | --- |
| `c_api_tests.c` | `tests/c_api_tests.c` | 版本协商、结构容量、场景帧、E-AC-3/JOC 解码与渲染 |
| `c_decode.c` | `examples/c_decode.c` | 分块读取 AC-3 并解码 |
| `c_render.c` | `examples/c_render.c` | 将左声道床渲染到立体声 |
| `player_host.c` | `tests/player_host.c` | 访问单元索引、节目、播放、seek、目标切换与排空 |
| `adm_c_api_tests.c` | `tests/adm_c_api_tests.c` | ADM/BW64 读取、视图与场景渲染 |
| `c_adm_player.c` | `examples/c_adm_player.c` | ADM 文件播放示例 |
| `iamf_c_api_tests.c` | `tests/iamf_c_api_tests.c` | IAMF 读取、presentation、OAR 渲染、seek 与裁剪 |
| `c_iamf_player.c` | `examples/c_iamf_player.c` | IAMF 文件播放示例 |
| `adm_c_api_fixture.cpp` | `tests/adm_c_api_fixture.cpp` | ADM 测试文件 |
| `iamf_c_api_fixture.cpp`、`fixtures/iamf_stream.hpp` | 同名 | IAMF 测试流 |

除下列断言外，各文件与原提交逐字节相同（`git diff e8e099f:<原路径> <本目录文件>` 可复核）。这些断言要求的是当时不支持的功能返回 `OOA_UNSUPPORTED`，或把 ABI 1.4 的结构大小当作库的完整大小；之后的版本支持了这些功能并扩展了结构，改为要求实际输出和不小于原大小。函数表、结构和调用方式均未改动。

| 文件 | ABI 1.4 的结果 | 当前要求 |
| --- | --- | --- |
| `c_api_tests.c` | 通用点对象渲染到 7.1.4 返回 `OOA_UNSUPPORTED` | 返回 `OOA_OK`，输出 4 帧 |
| `adm_c_api_tests.c` | ADM 场景渲染到 7.1.4、9.1.6 返回 `OOA_UNSUPPORTED` | 返回 `OOA_OK`，提交 4 帧 |
| `adm_c_api_tests.c` | 更新视图的 `required_size` 等于 ABI 1.4 的 `sizeof` | 不小于它（ABI 1.5 扩展了该视图，库报告完整大小） |
| `iamf_c_api_tests.c` | 带动画的对象只有首个单元绑定到场景 | 每个单元都绑定 |
| `iamf_c_api_tests.c` | 贝塞尔元素增益的帧渲染时返回 `OOA_UNSUPPORTED` | 与其他帧一样渲染 |

## 运行

本目录是独立 CMake 工程，链接安装包中的 `OOA::ooa`。`OOA_EXPECTED_FEATURES` 给出所测库的能力（`ooa_capability_query` 的名称，或 `none`），决定运行哪些宿主：有 `adm_read` 时运行 ADM 宿主，否则以 `--disabled` 核对 ADM 入口返回 `OOA_UNSUPPORTED`；有 `iamf_decode` 时运行 IAMF 宿主。不解码 JOC 或没有场景渲染器时，播放宿主以 77 标为跳过。`player_host.c` 只检查 JOC 就创建 OAMD 渲染器，`read` 配置仅解码，因此略过这个宿主。`c_decode.c` 和 `c_render.c` 分别按 `decode` 和 `scene_render` 能力启用。

```sh
cmake -S tests/abi/1.4/clients -B /tmp/ooa-abi-1.4 -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH=/path/to/sdk -DOOA_EXPECTED_FEATURES="decode;joc;adm_read"
cmake --build /tmp/ooa-abi-1.4
ctest --test-dir /tmp/ooa-abi-1.4 --output-on-failure
```

[`tools/build_sdk.py`](../../../../docs/SDK_BUILD.md) 在每次安装后以所建配置的能力运行本工程。

## 旧二进制

[`old_binaries.py`](../../old_binaries.py) 在 Linux 上验证已经编译好的旧程序：从上述提交构建默认核心 SDK，将 CMake 包目录固定到旧 SDK，用 `ldd` 核对每个宿主从该目录加载 ABI 1.4 库，然后删除旧 SDK，只经 `LD_LIBRARY_PATH` 提供所测 SDK 的库。运行前用 `ldd` 核对每个宿主所需的 `libooa.so.0` 解析到所测 SDK，再运行 CTest。

```sh
python3 tests/abi/old_binaries.py --sdk /path/to/sdk --features decode,joc,adm_read --work /tmp/ooa-old-binaries
```

脚本需要能取得该提交（仓库中没有时从 `origin` 浅取）。Linux 完整 SDK 工作流对每个 Release 配置运行它。
