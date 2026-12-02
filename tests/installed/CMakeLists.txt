cmake_minimum_required(VERSION 3.20)
project(OpenObjectAudioInstalledTests LANGUAGES C)

find_package(OpenObjectAudio 0.2.0 EXACT CONFIG REQUIRED)
find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)

enable_testing()

add_executable(ooa_installed_c_api_tests ../c_api_tests.c)
set_target_properties(ooa_installed_c_api_tests PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)
target_link_libraries(ooa_installed_c_api_tests PRIVATE OOA::ooa)
if(UNIX)
    target_link_libraries(ooa_installed_c_api_tests PRIVATE m)
endif()

add_test(NAME ooa.installed_c_api
    COMMAND ooa_installed_c_api_tests "${CMAKE_CURRENT_SOURCE_DIR}/../c_api_mono.ac3"
        "${CMAKE_CURRENT_SOURCE_DIR}/../c_api_room.ec3"
)
# The same tests built against the ABI 1.1 header, as an existing host was.
add_executable(ooa_installed_c_api_abi_1_1_tests ../c_api_tests.c)
set_target_properties(ooa_installed_c_api_abi_1_1_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_include_directories(ooa_installed_c_api_abi_1_1_tests BEFORE PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../abi/1.1")
target_link_libraries(ooa_installed_c_api_abi_1_1_tests PRIVATE OOA::ooa)
if(UNIX)
    target_link_libraries(ooa_installed_c_api_abi_1_1_tests PRIVATE m)
endif()
add_test(NAME ooa.installed_c_api_abi_1_1
    COMMAND ooa_installed_c_api_abi_1_1_tests "${CMAKE_CURRENT_SOURCE_DIR}/../c_api_mono.ac3"
        "${CMAKE_CURRENT_SOURCE_DIR}/../c_api_room.ec3"
)
add_test(NAME ooa.installed_c_api_ffi
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/../c_api_ffi.py" "$<TARGET_FILE:OOA::ooa>"
)

# The installed Python package with the installed library and, when present, CLI.
set(OOA_TEST_FIXTURE "" CACHE FILEPATH "Optional build-tree ooa_cli_fixture that generates multi-programme inputs")
set(ooa_python_args --library "$<TARGET_FILE:OOA::ooa>" --python-dir "${OpenObjectAudio_PYTHON_DIR}")
if(OOA_TEST_FIXTURE)
    list(APPEND ooa_python_args --fixture "${OOA_TEST_FIXTURE}")
endif()
add_test(NAME ooa.installed_python
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/../python_wrapper_tests.py" ${ooa_python_args}
)

# Windows resolves DLLs through PATH. Every test uses the installed ooa.dll in
# place, wherever the SDK directory has been moved.
if(WIN32)
    if(CMAKE_VERSION VERSION_LESS 3.22)
        message(FATAL_ERROR "the Windows consumer tests need CMake 3.22 or newer")
    endif()
    set_tests_properties(ooa.installed_c_api ooa.installed_c_api_abi_1_1 ooa.installed_c_api_ffi ooa.installed_python
        PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<SHELL_PATH:$<TARGET_FILE_DIR:OOA::ooa>>")
endif()
