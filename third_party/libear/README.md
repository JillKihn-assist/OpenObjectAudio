# libear

场景渲染后端使用 EBU 的 libear 0.9.0。`pinned.json` 记录固定提交、归档 URL、SHA-256 与许可文件。Eigen 和 xsimd 采用 libear 记录的子模块提交。KISS FFT 的 C++ 实现在同一个 libear 归档中。关闭 `EAR_SIMD` 后，libear 仍通过 xsimd 头文件编译标量 dispatch 和内存分配器。Boost 1.92.0 提供 libear 公开接口所用的头文件。

准备 `pinned.json` 中列出的四个归档后，在仓库根目录运行以下命令。安装前缀使用新的本地目录。

```sh
python3 tools/build_libear.py \
  --libear-archive /tmp/libear.tar.gz \
  --eigen-archive /tmp/eigen.tar.gz \
  --xsimd-archive /tmp/xsimd.tar.gz \
  --boost-archive /tmp/boost-1.92.0-b2-nodocs.tar.xz \
  --prefix /tmp/ooa-libear
```

构建需要 Python 3.12 或更新版本、CMake 3.20 或更新版本、`patch` 和本机 C/C++ 工具链。脚本离线校验输入，构建 Release 静态库，启用 `EIGEN_MPL2_ONLY`，并关闭上游示例、单元测试和 SIMD 专用内核。安装包含 libear 公开头文件、Boost 头文件、上游 CMake 包与 `share/licenses/` 下的许可文本。归档、源码与安装目录存放在 Git 工作树之外。

本地补丁 `polar-extent-coverage.patch` 处理扬声器布局未覆盖的声像定位方向。libear 在初始化预计算及对象增益计算中检查 panner 的返回值，并以 `ear::invalid_argument` 报告缺少覆盖。补丁的 `patch_sha256` 写入 `ooa-libear.json`，上游版本号和许可文本沿用固定归档。

`ooa-libear.json` 记录归档与子模块身份、实际 CMake 选项、配置缓存的 SHA-256，以及每个已安装文件的 SHA-256。安装文件路径相对于前缀，便于迁移后校验。版本头文件采用 libear 提交的 UTC 时间，Apple 静态归档采用确定性时间戳。需要 ASan 和 UBSan 时，可为库及消费方设置 `CXXFLAGS='-g -fsanitize=address,undefined -fno-omit-frame-pointer'` 并使用独立的安装前缀。消费方的链接命令也需要 `-fsanitize=address,undefined`。

静态库包含由 `resources/Design_5200_100_random.dat` 生成的球面采样点集。安装保留上游来源说明 `share/licenses/libear/resources/README.md`，`ooa-libear.json` 记录点集作者、发布页和源文件的 SHA-256。该点集的独立再分发条款尚待确认。[原作者发布页](https://www-user.tu-chemnitz.de/~potts/workgroup/graef/quadrature/index.php.en)

上游包导出 `ear` 静态目标。通过该包集成时，使用同一前缀内的 Boost 头文件。在独立消费工程中可采用以下配置，其中 `LIBEAR_PREFIX` 指向安装前缀。

```cmake
if(POLICY CMP0167)
  cmake_policy(SET CMP0167 OLD)
endif()
set(Boost_NO_BOOST_CMAKE ON)
set(Boost_NO_SYSTEM_PATHS ON)
set(Boost_INCLUDE_DIR "${LIBEAR_PREFIX}/include")
set(ear_USE_STATIC_LIBS ON)
find_package(ear 0.9.0 EXACT CONFIG REQUIRED
    PATHS "${LIBEAR_PREFIX}/lib/cmake/ear" NO_DEFAULT_PATH)
target_link_libraries(consumer PRIVATE ear)
```

`ear` 传递 Boost 头文件和平台动态加载库。Eigen、xsimd 与内嵌 KISS FFT 属于库构建输入。宿主已创建 `Boost::boost` 或 `ear` 时，需检查目标解析到的归档和头文件是否属于同一前缀。上游 CMake 包提供 0.9.0 版本，固定提交身份由安装记录确认。
