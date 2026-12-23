# libmysofa

[外部 HRTF](../../docs/rendering.md#外部-hrtf)用 [libmysofa](https://github.com/hoene/libmysofa) 1.3.5 的读取器从内存解析 AES69（SOFA）文件。上游作者为 Symonics GmbH 与 Christian Hoene，源码使用 [BSD-3-Clause 许可](https://github.com/hoene/libmysofa/blob/v1.3.5/LICENSE)。配方保留原始源码和许可，只编译 HDF5 读取器（`src/hdf/`）与 `reader.c`、`check.c`、`spherical.c`、`tools.c`，不含重采样、查表、插值和随包的 SOFA 文件。`config.h` 中的安装前缀写为空串，`mysofa_load(NULL)` 不会被调用，构建目录也不进入静态库。gzip 压缩的数据集通过[固定的 zlib](../zlib/README.md)解压，链接其 `z_` 前缀符号。

[pinned.json](pinned.json) 记录[上游 v1.3.5 标签](https://github.com/hoene/libmysofa/releases/tag/v1.3.5)的提交、源码归档 SHA-256 和编译的源文件。准备好归档和 zlib 前缀后离线构建：

```sh
cmake -S third_party/mysofa -B build/mysofa -DCMAKE_BUILD_TYPE=Release \
  -DOOA_MYSOFA_ARCHIVE=/path/to/libmysofa-1.3.5.tar.gz \
  -DOOA_ZLIB_PREFIX=/path/to/zlib-prefix \
  -DCMAKE_INSTALL_PREFIX=/path/to/mysofa-prefix
cmake --build build/mysofa --config Release
cmake --install build/mysofa --config Release
```

在启用 liboar/libiamf 与 libear 的构建中加入 `-DOOA_MYSOFA_PREFIX=/path/to/mysofa-prefix -DOOA_ZLIB_PREFIX=/path/to/zlib-prefix`。配置时核对 `ooa-mysofa.json` 的来源记录以及静态库、两个头文件和 `share/licenses/libmysofa/LICENSE` 的摘要。读取器只链接进 `ooa_sofa_hrtf` 静态库与其测试，不进入 `libooa` 和 SDK，`tools/build_sdk.py` 的配置暂不包含它。

不可信输入由 OOA 先限制大小（256 MiB），载入后再逐项检查维度、元素数、采样率、朝向、接收点和数值是否有限。[外部 HRTF 测试](../../tests/external_hrtf_tests.cpp)对截断和随机改写的 SOFA 文件运行读取器，用于在 sanitizer 构建中检查越界访问。
