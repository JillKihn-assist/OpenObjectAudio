# KISS FFT

可选 QMF 模块使用 Mark Borgerding 的 KISS FFT 131.2.0。项目的版本、提交、发行归档 URL 和 SHA-256 见本目录 pinned.json。上游以 BSD-3-Clause 发布 FFT 核心。构建工具保留原始版权声明和许可正文，安装在前缀下的 `share/licenses/kissfft/`。

从仓库根目录运行以下命令，使用本地发行归档构建双精度静态库。第二个参数是安装目录。

```sh
python3 tools/build_kissfft.py /tmp/kissfft-131.2.0.tar.gz /tmp/ooa-kissfft
```

构建需要带 `tarfile` 提取过滤器的 Python 3、CMake 和 C/C++ 工具链。构建工具校验归档，使用临时源码与构建目录，并安装上游 CMake 包。QMF 的消费方链接 `kissfft::kissfft-double`，该目标向使用其头文件的代码传递 `kiss_fft_scalar=double`。

上游发行标签是 131.2.0。该标签的 Makefile 保留了 131.1.0，CMake 据此生成的包也报告 131.1.0。源码版本通过安装前缀内的 `ooa-kissfft.json` 与本目录 `pinned.json` 中的发行归档哈希和提交核对。OpenObjectAudio 通过上游包的 `STATIC` 组件导入专用 double 目标。宿主已导入该目标时，各构建配置解析到的静态库须与指定前缀的双精度归档一致。安装记录还包含实际 CMake 配置命令、CFLAGS、CXXFLAGS、LDFLAGS 和安装文件的 SHA-256。各文件以相对于前缀的路径标识。
