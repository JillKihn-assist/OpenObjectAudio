cmake_minimum_required(VERSION 3.20)
project(OpenObjectAudio LANGUAGES CXX)

option(OOA_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

add_library(ooa STATIC
    src/bit_reader.cpp
    src/eac3_access_unit.cpp
    src/scene.cpp
    src/speaker_layout.cpp
)
target_compile_features(ooa PUBLIC cxx_std_20)
set_target_properties(ooa PROPERTIES CXX_EXTENSIONS OFF)
target_include_directories(ooa PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
)

if(OOA_ENABLE_SANITIZERS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "^(AppleClang|Clang|GNU)$")
        message(FATAL_ERROR "OOA_ENABLE_SANITIZERS requires Clang or GCC")
    endif()
    target_compile_options(ooa PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(ooa PUBLIC -fsanitize=address,undefined)
endif()

include(CTest)
if(BUILD_TESTING)
    find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)

    add_executable(ooa_access_unit_tests tests/access_unit_tests.cpp)
    target_link_libraries(ooa_access_unit_tests PRIVATE ooa)
    set_target_properties(ooa_access_unit_tests PROPERTIES CXX_EXTENSIONS OFF)
    add_test(NAME ooa.access_unit COMMAND ooa_access_unit_tests)

    add_executable(ooa_scene_geometry_tests tests/scene_geometry_tests.cpp)
    target_link_libraries(ooa_scene_geometry_tests PRIVATE ooa)
    set_target_properties(ooa_scene_geometry_tests PROPERTIES CXX_EXTENSIONS OFF)
    add_test(NAME ooa.scene_geometry COMMAND ooa_scene_geometry_tests)

    add_test(NAME ooa.corpus_manifest
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/corpus_manifest_tests.py"
    )
endif()
