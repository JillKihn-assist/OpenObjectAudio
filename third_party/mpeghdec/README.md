# MPEG-H 解码依赖（准入评估）

可选的 MPEG-H 准入适配器使用 Fraunhofer [mpeghdec](https://github.com/Fraunhofer-IIS/mpeghdec) r4.0.1 的解码器与 UI manager 静态库，以及 mpeghdec 自身 CMake 为示例程序声明的 [mmtisobmff](https://github.com/Fraunhofer-IIS/mmtisobmff) r1.0.4（读取 MP4 中的 `mhm1`/`mha1` 轨）与其工具库 [ilo](https://github.com/Fraunhofer-IIS/ilo) r2.0.2。三者都以固定提交的 `git archive` 普通 tar 提供，未作修改。版本、提交、散列与许可见 [pinned.json](pinned.json)，接口评估与首个 profile 见 [MPEG-H 格式范围](../../docs/formats/mpegh.md)。

```sh
for spec in mpeghdec:r4.0.1:4448b69738da2fa5f2f2f2b0ce29eea32509e046 \
            ilo:r2.0.2:b8cb3ebf73789fc67278ccb15dde20632f1c2e05 \
            mmtisobmff:r1.0.4:e2969132bef16ac68d0fd974ee2324d8e209a5bd; do
  IFS=: read -r name tag commit <<< "$spec"
  git init -q "$name" && git -C "$name" fetch -q --depth 1 https://github.com/Fraunhofer-IIS/$name.git "$commit"
  git -C "$name" -c core.autocrlf=false -c core.eol=lf archive --format=tar --prefix="$name-$tag/" "$commit" > "$name-$tag.tar"
done
sha256sum mpeghdec-r4.0.1.tar ilo-r2.0.2.tar mmtisobmff-r1.0.4.tar  # 与 pinned.json 的 archive_sha256 对照
```

## 许可

三个项目都使用 *Software License for The Fraunhofer FDK MPEG-H Software*（`LICENSE.txt`，SPDX 中记为 `LicenseRef-Fraunhofer-FDK-MPEG-H`）。要点：

- 只授予著作权许可。源码或二进制再分发都须附带完整许可文本；以二进制形式提供时，须向接收方免费提供完整源码（含修改）；
- 修改后的版本须带有注明日期的修改说明，并改称 *Third-Party Modified Version of the Fraunhofer FDK MPEG-H Software*；
- 不得收取著作权许可费，不得未经书面许可以 Fraunhofer 的名称为衍生产品背书或推广；
- **不授予任何专利许可**，并写明软件只能用于已由相应专利许可授权的用途（第 3 节）。商用产品与服务所需的专利许可由专利持有方或 Via LA 提供。

本仓库不评估、也不代为取得专利许可；启用这一可选组件（包括在 CI 中运行准入测试）是否在已授权的用途之内，由维护者与使用者自行判断。因此本库只在准入评估中使用这份依赖：它不进入 `libooa`、SDK 安装包、C ABI 或 `tools/build_sdk.py` 的任何配置，默认构建不含它。本配方不修改源码；如以后需要补丁，须同时满足上述改名与修改说明的要求。

## 构建

mpeghdec 的顶层 CMake 以 `FetchContent` 从 Git 声明 ilo 与 mmtisobmff（只供示例程序使用），mmtisobmff 自身又从 Git 声明 ilo。本配方先用本地固定归档声明这两个名称（先声明者生效），关闭 mpeghdec 与 mmtisobmff 的示例程序和文档，因此构建不访问网络。mpeghdec 的符号前缀头（避免与 libfdk-aac 同进程静态链接时的符号冲突）按其默认设置启用。需要 CMake 3.24+ 与 C++ 编译器：

```sh
cmake -S third_party/mpeghdec -B build/mpeghdec-deps -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/path/to/mpeghdec-prefix \
  -DMPEGHDEC_ARCHIVE=/path/to/mpeghdec-r4.0.1.tar \
  -DILO_ARCHIVE=/path/to/ilo-r2.0.2.tar -DMMTISOBMFF_ARCHIVE=/path/to/mmtisobmff-r1.0.4.tar
cmake --build build/mpeghdec-deps --parallel 2
cmake --install build/mpeghdec-deps
```

前缀包含 `lib/` 下的 `mpeghdec`、`mmtisobmff`、`ilo` 静态库，`include/mpeghdec/`、`include/mmtisobmff/`、`include/ilo/` 的公开头文件，`share/licenses/{mpeghdec,mmtisobmff,ilo}/LICENSE.txt`，`share/ooa-mpeghdec/pinned.json`，以及收据 `ooa-mpeghdec.json`（固定记录、链接顺序和每个库与头文件的 SHA-256）。主 CMake 以 `-DOOA_MPEGHDEC_PREFIX=/path/to/mpeghdec-prefix` 启用适配器，配置时核对前缀中的固定记录与仓库一致、收据列出的每个文件散列不变，见 [cmake/OOAMpegh.cmake](../../cmake/OOAMpegh.cmake)。

[MPEG-H 工作流](../../.github/workflows/mpegh-linux.yml)的 sanitize 任务以 Debug 构建本配方，只给 mpeghdec、mmtisobmff 与 ilo 加 ASan（`CFLAGS`/`CXXFLAGS` 为 `-fsanitize=address -fno-omit-frame-pointer`），OOA 的适配器与测试同时用 ASan 和 UBSan。mpeghdec 的定点运算对负数左移（C++20 之前为未定义行为），UBSan 在 `mpeghdecoder_init` 的限幅器初始化（`libFDK/include/fixmadd.h`）即报告；固定的上游源码不打补丁，因此依赖不启用 UBSan。
