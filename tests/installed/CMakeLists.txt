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
add_test(NAME ooa.installed_c_api_ffi
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/../c_api_ffi.py" "$<TARGET_FILE:OOA::ooa>"
)
