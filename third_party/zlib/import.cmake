# SPDX-License-Identifier: Apache-2.0
include_guard(DIRECTORY) # Shared by the BW64 and SOFA readers.
set(ooa_zlib_pin_file "${CMAKE_CURRENT_LIST_DIR}/pinned.json")
set(ooa_zlib_receipt "${OOA_ZLIB_PREFIX}/ooa-zlib.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ooa_zlib_pin_file}" "${ooa_zlib_receipt}")
file(READ "${ooa_zlib_pin_file}" ooa_zlib_pin)
file(READ "${ooa_zlib_receipt}" ooa_zlib_build)
string(JSON ooa_zlib_source REMOVE "${ooa_zlib_build}" sha256)
string(JSON ooa_zlib_match EQUAL "${ooa_zlib_pin}" "${ooa_zlib_source}")
if(NOT ooa_zlib_match)
    message(FATAL_ERROR "OOA_ZLIB_PREFIX differs from the pinned zlib recipe")
endif()

set(ooa_zlib_archive "lib/${CMAKE_STATIC_LIBRARY_PREFIX}zlib${CMAKE_STATIC_LIBRARY_SUFFIX}")
foreach(path IN ITEMS "${ooa_zlib_archive}" include/zlib.h include/zconf.h share/licenses/zlib/LICENSE)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${OOA_ZLIB_PREFIX}/${path}")
    file(SHA256 "${OOA_ZLIB_PREFIX}/${path}" actual)
    string(JSON expected GET "${ooa_zlib_build}" sha256 "${path}")
    if(NOT actual STREQUAL expected)
        message(FATAL_ERROR "zlib artifact differs from its receipt: ${path}")
    endif()
endforeach()

add_library(ooa_zlib STATIC IMPORTED)
set_target_properties(ooa_zlib PROPERTIES
    IMPORTED_LOCATION "${OOA_ZLIB_PREFIX}/${ooa_zlib_archive}"
    INTERFACE_INCLUDE_DIRECTORIES "${OOA_ZLIB_PREFIX}/include")
