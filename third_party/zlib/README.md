# zlib

BW64 读取器使用 [zlib 1.4](https://zlib.net/) 解压 gzip 封装的 XML。上游作者为 Jean-loup Gailly 和 Mark Adler，源码使用 [Zlib 许可](https://zlib.net/zlib_license.html)。配方保留原始源码和许可，使用上游 CMake 的静态目标及 `z_` 符号前缀。

[pinned.json](pinned.json) 记录[上游 1.4 发布页](https://github.com/madler/zlib/releases/tag/v1.4)的源码归档与 SHA-256。也可从[上游历史归档](https://zlib.net/fossils/zlib-1.4.tar.gz) 获取相同的文件。准备好归档后，使用 CMake 3.20+ 和 C 编译器离线构建。

```sh
cmake -S third_party/zlib -B build/zlib -DCMAKE_BUILD_TYPE=Release \
  -DOOA_ZLIB_ARCHIVE=/path/to/zlib-1.4.tar.gz \
  -DCMAKE_INSTALL_PREFIX=/path/to/zlib-prefix
cmake --build build/zlib --config Release
cmake --install build/zlib --config Release
```

在使用 [libbw64](../bw64/README.md) 的构建中加入 `-DOOA_ZLIB_PREFIX=/path/to/zlib-prefix`。配置时核对 `ooa-zlib.json` 的来源记录以及静态库、`zlib.h`、生成的 `zconf.h` 和 `share/licenses/zlib/LICENSE` 的摘要。SDK 将许可安装至各自的 `licenses/zlib/` 目录，宿主只需链接相应的 OOA 共享库。
