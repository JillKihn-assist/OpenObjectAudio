# SPDX-License-Identifier: Apache-2.0
# Host tool for tools/measure_dts_vq.py, built separately from the SDK.
cmake_minimum_required(VERSION 3.20)
project(OOADtsMeasurement LANGUAGES C)

set(sources
    bitstream.c core_decoder.c dca_context.c dmix_tables.c exss_parser.c
    idct_fixed.c idct_float.c interpolator.c interpolator_fixed.c interpolator_float.c
    ta.c xll_decoder.c dca_frame.c dca_stream.c dca_waveout.c)
list(TRANSFORM sources PREPEND "${DCADEC_SOURCE}/libdcadec/")
add_executable(dcadec "${DCADEC_SOURCE}/dcadec.c" ${sources})
set_target_properties(dcadec PROPERTIES C_STANDARD 99 RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}")
if(MSVC)
    target_sources(dcadec PRIVATE "${DCADEC_SOURCE}/getopt.c")
    target_compile_definitions(dcadec PRIVATE _USE_MATH_DEFINES _CRT_SECURE_NO_WARNINGS)
elseif(UNIX)
    target_link_libraries(dcadec PRIVATE m)
endif()
