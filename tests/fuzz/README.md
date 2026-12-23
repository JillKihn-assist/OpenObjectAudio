# 解析 fuzz 目标

每个目标对应一个处理不可信字节的解析入口，输入布局写在各文件开头的注释里。

| 目标 | 入口 | 输入 |
| --- | --- | --- |
| `access_unit` | `Eac3SyncframeReader`、`Eac3StreamFramer`、`inspect_eac3_access_unit` | 首字节定增量组帧的分块大小，其余为码流 |
| `emdf` | `parse_emdf` | 记录序列；每条记录是一个位范围，按 EMDF 容器链解析 |
| `oamd` | `OamdDecoder` | 记录序列，同一个解码器依次解码；记录首字节 bit 6 先 reset |
| `joc` | `JocDecoder`、`JocReconstructor` | 同上；配置了 ETSI 表时使用 TS 103 420 Annex A 码本 |
| `iamf_obu` | `frame_obu`、`describe_iamf`、`presentation_precheck` 与描述符 OBU 解析 | 首字节按 0 到 255 的比例选取从空前缀到完整 IA 序列的截断点 |
| `iamf_mp4` | `read_iamf_mp4`、`iamf_mp4_run_start`、`iamf_mp4_preroll_start` | 首字节非零时让第几次读取失败，其余为文件 |
| `truehd_segments` | `TruehdSegmentFeed` 的初始化段、媒体段、取数票据与按序交付 | 首条记录为初始化段；其后每条首字节选择调用（低 3 位）和在途票据（高 5 位），其余为媒体段或要删除的段号 |
| `adm_bw64` | `AdmReader::open` 之后的元数据、读取与 seek | 文件字节，最后一字节定每次读取的帧数 |
| `adm_axml` | 同上，容器由目标包装 | 32 位小端 CHNA 长度、CHNA 内容、AXML 文本 |

ADM 两个目标需要 `OOA_ADM_PREFIX` 与 `OOA_BW64_PREFIX`。

## 重放

任何开启测试的构建都会编译这些目标，并链接 `replay_main.cpp`：

```sh
cmake -S . -B build -DOOA_ENABLE_SANITIZERS=ON
cmake --build build
ctest --test-dir build -R '^ooa\.fuzz\.'
```

`ooa.fuzz.seeds` 把种子写到构建目录的 `fuzz-seeds/<目标>/`，其后每个 `ooa.fuzz.<目标>` 运行这些种子和 `regressions/<目标>/` 中的文件。用 `build/ooa_fuzz_oamd 文件或目录…` 可单独重放样本。每个指定的目录都须含有可读的样本文件，目录扫描会跳过点文件和 Markdown 说明。无参数运行时只检查空输入。

## 覆盖引导运行

需要 Clang 及其 libFuzzer 运行库：

```sh
cmake -S . -B build-fuzz -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DOOA_ENABLE_SANITIZERS=ON -DOOA_BUILD_FUZZERS=ON
cmake --build build-fuzz
ctest --test-dir build-fuzz -R '^ooa\.fuzz\.'
mkdir -p corpus/oamd
build-fuzz/ooa_fuzz_oamd -max_total_time=300 corpus/oamd build-fuzz/fuzz-seeds/oamd
```

ADM 目标可加 `-dict=tests/fuzz/adm.dict`。仓库的 [fuzz 工作流](../../.github/workflows/fuzz.yml)只能手动触发，每个目标运行 60 至 800 秒。9 个目标串行运行最多占 120 分钟，另预留 60 分钟用于构建和语料处理。语料保存在 Actions 缓存中。

## 发现问题之后

工作流日志给出最小化后的输入（base64）。解码后放进 `regressions/<目标>/`，文件名说明问题，例如 `regressions/oamd/element-length-overflow`，与修复放在同一个提交。CTest 此后在每个构建中重放它。
