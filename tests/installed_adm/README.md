# ADM C++ SDK 安装验证

实验性 ADM/BW64 套件通过 `OpenObjectAudioAdm::adm` 提供 Reader、Writer、S-ADM 离线接收器和帧读取器、SceneFrame、布局与 EarRenderer。宿主使用与共享库匹配的目标架构、C++ 编译器、标准库以及 ABI 选项，每次更换套件时重新构建。

动态卸载前销毁 Reader 和 renderer，释放帧、元数据、AXML 别名及其派生的 `std::weak_ptr`，并清除异常对象及其 `std::exception_ptr`。持有借用视图或指针时保留其所有者，并在释放所有者或卸载共享库前结束使用。

| 构建前缀 | 可用组件 |
| --- | --- |
| 默认 | `OpenObjectAudio` C SDK |
| `OOA_BW64_PREFIX` | 私有 BW64 PCM source |
| `OOA_ADM_PREFIX` | 私有 XML、绑定与时序模块 |
| `OOA_ADM_PREFIX`、`OOA_BW64_PREFIX` | 私有 Reader 与 Writer，可在无 renderer 的构建中测试 |
| `OOA_ADM_PREFIX`、`OOA_BW64_PREFIX`、`OOA_LIBEAR_PREFIX` | 完整实验性 ADM C++ SDK |

三个前缀使用仓库的固定配方构建，分别见 [ADM/Expat](../../third_party/adm/README.md)、[BW64](../../third_party/bw64/README.md) 和 [libear](../../third_party/libear/README.md)。使用相对安装目录时可整体迁移安装前缀。安装包的 `OpenObjectAudioAdm_NOTICES_DIR` 指向依赖来源、补丁与许可。

```cmake
find_package(OpenObjectAudioAdm 0.3.0 EXACT CONFIG REQUIRED)
target_link_libraries(my_adm_client PRIVATE OpenObjectAudioAdm::adm)
```

编译和运行以下消费测试只需安装头文件、CMake 包、共享库和自写 BW64 测试素材。

```sh
cmake -S . -B /tmp/ooa-adm-build -DCMAKE_BUILD_TYPE=Release \
  -DOOA_ADM_PREFIX=/path/to/adm-prefix \
  -DOOA_BW64_PREFIX=/path/to/bw64-prefix \
  -DOOA_LIBEAR_PREFIX=/path/to/libear-prefix
cmake --build /tmp/ooa-adm-build --parallel
/tmp/ooa-adm-build/ooa_adm_reader_tests --write-fixtures /tmp/ooa-adm-fixtures
cmake --install /tmp/ooa-adm-build --prefix /tmp/ooa-adm-install --component OpenObjectAudioAdm
mv /tmp/ooa-adm-install /tmp/ooa-adm-relocated
cp -R tests/installed_adm /tmp/ooa-adm-client
cmake -S /tmp/ooa-adm-client -B /tmp/ooa-adm-client-build \
  -DCMAKE_PREFIX_PATH=/tmp/ooa-adm-relocated \
  -DOOA_ADM_FIXTURE_DIR=/tmp/ooa-adm-fixtures
cmake --build /tmp/ooa-adm-client-build --parallel
ctest --test-dir /tmp/ooa-adm-client-build --output-on-failure
```

启用 `OOA_TEST_COEXISTENCE` 可在同一进程中验证 ADM 读取、渲染和 typed XML 错误，普通 libadm 0.14.0 解析以及 C ABI 1.1 帧行为。配置时通过 `adm_DIR` 指向独立安装的普通 libadm CMake 包，通过 `OpenObjectAudio_DIR` 指向要验证的 C SDK 安装包，并提供普通 libadm 包所需的 Boost 搜索路径。
