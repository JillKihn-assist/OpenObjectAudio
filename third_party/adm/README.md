# ADM 文档解析依赖

私有组件 `ooa_adm_document` 使用 Expat 2.11.0 解析 AXML，使用 libadm 0.14.0 建立定义图和读取内嵌 common definitions。版本、来源、归档散列及补丁散列见 [pinned.json](pinned.json)。

依赖配方需要 CMake 3.24+、Git 和 C/C++ 编译器。在新的构建目录中使用固定的本地归档。Boost 头文件与许可来自按本库 libear 配方生成的 1.92.0 前缀。

```sh
cmake -S third_party/adm -B build/adm-deps \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/path/to/adm-prefix \
  -DADM_ARCHIVE=/path/to/libadm.tar.gz -DEXPAT_ARCHIVE=/path/to/expat-2.11.0.tar.bz2 \
  -DBOOST_PREFIX=/path/to/libear-prefix
cmake --build build/adm-deps --parallel
cmake --install build/adm-deps
cmake -S . -B build/adm -DOOA_ADM_PREFIX=/path/to/adm-prefix
cmake --build build/adm --target ooa_adm_xml_tests
ctest --test-dir build/adm -R '^ooa.adm_xml$' --output-on-failure
```

Expat 按展开名称读取 XML。可用入口包括裸 audioFormatExtended、ebuCoreMain/coreMetadata/format/audioFormatExtended、ituADM/audioFormatExtended 及 ituADM/coreMetadata/format/audioFormatExtended。EBUCore 路径接受无命名空间、2014 至 2017 年及无年份 EBUCore URI。ituADM 路径接受无命名空间与 urn:metadata-schema:adm。同一路径的标准元素使用同一 URI。显式 ADM 版本接受 ITU-R_BS.2076-0 至 -3，缺省版本按第 0 版解释。时间字段使用源文档精确有理数。长分数时间要求配对的分子、分母位数，十进制秒至少五位。解析器单独报告 DTD、未知入口或版本、格式错误及资源预算。

libadm 的私有补丁从已定位的 audioFormatExtended 节点进入既有 typed 元素与引用解析。RapidXML arena 为 SAX 节点和合成属性提供文档局部来源查询。补丁还处理数值完整词法、单值元素重复、dB 静音和 highPass 大小写。写出时，浮点值、插值长度与分数时间使用固定区域格式，样本数按采样率位数补零，RapidXML 以字符引用保留属性中的制表符和换行符。带补丁的静态库与 RapidXML 头须配套使用。此组件的构建目标和头文件仅供库内使用。

libadm 源码使用 Apache-2.0，内嵌 common definitions 来自同一固定归档的 resources/common_definitions.xml。RapidXML 1.13 沿用随包 BSL-1.0 或 MIT 许可，Expat 使用 MIT，Boost 按 BSL-1.0 及逐文件声明使用。安装前缀的 share/licenses 保留各自的许可文本，share/ooa-adm 保存来源和实际使用的补丁。
