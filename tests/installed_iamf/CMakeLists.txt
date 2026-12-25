cmake_minimum_required(VERSION 3.20)
project(OpenObjectAudioIamfInstalledTests LANGUAGES CXX)
include("../sdk_version.cmake")

find_package(OpenObjectAudioIamf ${OOA_TEST_SDK_VERSION} EXACT CONFIG REQUIRED)

enable_testing()

add_executable(ooa_installed_iamf consumer.cpp)
target_link_libraries(ooa_installed_iamf PRIVATE OpenObjectAudioIamf::iamf)
# The authored IAMF stream writer comes from the source tree.
target_include_directories(ooa_installed_iamf PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/..")
set_target_properties(ooa_installed_iamf PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
add_test(NAME ooa.installed_iamf COMMAND ooa_installed_iamf)

# Windows resolves DLLs through PATH: use the installed ooa_iamf.dll in place.
if(WIN32)
    if(CMAKE_VERSION VERSION_LESS 3.22)
        message(FATAL_ERROR "the Windows consumer test needs CMake 3.22 or newer")
    endif()
    set_tests_properties(ooa.installed_iamf PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<SHELL_PATH:$<TARGET_FILE_DIR:OpenObjectAudioIamf::iamf>>")
endif()
