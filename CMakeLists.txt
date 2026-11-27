cmake_minimum_required(VERSION 3.20)
project(OpenObjectAudio LANGUAGES CXX)

option(OOA_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
set(OOA_FFMPEG_PREFIX "" CACHE PATH "Prefix built by tools/build_ffmpeg_backend.py")

add_library(ooa STATIC
    src/bit_reader.cpp
    src/eac3_access_unit.cpp
    src/eac3_stream_framer.cpp
    src/emdf.cpp
    src/joc_reconstruction.cpp
    src/scene.cpp
    src/scene_frame.cpp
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
    find_package(Threads REQUIRED)

    add_executable(ooa_access_unit_tests tests/access_unit_tests.cpp)
    target_link_libraries(ooa_access_unit_tests PRIVATE ooa)
    set_target_properties(ooa_access_unit_tests PROPERTIES CXX_EXTENSIONS OFF)
    add_test(NAME ooa.access_unit COMMAND ooa_access_unit_tests)

    add_executable(ooa_stream_framer_tests tests/stream_framer_tests.cpp)
    target_link_libraries(ooa_stream_framer_tests PRIVATE ooa)
    set_target_properties(ooa_stream_framer_tests PROPERTIES CXX_EXTENSIONS OFF)
    add_test(NAME ooa.stream_framer COMMAND ooa_stream_framer_tests)

    add_executable(ooa_emdf_tests tests/emdf_tests.cpp)
    target_link_libraries(ooa_emdf_tests PRIVATE ooa)
    set_target_properties(ooa_emdf_tests PROPERTIES CXX_EXTENSIONS OFF)
    add_test(NAME ooa.emdf COMMAND ooa_emdf_tests)

    add_executable(ooa_scene_geometry_tests tests/scene_geometry_tests.cpp)
    target_link_libraries(ooa_scene_geometry_tests PRIVATE ooa)
    set_target_properties(ooa_scene_geometry_tests PROPERTIES CXX_EXTENSIONS OFF)
    add_test(NAME ooa.scene_geometry COMMAND ooa_scene_geometry_tests)

    add_executable(ooa_scene_frame_tests tests/scene_frame_tests.cpp)
    target_link_libraries(ooa_scene_frame_tests PRIVATE ooa Threads::Threads)
    set_target_properties(ooa_scene_frame_tests PROPERTIES CXX_EXTENSIONS OFF)
    add_test(NAME ooa.scene_frame COMMAND ooa_scene_frame_tests)

    add_executable(ooa_joc_reconstruction_tests tests/joc_reconstruction_tests.cpp)
    target_link_libraries(ooa_joc_reconstruction_tests PRIVATE ooa)
    set_target_properties(ooa_joc_reconstruction_tests PROPERTIES CXX_EXTENSIONS OFF)
    add_test(NAME ooa.joc_reconstruction COMMAND ooa_joc_reconstruction_tests)

    add_test(NAME ooa.corpus_manifest
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/corpus_manifest_tests.py"
    )
endif()

if(OOA_FFMPEG_PREFIX)
    include(cmake/OOAFfmpeg.cmake)
    if(BUILD_TESTING)
        add_executable(ooa_ffmpeg_observer_tests tests/ffmpeg_observer_tests.cpp)
        target_link_libraries(ooa_ffmpeg_observer_tests PRIVATE ooa ooa_ffmpeg_dependencies)
        set_target_properties(ooa_ffmpeg_observer_tests PROPERTIES CXX_EXTENSIONS OFF)
        add_test(NAME ooa.ffmpeg_observer COMMAND ooa_ffmpeg_observer_tests)
    endif()
endif()
