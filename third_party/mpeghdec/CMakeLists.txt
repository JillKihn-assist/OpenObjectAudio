cmake_minimum_required(VERSION 3.24)
project(ooa_mpeghdec_dependencies LANGUAGES C CXX)
include(FetchContent)

# Static, unmodified mpeghdec r4.0.1 (decoder and UI manager) with the ilo and
# mmtisobmff releases its own CMake names, for the optional OOA MPEG-H
# admission probe. Every source is a local archive pinned in pinned.json;
# nothing is downloaded. mpeghdec's demo programs are not built: they are the
# only part of its CMake that fetches ilo and mmtisobmff from Git, and this
# recipe declares both names from the pinned archives first.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(CMAKE_INSTALL_LIBDIR lib CACHE PATH "" FORCE)
set(CMAKE_INSTALL_INCLUDEDIR include CACHE PATH "" FORCE)
set(MPEGHDEC_ARCHIVE "" CACHE FILEPATH "Local pinned mpeghdec tar")
set(ILO_ARCHIVE "" CACHE FILEPATH "Local pinned ilo tar")
set(MMTISOBMFF_ARCHIVE "" CACHE FILEPATH "Local pinned mmtisobmff tar")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/pinned.json")

file(READ "${CMAKE_CURRENT_SOURCE_DIR}/pinned.json" pin)
string(JSON mpeghdec_sha GET "${pin}" archive_sha256)
string(JSON ilo_sha GET "${pin}" dependencies ilo archive_sha256)
string(JSON mmtisobmff_sha GET "${pin}" dependencies mmtisobmff archive_sha256)
foreach(input IN ITEMS MPEGHDEC ILO MMTISOBMFF)
    if(NOT EXISTS "${${input}_ARCHIVE}")
        message(FATAL_ERROR "Supply the local ${input}_ARCHIVE")
    endif()
endforeach()

# mmtisobmff declares ilo again with a Git source; the first declaration wins.
FetchContent_Declare(ilo URL "${ILO_ARCHIVE}" URL_HASH SHA256=${ilo_sha})
FetchContent_Declare(mmtisobmff URL "${MMTISOBMFF_ARCHIVE}" URL_HASH SHA256=${mmtisobmff_sha})
set(mmtisobmff_BUILD_BINARIES OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(ilo mmtisobmff)

# mpeghdec locates its symbol-prefix header through CMAKE_SOURCE_DIR, which is
# this recipe when it is a subproject: point it at the extracted tree.
set(mpeghdec_source "${CMAKE_BINARY_DIR}/mpeghdec-src")
set(mpeghdec_BUILD_BINARIES OFF CACHE BOOL "" FORCE)
set(mpeghdec_BUILD_DOC OFF CACHE BOOL "" FORCE)
set(mpeghdec_SYMBOL_PREFIX_HEADER "${mpeghdec_source}/src/mpeghdec_symbol_prefix.h" CACHE FILEPATH "" FORCE)
FetchContent_Declare(mpeghdec URL "${MPEGHDEC_ARCHIVE}" URL_HASH SHA256=${mpeghdec_sha} SOURCE_DIR "${mpeghdec_source}")
FetchContent_MakeAvailable(mpeghdec)

# Each project's licence text, which the copyright licence requires with every
# binary redistribution.
install(FILES "${mpeghdec_source}/LICENSE.txt" DESTINATION share/licenses/mpeghdec)
install(FILES "${ilo_SOURCE_DIR}/LICENSE.txt" DESTINATION share/licenses/ilo)
install(FILES "${mmtisobmff_SOURCE_DIR}/LICENSE.txt" DESTINATION share/licenses/mmtisobmff)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/pinned.json" DESTINATION share/ooa-mpeghdec)
configure_file(receipt.cmake.in "${CMAKE_CURRENT_BINARY_DIR}/receipt.cmake" @ONLY)
install(SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/receipt.cmake")
