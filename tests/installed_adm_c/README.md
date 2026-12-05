# ADM C 接口安装验收

本工程以 C11 编译 [ADM 功能测试](../adm_c_api_tests.c)和[宿主示例](../../examples/c_adm_player.c)，通过 `find_package(OpenObjectAudio)` 获取安装的 `ooa/ooa.h` 和共享库 `OOA::ooa`。功能测试覆盖节目、轨道绑定、读取、跳转、帧生命周期和渲染。宿主示例选择自写 BW64 素材中的第二个节目，并将其渲染为 5.1.2 PCM。

先用[素材生成器](../adm_c_api_fixture.cpp)写出输入文件，再由纯 C 工程从迁移后的安装目录构建与运行测试。

```sh
/path/to/ooa-build/ooa_adm_c_api_fixture /tmp/ooa-adm-fixtures
cmake -S tests/installed_adm_c -B /tmp/ooa-adm-c-consumer \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH="/path/to/relocated SDK" \
  -DOOA_ADM_C_FIXTURE_DIR=/tmp/ooa-adm-fixtures
cmake --build /tmp/ooa-adm-c-consumer --config Release
ctest --test-dir /tmp/ooa-adm-c-consumer -C Release --output-on-failure
```

SDK 需启用 ADM 读取。仅启用读取时，CTest 仍验收读取接口并跳过播放示例。消费端独立使用素材文件和已安装 SDK，C++ 编译器用于前面的素材生成阶段。Windows 上 CTest 将 SDK 的 DLL 目录加入 `PATH`，需要 CMake 3.22 或更高版本。
