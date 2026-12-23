# SPDX-License-Identifier: Apache-2.0
# ooa_mysofa: the reader built by this recipe, checked against its receipt.
# Needs ooa_zlib (third_party/zlib/import.cmake), whose z_ symbols it calls.
set(ooa_mysofa_pin_file "${CMAKE_CURRENT_LIST_DIR}/pinned.json")
set(ooa_mysofa_receipt "${OOA_MYSOFA_PREFIX}/ooa-mysofa.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ooa_mysofa_pin_file}" "${ooa_mysofa_receipt}")
file(READ "${ooa_mysofa_pin_file}" ooa_mysofa_pin)
file(READ "${ooa_mysofa_receipt}" ooa_mysofa_build)
string(JSON ooa_mysofa_source REMOVE "${ooa_mysofa_build}" sha256)
string(JSON ooa_mysofa_match EQUAL "${ooa_mysofa_pin}" "${ooa_mysofa_source}")
if(NOT ooa_mysofa_match)
    message(FATAL_ERROR "OOA_MYSOFA_PREFIX differs from the pinned libmysofa recipe")
endif()

set(ooa_mysofa_archive "lib/${CMAKE_STATIC_LIBRARY_PREFIX}mysofa${CMAKE_STATIC_LIBRARY_SUFFIX}")
foreach(path IN ITEMS "${ooa_mysofa_archive}" include/mysofa/mysofa.h include/mysofa/mysofa_export.h
        share/licenses/libmysofa/LICENSE)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${OOA_MYSOFA_PREFIX}/${path}")
    file(SHA256 "${OOA_MYSOFA_PREFIX}/${path}" actual)
    string(JSON expected GET "${ooa_mysofa_build}" sha256 "${path}")
    if(NOT actual STREQUAL expected)
        message(FATAL_ERROR "libmysofa artifact differs from its receipt: ${path}")
    endif()
endforeach()

add_library(ooa_mysofa STATIC IMPORTED)
set_target_properties(ooa_mysofa PROPERTIES
    IMPORTED_LOCATION "${OOA_MYSOFA_PREFIX}/${ooa_mysofa_archive}"
    INTERFACE_INCLUDE_DIRECTORIES "${OOA_MYSOFA_PREFIX}/include/mysofa"
    INTERFACE_LINK_LIBRARIES "ooa_zlib;$<$<NOT:$<PLATFORM_ID:Windows>>:m>")
