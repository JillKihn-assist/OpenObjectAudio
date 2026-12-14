# libbw64

OpenObjectAudio 的可选 ADM 组件使用 EBU libbw64 读取 BW64、RF64 和 RIFF/WAVE，并写出带 CHNA、AXML 的整数 PCM。固定快照和补丁散列记录在 [pinned.json](pinned.json)。libbw64 按 Apache-2.0 授权，安装前缀附带上游许可证。

`bounded-reader.patch` 为 libbw64 增加有界、可定位的流读取入口。该入口按 RIFF 声明与实际流长度校验块区间，只加载 PCM 读取需要的结构、AXML 和 CHNA。它保留上游块解析，支持带完整 KSDATAFORMAT GUID 的 WAVE_FORMAT_EXTENSIBLE。输入为有符号整数 16、24 或 32 位、偏移二进制 8 位，整数的有效位可少于字宽（低位填充位读取时清零），以及 IEEE float 32 或 64 位（有效位须等于字宽）。输出为交错 float，32 位整数与 64 位浮点按浮点精度舍入，浮点样本不削波。补丁的第二段（追加在文件末尾、作用于第一段的结果）加入了 8 位、非满字有效位与浮点。上游路径读取入口继续支持保留未知块。补丁末尾的写出器使用原生 `std::filesystem::path` 创建输出流，Windows 文件名全程保留宽字符。

用 `pinned.json` 记录的源码归档构建安装前缀。配方验证归档和补丁散列，依赖 CMake 和 `patch`，构建时无需网络。

```sh
cmake -S third_party/bw64 -B build/bw64 \
  -DOOA_BW64_ARCHIVE=/path/to/libbw64-source.tar.gz \
  -DCMAKE_INSTALL_PREFIX=/path/to/bw64-prefix
cmake --install build/bw64
```

构建 ADM 组件时传入 `-DOOA_BW64_PREFIX=/path/to/bw64-prefix`。该组件使用前缀中的头文件以及可核对其散列的构建记录。

块布局和 CHNA 字段定义见 [ITU-R BS.2088-2 §§ 2–4、8–9](https://www.itu.int/rec/R-REC-BS.2088-2-202511-I/en)。
