# Homebrew 和 APT 发行

首批包采用 Core 配置，包含 `libooa`、传输库、C11 头文件、CMake 配置、Python 绑定和命令行程序 `ooa`。Core 支持 TrueHD 裸流解码、DTS-UHD XLL 和通用场景。需要 [JOC 与 TrueHD 文件渲染](FILE_IO.md)的应用应使用 [Full SDK](SDK_BUILD.md)。

下列流程在本地生成发行材料。[安装测试](../.github/workflows/distribution.yml)在临时环境中验证包和调用方。对外发行需要可访问的源码归档、独立 tap 或签名 APT 仓库。

## 命令行

```sh
ooa --version
ooa capabilities
ooa probe input.thd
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

[生成器](../packaging/homebrew/formula.py)从归档内的 CMake 工程读取版本，对归档原始字节计算 SHA-256。省略 `--url` 会生成仅供本机测试的 `file://` 地址。每次更新归档都应重新生成并验证配方。

```sh
brew install --build-from-source "$TAP_NAME/libooa"
brew test "$TAP_NAME/libooa"
brew linkage --test "$TAP_NAME/libooa"
prefix="$(brew --prefix "$TAP_NAME/libooa")"
python3 -B packaging/test_install.py "$prefix"
```

`TAP_NAME` 采用 `owner/tap` 形式。发布后用户可用 `brew install owner/tap/libooa` 安装。Python 模块位于 `$prefix/share/OpenObjectAudio/python`，传给 `ooa.Library.from_prefix` 的是 `prefix`。详见 [Homebrew tap 维护指南](https://docs.brew.sh/How-to-Create-and-Maintain-a-Tap)。申请 [homebrew/core](https://docs.brew.sh/Acceptable-Formulae) 需另行核对稳定版与依赖要求。

## Debian 和 Ubuntu

在对应发行版和架构的干净源码目录中构建。预览模板使用 `0.2.0~preview2-1`，打包前检查 [changelog](../packaging/debian/changelog) 的版本、维护者和目标发行版。

```sh
sudo apt-get install build-essential cmake debhelper dh-python python3-all dpkg-dev apt-utils gnupg gpgv
cp -R packaging/debian debian
dpkg-buildpackage -b -us -uc -j3
```

| 安装包 | 内容 |
| --- | --- |
| `libooa0` | 核心共享库 |
| `libooa-transport1` | 独立传输库 |
| `libooa-dev` | 头文件、链接名、两个 CMake 包、示例、许可与安装摘要 |
| `ooa` | 命令行程序 |
| `python3-ooa` | 系统 Python 模块，支持 `ooa.Library.from_prefix("/usr")` |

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
/usr/bin/python3 -B packaging/test_install.py /usr
```

信任范围由 [APT 的 Signed-By](https://manpages.debian.org/trixie/apt/apt-secure.8.en.html) 限定。进入 Debian 官方归档另走[新包提交流程](https://www.debian.org/doc/manuals/developers-reference/pkgs.en.html)。
