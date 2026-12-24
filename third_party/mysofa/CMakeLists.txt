# SPDX-License-Identifier: Apache-2.0
# libmysofa's SOFA (AES69) reader as a static library: only the HDF5 reader and
# the AES69 checks, without the resampler, the lookup and the bundled files.
cmake_minimum_required(VERSION 3.20)
project(OOAMysofaDependency LANGUAGES C)

set(OOA_MYSOFA_ARCHIVE "" CACHE FILEPATH "Local pinned libmysofa source archive")
set(OOA_ZLIB_PREFIX "" CACHE PATH "Prefix built by third_party/zlib")
set(pin_file "${CMAKE_CURRENT_SOURCE_DIR}/pinned.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${pin_file}" "${OOA_MYSOFA_ARCHIVE}")
file(READ "${pin_file}" pin)
string(JSON expected GET "${pin}" archive_sha256)
file(SHA256 "${OOA_MYSOFA_ARCHIVE}" actual)
if(NOT actual STREQUAL expected)
    message(FATAL_ERROR "OOA_MYSOFA_ARCHIVE differs from pinned.json")
endif()
if(NOT OOA_ZLIB_PREFIX)
    message(FATAL_ERROR "libmysofa needs the zlib prefix (OOA_ZLIB_PREFIX)")
endif()
include(../zlib/import.cmake)
string(JSON root GET "${pin}" archive_root)
string(JSON version GET "${pin}" version)
set(source "${CMAKE_CURRENT_BINARY_DIR}/${root}")
file(ARCHIVE_EXTRACT INPUT "${OOA_MYSOFA_ARCHIVE}" DESTINATION "${CMAKE_CURRENT_BINARY_DIR}"
    PATTERNS "${root}/src/*" "${root}/LICENSE")

include(../OOAReleasePaths.cmake)
ooa_release_paths(${OOA_ZLIB_PREFIX})
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_C_VISIBILITY_PRESET hidden)
if(APPLE)
    foreach(rule IN ITEMS CMAKE_C_ARCHIVE_CREATE CMAKE_C_ARCHIVE_APPEND CMAKE_C_ARCHIVE_FINISH)
        list(TRANSFORM ${rule} PREPEND "env ZERO_AR_DATE=1 ")
    endforeach()
endif()

# The upstream configure step only writes these two headers. The empty prefix
# keeps the build directory out of the archive: mysofa_load(NULL) is unused.
string(REPLACE "." ";" parts "${version}")
list(GET parts 0 major)
list(GET parts 1 minor)
list(GET parts 2 patch)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/generated/config.h"
    "#define CMAKE_INSTALL_PREFIX \"\"\n#define CPACK_PACKAGE_VERSION_MAJOR ${major}\n"
    "#define CPACK_PACKAGE_VERSION_MINOR ${minor}\n#define CPACK_PACKAGE_VERSION_PATCH ${patch}\n")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/generated/mysofa_export.h" "#define MYSOFA_EXPORT\n")

string(JSON count LENGTH "${pin}" sources)
math(EXPR last "${count} - 1")
set(sources)
foreach(i RANGE ${last})
    string(JSON path GET "${pin}" sources ${i})
    list(APPEND sources "${source}/${path}")
endforeach()
add_library(mysofa STATIC ${sources})
set_target_properties(mysofa PROPERTIES C_STANDARD 99 C_EXTENSIONS ON DEBUG_POSTFIX "")
target_include_directories(mysofa PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated" "${source}/src/hrtf")
target_link_libraries(mysofa PRIVATE ooa_zlib)

install(FILES "$<TARGET_FILE:mysofa>" DESTINATION lib)
install(FILES "${source}/src/hrtf/mysofa.h" "${CMAKE_CURRENT_BINARY_DIR}/generated/mysofa_export.h"
    DESTINATION include/mysofa)
install(FILES "${source}/LICENSE" DESTINATION share/licenses/libmysofa)
configure_file(receipt.cmake.in receipt.cmake @ONLY)
install(SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/receipt.cmake")
