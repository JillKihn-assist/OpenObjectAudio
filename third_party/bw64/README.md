# libbw64

OpenObjectAudio 的可选 ADM 输入层使用 EBU libbw64 读取 BW64、RF64 和 RIFF/WAVE。固定快照和补丁散列记录在 [pinned.json](pinned.json)。libbw64 按 Apache-2.0 授权，安装前缀附带上游许可证。

`bounded-reader.patch` 为 libbw64 增加有界、可定位的流读取入口。该入口按 RIFF 声明与实际流长度校验块区间，只加载 PCM 读取需要的结构、AXML 和 CHNA。它保留上游块解析和 PCM 转换逻辑，支持带完整 PCM GUID 和等宽有效位的 WAVE_FORMAT_EXTENSIBLE。输入为有符号整数 16、24 或 32 位。输出为交错 float，32 位输入按浮点精度舍入。带额外保留位的 PCM、浮点和其他编码需单独验证。上游路径读取入口继续支持保留未知块。

用 `pinned.json` 记录的源码归档构建安装前缀。配方验证归档和补丁散列，依赖 CMake 和 `patch`，构建时无需网络。

```sh
cmake -S third_party/bw64 -B build/bw64 \
  -DOOA_BW64_ARCHIVE=/path/to/libbw64-source.tar.gz \
  -DCMAKE_INSTALL_PREFIX=/path/to/bw64-prefix
cmake --install build/bw64
```

构建 ADM 组件时传入 `-DOOA_BW64_PREFIX=/path/to/bw64-prefix`。该组件使用前缀中的头文件以及可核对其散列的构建记录。

块布局和 CHNA 字段定义见 [ITU-R BS.2088-2 §§ 2–4、8–9](https://www.itu.int/rec/R-REC-BS.2088-2-202511-I/en)。
