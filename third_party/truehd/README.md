# TrueHD 解码依赖

可选的 TrueHD 适配器（`-DOOA_TRUEHD=ON`，默认关闭）使用 Rust crate [truehd 0.9.0](https://crates.io/crates/truehd/0.9.0)。它来自 [truehdd](https://github.com/truehdd/truehdd) 仓库的 `truehd/` 子目录，发布提交 `e004cb7965c6d8ac79a3a59484650f8f789291d9`（crates.io 包的 `src/` 与该提交的 `truehd/src` 逐文件相同），许可 Apache-2.0，NOTICE 为 “Copyright 2025-2026 Rainbaby”。crate 作者把它定位为研究与开发用途的实验性实现，不面向生产或消费级回放。Dolby TrueHD 与 Dolby Atmos 是 Dolby Laboratories 的技术；这些开源许可不包含、也不意味着任何专利许可。格式范围与语义见 [TrueHD 对象音频](../../docs/formats/truehd.md)。

## shim

[`shim/`](shim) 是本仓库的小型 Rust 包 `ooa-truehd-shim`（Apache-2.0，不发布），以静态库形式向 C++ 适配器提供私有 C ABI（[`ooa_truehd_shim.h`](shim/ooa_truehd_shim.h)）：按所请求的 presentation 驱动 crate 的 `Extractor`、`Parser` 与 `Decoder`，交出每个 access unit 的 PCM、声道标签、major sync 声明与 OAMD payload 原始字节及 crate 的解析结果，并在每个入口捕获 panic。它不修改 crate，也不启用 crate 的可选特性（`perf`、`evo-protection`）。

CMake 以下列命令构建，目标目录在构建树内：

```sh
cargo build --locked --release --manifest-path third_party/truehd/shim/Cargo.toml --target-dir <build>/truehd-cargo
```

`--locked` 要求 [`shim/Cargo.lock`](shim/Cargo.lock) 不变；Cargo 从 crates.io 下载每个包时核对锁文件中的 SHA-256。配置时 CMake 另核对锁文件与 [pinned.json](pinned.json) 记录的版本和 SHA-256 一致，且锁文件没有未记录的包。`OOA_TRUEHD_CARGO_OFFLINE=ON` 时只用 Cargo 本地缓存（`--offline`）。需要 Rust 1.88 或更新版本（truehd 与 oamd 声明的最低版本）；CI 用 1.88.0。

## 依赖闭包与许可

以下为锁文件中的全部 crates.io 包（`cargo build` 的完整闭包，不含开发依赖）。“链接”指进入静态库；“构建”指只在编译期运行的过程宏及其依赖，不进入产物。

| 包 | 版本 | 许可 | 用途 |
| --- | --- | --- | --- |
| truehd | 0.9.0 | Apache-2.0 | 链接 |
| oamd | 0.1.3 | Apache-2.0 | 链接 |
| anyhow | 1.0.105 | MIT OR Apache-2.0 | 链接 |
| bitstream-io | 4.10.0 | MIT OR Apache-2.0 | 链接 |
| log | 0.4.35 | MIT OR Apache-2.0 | 链接 |
| memchr | 2.8.4 | Unlicense OR MIT | 链接 |
| no_std_io2 | 0.9.4 | Apache-2.0 OR MIT | 链接 |
| thiserror | 2.0.21 | MIT OR Apache-2.0 | 链接 |
| thiserror-impl | 2.0.21 | MIT OR Apache-2.0 | 构建 |
| proc-macro2 | 1.0.107 | MIT OR Apache-2.0 | 构建 |
| quote | 1.0.47 | MIT OR Apache-2.0 | 构建 |
| syn | 3.0.10 | MIT OR Apache-2.0 | 构建 |
| unicode-ident | 1.0.27 | (MIT OR Apache-2.0) AND Unicode-3.0 | 构建 |

全部许可都允许与 Apache-2.0 的本库一同再分发；可选择 Apache-2.0 的包按 Apache-2.0，`memchr` 按 MIT。truehd 与 oamd 的 Apache-2.0 要求随二进制保留其 LICENSE 与 NOTICE（两者都在 crate 包内）。适配器目前不安装、不进入 SDK，再分发其二进制的一方需随附上述许可与 NOTICE。

## 测试素材

适配器测试使用 truehdd 仓库在同一提交的 `truehd/tests/assets/` 中三份 Atmos 编码器输出片段。CI 在测试时从 `raw.githubusercontent.com` 下载并按 [tests/corpus/truehd-fixtures.json](../../tests/corpus/truehd-fixtures.json) 核对 SHA-256，本仓库不保存。仓库以 Apache-2.0 发布，文件没有单独条款，但 `truehd/Cargo.toml` 说明测试所需码流“不可分发”并把它们排除在发布的 crate 之外，清单因此把再分发状态记为 `unknown`。
