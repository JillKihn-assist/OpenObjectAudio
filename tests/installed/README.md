# 安装后的 SDK 消费测试

此工程使用 CMake 3.20 及以上版本、C11 编译器和 Python 3.9 及以上版本。C 程序通过 `find_package(OpenObjectAudio 0.2.0 EXACT CONFIG REQUIRED)` 链接安装包中的 `OOA::ooa`，ctypes 直接加载该目标指向的共享库。测试源码和自制音频素材来自仓库 `tests/`。测试全程无声运行。

在仓库根目录构建并安装默认 SDK，再迁移前缀以验证安装包的可迁移性。以下命令使用新建临时目录。

```sh
ooa_test_dir=$(mktemp -d)
cmake -S . -B "$ooa_test_dir/build" -DCMAKE_BUILD_TYPE=Release
cmake --build "$ooa_test_dir/build" --parallel 2
cmake --install "$ooa_test_dir/build" --prefix "$ooa_test_dir/staging"
mv "$ooa_test_dir/staging" "$ooa_test_dir/relocated SDK"

cmake -S tests/installed -B "$ooa_test_dir/consumer" \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$ooa_test_dir/relocated SDK"
cmake --build "$ooa_test_dir/consumer"
ctest --test-dir "$ooa_test_dir/consumer" --output-on-failure
```

也可用同一测试工程验证已安装的完整 SDK。为每个前缀使用独立的消费端构建目录。

```sh
cmake -S tests/installed -B "$ooa_test_dir/consumer-full" \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=/path/to/full-sdk
cmake --build "$ooa_test_dir/consumer-full"
ctest --test-dir "$ooa_test_dir/consumer-full" --output-on-failure
```

默认 SDK 覆盖 ABI 版本协商、结构体容量、场景帧生命周期和后端不可用时的状态。完整 SDK 还会运行其已启用的解码与渲染分支，验证实际 PCM。基础 CI 使用默认 SDK 并同时运行核心测试。
