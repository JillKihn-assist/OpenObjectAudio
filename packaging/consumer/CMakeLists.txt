# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20)
project(OOADistributionConsumer LANGUAGES C)

find_package(OpenObjectAudio CONFIG REQUIRED COMPONENTS io PATHS "${prefix}" NO_DEFAULT_PATH)
find_package(OOATransport CONFIG REQUIRED PATHS "${prefix}" NO_DEFAULT_PATH)
add_subdirectory("${prefix}/share/OpenObjectAudio/examples" examples)
add_executable(transport ../../tests/transport_host_tests.c)
target_compile_features(transport PRIVATE c_std_11)
target_link_libraries(transport PRIVATE OOA::transport_host)
add_executable(file_io ../../tests/io_host.c)
target_compile_features(file_io PRIVATE c_std_11)
target_link_libraries(file_io PRIVATE OOA::ooa OOA::ooa_io)
