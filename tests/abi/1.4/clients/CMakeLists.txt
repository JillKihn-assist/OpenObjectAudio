cmake_minimum_required(VERSION 3.20)
project(OpenObjectAudioAbi14Clients LANGUAGES C CXX)
include("../../../sdk_version.cmake")

# The C hosts shipped with ABI 1.4, compiled with the ABI 1.4 header and run on
# whichever libooa OOA::ooa resolves to (the current SDK, or at run time the
# library put in its place, see ../../old_binaries.py). The fixture writers are
# frozen with them, so each host reads the inputs it was written for.
find_package(OpenObjectAudio ${OOA_TEST_SDK_VERSION} EXACT CONFIG REQUIRED)

# The capabilities of the libooa that will run the hosts: names as reported by
# ooa_capability_query (tools/build_sdk.py CONFIG_FEATURES), or "none".
set(OOA_EXPECTED_FEATURES "" CACHE STRING "Capabilities of the libooa under test")
if(NOT OOA_EXPECTED_FEATURES)
    message(FATAL_ERROR "Set OOA_EXPECTED_FEATURES to the capabilities of the libooa under test, or none")
endif()

enable_testing()
set(frozen_header "${CMAKE_CURRENT_SOURCE_DIR}/..")
set(data "${CMAKE_CURRENT_SOURCE_DIR}/../../..")

