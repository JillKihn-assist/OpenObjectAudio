# Homebrew 和 APT 发行

Homebrew 和 APT 默认使用 [Full 配置](SDK_BUILD.md)，提供解码、空间与双耳渲染、IAMF/OAR、ADM、[文件接口](FILE_IO.md)、传输库、C11 头文件、CMake 配置、Python 绑定和命令行程序 `ooa`。可选实验解码器和需本地授权表的扩展按[支持矩阵](SUPPORT.md)单独启用。

两个配方都调用 `tools/build_sdk.py prepare`，从已校验的源码生成 CMake 初始缓存。文件组件和 CLI 共用原生 MOV、MP4 与 Matroska 读取器。构建机需提供 Poppler。材料准备阶段仅在缺少[固定摘要的 DTS 测量表](SDK_BUILD.md#adpcm高频-vq-和-xll-低频参考)时调用外部 `ffmpeg`。两个配方均无需 FFmpeg 源码或运行库。对外分发前应核对[第三方组件与标准表的分发条件](SDK_BUILD.md)并准备对应源码材料。

下列流程在本地生成发行材料。[安装测试](../.github/workflows/distribution.yml)在临时环境中验证包和调用方。对外发行需要可访问的源码归档、独立 tap 或签名 APT 仓库。

## 命令行

```sh
ooa --version
ooa capabilities
ooa probe input.thd
ooa render tests/c_api_room.ec3 --target 7.1.4 --output room.wav
ooa truehd decode --presentation 2 input.thd audio.s24le
ooa streams inspect dts input.dts
ooa pack eac3 input.ec3 room.iec
ooa hdmi --inspect room.iec
```

安装目录只提供 `bin/ooa`。文件级操作使用 `ooa inspect`、`ooa decode`、`ooa render` 等命令，具体能力取决于构建配置。码流级操作使用 `ooa streams inspect` 或 `ooa streams decode`。运行 `ooa --help` 查看当前命令，`ooa capabilities` 查询加载库的能力。源码树保留供测试脚本调用的独立工具。

## macOS

在仓库根目录准备同一版本的源码和配方。将 `ARCHIVE` 设为下载的发布归档，`SOURCE_URL` 设为该文件的 HTTPS 地址，`TAP` 设为独立 tap 检出目录。

```sh
mkdir -p "$TAP/Formula"
python3 packaging/homebrew/formula.py "$ARCHIVE" --url "$SOURCE_URL" > "$TAP/Formula/libooa.rb"
```

[生成器](../packaging/homebrew/formula.py)从归档内的 CMake 工程读取版本，对归档原始字节计算 SHA-256。省略 `--url` 会生成仅供本机测试的 `file://` 地址。资源列表来自同一版本的 `tools/build_sdk.py materials`。默认配方将 `ffmpeg` 列作生成 DTS 测量表的构建依赖。本地测试时省略 `--url`，传入 `--materials DIR` 使用含测量表的完整材料目录，即可省去该依赖。每次更新归档都应重新生成并验证配方。

```sh
brew install --build-from-source "$TAP_NAME/libooa"
brew test "$TAP_NAME/libooa"
brew linkage --test "$TAP_NAME/libooa"
prefix="$(brew --prefix "$TAP_NAME/libooa")"
python3 -B packaging/test_install.py "$prefix"
```

`TAP_NAME` 采用 `owner/tap` 形式。发布后用户可用 `brew install owner/tap/libooa` 安装。Python 模块位于 `$prefix/share/OpenObjectAudio/python`，传给 `ooa.Library.from_prefix` 的是 `prefix`。详见 [Homebrew tap 维护指南](https://docs.brew.sh/How-to-Create-and-Maintain-a-Tap)。申请 [homebrew/core](https://docs.brew.sh/Acceptable-Formulae) 需另行核对稳定版与依赖要求。

## Debian 和 Ubuntu

构建机需要 CMake 3.28+ 和 Python 3.12+。在对应发行版和架构的干净源码目录中构建。下列命令按首次生成 DTS 测量表准备工具。复用校验合格的测量表时可省去 `ffmpeg`。预览模板使用 `0.2.0~preview3-1`，打包前检查 [changelog](../packaging/debian/changelog) 的版本、维护者和目标发行版。

```sh
sudo apt-get install build-essential cmake debhelper dh-python python3-all dpkg-dev apt-utils gnupg gpgv curl git patch poppler-utils ffmpeg
export OOA_MATERIALS="$PWD/../ooa-materials"
export OOA_CACHE="$PWD/../ooa-cache"
bash packaging/fetch_materials.sh "$OOA_MATERIALS"
cp -R packaging/debian debian
dpkg-buildpackage -b -us -uc -j3
```

| 安装包 | 内容 |
| --- | --- |
| `libooa0` | Full 解码与渲染共享库 |
| `libooa-io0` | 文件探测、分块读取、定位与 WAVE 导出 |
| `libooa-transport1` | 独立传输库 |
| `libooa-dev` | 头文件、链接名、OpenObjectAudio（含 io 组件）与 OOATransport 的 CMake 配置、示例、许可与安装摘要 |
| `ooa` | 命令行程序 |
| `python3-ooa` | 系统 Python 模块，支持 `ooa.Library.from_prefix("/usr")` |

Debian 包提供 Full 的 C 接口。实验性 OpenObjectAudioAdm 和 OpenObjectAudioIamf C++ SDK 随完整源码安装，Homebrew 配方也保留这两个组件。

构建机可提前准备 `OOA_MATERIALS` 并从复制源码的步骤开始离线打包。CMake 消费方使用 `find_package(OpenObjectAudio CONFIG REQUIRED COMPONENTS io)` 和 `OOA::ooa_io`。仅运行 Python 程序时安装 `python3-ooa` 即可。

已有 preview1 安装可通过 `apt install ooa` 替换旧命令包。传输库沿用 `libooa_transport_host.so.1` 和 `OOA::transport_host`，现有二进制和 CMake 消费方可继续使用。

在只包含同一版本构建结果的目录中选取二进制包。以下命令在源码目录执行，`FPR` 是签名密钥的完整指纹，`SUITE` 为发行版代号，如 `trixie`。将签名密钥留在本机密钥环或专用签名环境中。

```sh
python3 tools/apt_repo.py --suite "$SUITE" --key "$FPR" --output ../ooa-apt ../*.deb
```

[仓库生成器](../tools/apt_repo.py)生成独立目录，含 `pool`、按架构区分的 Packages 索引、Release、InRelease、Release.gpg 和归档公钥。它会校验两种签名。每次构建选用新的输出目录，发布时保留旧客户端仍在引用的包文件。

客户端从可信渠道核对公钥指纹后，将公钥安装为 `/etc/apt/keyrings/ooa-archive-keyring.gpg`，权限 0644。将以下示例的主机和套件换成实际发布值，写入 `/etc/apt/sources.list.d/openobjectaudio.sources`。

```text
Types: deb
URIs: https://packages.example.org/ooa
Suites: trixie
Components: main
Signed-By: /etc/apt/keyrings/ooa-archive-keyring.gpg
```

```sh
sudo apt-get update
sudo apt-get install ooa libooa-dev
/usr/bin/python3 -B packaging/debian/test_install.py /usr
/usr/bin/python3 -B packaging/test_install.py /usr
```

信任范围由 [APT 的 Signed-By](https://manpages.debian.org/trixie/apt/apt-secure.8.en.html) 限定。进入 Debian 官方归档另走[新包提交流程](https://www.debian.org/doc/manuals/developers-reference/pkgs.en.html)。
