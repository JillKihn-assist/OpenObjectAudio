cmake_minimum_required(VERSION 3.20)
project(OpenObjectAudioAbiAcceptance LANGUAGES C)

# Any installed OpenObjectAudio package with an ABI 1.8 or later header.
# tools/abi_acceptance.py configures one build per SDK and runs every host on
# every library; see docs/ABI_ACCEPTANCE.md.
find_package(OpenObjectAudio CONFIG REQUIRED)

add_executable(ooa_abi_acceptance_host host.c)
set_target_properties(ooa_abi_acceptance_host PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_link_libraries(ooa_abi_acceptance_host PRIVATE OOA::ooa ${CMAKE_DL_LIBS})
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(ooa_abi_acceptance_host PRIVATE _GNU_SOURCE)
endif()
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/host-$<CONFIG>.txt"
    CONTENT "$<TARGET_FILE:ooa_abi_acceptance_host>\n$<TARGET_FILE:OOA::ooa>\n")