function(abi_1_4_host target source)
    add_executable(${target} ${source})
    set_target_properties(${target} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
    target_include_directories(${target} BEFORE PRIVATE "${frozen_header}")
    target_link_libraries(${target} PRIVATE OOA::ooa)
    set_property(GLOBAL APPEND PROPERTY abi_client_paths "$<TARGET_FILE:${target}>")
    if(UNIX)
        target_link_libraries(${target} PRIVATE m)
    endif()
endfunction()

function(abi_1_4_writer target source)
    add_executable(${target} ${source})
    set_target_properties(${target} PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
endfunction()

abi_1_4_host(ooa_abi_1_4_c_api c_api_tests.c)
add_test(NAME ooa.abi_1_4_c_api COMMAND ooa_abi_1_4_c_api "${data}/c_api_mono.ac3" "${data}/c_api_room.ec3")
set(hosts ooa.abi_1_4_c_api)

if("decode" IN_LIST OOA_EXPECTED_FEATURES)
    abi_1_4_host(ooa_abi_1_4_c_decode c_decode.c)
    add_test(NAME ooa.abi_1_4_c_decode COMMAND ooa_abi_1_4_c_decode --chunk-size 37 "${data}/c_api_mono.ac3")
    list(APPEND hosts ooa.abi_1_4_c_decode)
endif()
if("scene_render" IN_LIST OOA_EXPECTED_FEATURES)
    abi_1_4_host(ooa_abi_1_4_c_render c_render.c)
    add_test(NAME ooa.abi_1_4_c_render COMMAND ooa_abi_1_4_c_render)
    list(APPEND hosts ooa.abi_1_4_c_render)
endif()

abi_1_4_host(ooa_abi_1_4_player_host player_host.c)
# This host checks only JOC before creating the OAMD renderer. Run it
# when the renderer is present or it can report JOC as unavailable.
if(NOT "joc" IN_LIST OOA_EXPECTED_FEATURES OR "oamd_render" IN_LIST OOA_EXPECTED_FEATURES)
    add_test(NAME ooa.abi_1_4_player_host
        COMMAND ooa_abi_1_4_player_host --seek-exact 1 --switch-exact 0 --repeat 48 "${data}/c_api_room.ec3")
    # 77: the library does not decode JOC.
    set_tests_properties(ooa.abi_1_4_player_host PROPERTIES SKIP_RETURN_CODE 77)
    list(APPEND hosts ooa.abi_1_4_player_host)
endif()

abi_1_4_host(ooa_abi_1_4_adm_c_api adm_c_api_tests.c)
set(adm_dir "${CMAKE_CURRENT_BINARY_DIR}/adm")
if("adm_read" IN_LIST OOA_EXPECTED_FEATURES)
    abi_1_4_writer(ooa_abi_1_4_adm_fixture adm_c_api_fixture.cpp)
    add_test(NAME ooa.abi_1_4_adm_fixture COMMAND ooa_abi_1_4_adm_fixture "${adm_dir}")
    set_tests_properties(ooa.abi_1_4_adm_fixture PROPERTIES FIXTURES_SETUP abi_1_4_adm)
    add_test(NAME ooa.abi_1_4_adm_c_api COMMAND ooa_abi_1_4_adm_c_api "${adm_dir}")
    abi_1_4_host(ooa_abi_1_4_c_adm_player c_adm_player.c)
    add_test(NAME ooa.abi_1_4_c_adm_player COMMAND ooa_abi_1_4_c_adm_player "${adm_dir}/programmes.wav" 5.1.2 APR_1002)
    # 77: the library has no scene renderer.
    set_tests_properties(ooa.abi_1_4_c_adm_player PROPERTIES SKIP_RETURN_CODE 77)
    set_tests_properties(ooa.abi_1_4_adm_c_api ooa.abi_1_4_c_adm_player PROPERTIES FIXTURES_REQUIRED abi_1_4_adm)
    list(APPEND hosts ooa.abi_1_4_adm_c_api ooa.abi_1_4_c_adm_player)
else()
    add_test(NAME ooa.abi_1_4_adm_c_api_disabled COMMAND ooa_abi_1_4_adm_c_api "${adm_dir}" --disabled)
    list(APPEND hosts ooa.abi_1_4_adm_c_api_disabled)
endif()

if("iamf_decode" IN_LIST OOA_EXPECTED_FEATURES)
    set(iamf_files "${CMAKE_CURRENT_BINARY_DIR}/full.iamf" "${CMAKE_CURRENT_BINARY_DIR}/seek.iamf"
        "${CMAKE_CURRENT_BINARY_DIR}/masked.iamf")
    abi_1_4_writer(ooa_abi_1_4_iamf_fixture iamf_c_api_fixture.cpp)
    add_test(NAME ooa.abi_1_4_iamf_fixture COMMAND ooa_abi_1_4_iamf_fixture ${iamf_files})
    set_tests_properties(ooa.abi_1_4_iamf_fixture PROPERTIES FIXTURES_SETUP abi_1_4_iamf)
    abi_1_4_host(ooa_abi_1_4_iamf_c_api iamf_c_api_tests.c)
    add_test(NAME ooa.abi_1_4_iamf_c_api COMMAND ooa_abi_1_4_iamf_c_api ${iamf_files})
    abi_1_4_host(ooa_abi_1_4_c_iamf_player c_iamf_player.c)
    list(GET iamf_files 0 iamf_full)
    add_test(NAME ooa.abi_1_4_c_iamf_player COMMAND ooa_abi_1_4_c_iamf_player "${iamf_full}" binaural 0)
    set_tests_properties(ooa.abi_1_4_iamf_c_api ooa.abi_1_4_c_iamf_player PROPERTIES FIXTURES_REQUIRED abi_1_4_iamf)
    list(APPEND hosts ooa.abi_1_4_iamf_c_api ooa.abi_1_4_c_iamf_player)
endif()

# Only hosts link libooa. Keep the binary provenance checks independent
# of executable names, generator directories and optional fixture writers.
get_property(paths GLOBAL PROPERTY abi_client_paths)
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/hosts-$<CONFIG>.txt" CONTENT "$<JOIN:${paths},\n>\n")

if(WIN32)
    if(CMAKE_VERSION VERSION_LESS 3.22)
        message(FATAL_ERROR "the Windows consumer tests need CMake 3.22 or newer")
    endif()
    set_tests_properties(${hosts} PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<SHELL_PATH:$<TARGET_FILE_DIR:OOA::ooa>>")
endif()
