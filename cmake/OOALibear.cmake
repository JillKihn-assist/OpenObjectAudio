set(ooa_libear_pin_file "${PROJECT_SOURCE_DIR}/third_party/libear/pinned.json")
set(ooa_libear_receipt "${OOA_LIBEAR_PREFIX}/ooa-libear.json")
set(ooa_libear_patch "${PROJECT_SOURCE_DIR}/third_party/libear/polar-extent-coverage.patch")
file(READ "${ooa_libear_pin_file}" ooa_libear_pin)
file(READ "${ooa_libear_receipt}" ooa_libear_build)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${ooa_libear_pin_file}" "${ooa_libear_receipt}" "${ooa_libear_patch}")
foreach(ooa_key IN ITEMS version commit archive_sha256 patch_sha256)
    string(JSON ooa_expected GET "${ooa_libear_pin}" "${ooa_key}")
    string(JSON ooa_built GET "${ooa_libear_build}" "${ooa_key}")
    if(NOT ooa_expected STREQUAL ooa_built)
        message(FATAL_ERROR "libear build differs from pinned ${ooa_key}")
    endif()
endforeach()
file(SHA256 "${ooa_libear_patch}" ooa_actual_patch)
string(JSON ooa_pinned_patch GET "${ooa_libear_pin}" patch_sha256)
if(NOT ooa_actual_patch STREQUAL ooa_pinned_patch)
    message(FATAL_ERROR "libear patch differs from the pinned build; update and rebuild the dependency prefix")
endif()
foreach(ooa_dependency IN ITEMS eigen xsimd boost)
    string(JSON ooa_expected GET "${ooa_libear_pin}" dependencies "${ooa_dependency}" archive_sha256)
    string(JSON ooa_built GET "${ooa_libear_build}" dependencies "${ooa_dependency}" archive_sha256)
    if(NOT ooa_expected STREQUAL ooa_built)
        message(FATAL_ERROR "libear ${ooa_dependency} source differs from the pinned archive")
    endif()
endforeach()
string(JSON ooa_shared GET "${ooa_libear_build}" configuration BUILD_SHARED_LIBS)
if(ooa_shared)
    message(FATAL_ERROR "OOA_LIBEAR_PREFIX requires the static libear package")
endif()

set(ooa_libear_archive "lib/${CMAKE_STATIC_LIBRARY_PREFIX}ear${CMAKE_STATIC_LIBRARY_SUFFIX}")
string(JSON ooa_recorded GET "${ooa_libear_build}" sha256 "${ooa_libear_archive}")
file(SHA256 "${OOA_LIBEAR_PREFIX}/${ooa_libear_archive}" ooa_actual)
if(NOT ooa_actual STREQUAL ooa_recorded)
    message(FATAL_ERROR "libear archive differs from its build receipt; rebuild the dependency prefix")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${OOA_LIBEAR_PREFIX}/${ooa_libear_archive}")

# The fixed scalar package carries its public Boost headers in the same prefix.
# Its archive has no compiled dependency beyond the platform loader library.
add_library(ooa_libear STATIC IMPORTED)
set_target_properties(ooa_libear PROPERTIES
    IMPORTED_LOCATION "${OOA_LIBEAR_PREFIX}/${ooa_libear_archive}"
    INTERFACE_INCLUDE_DIRECTORIES "${OOA_LIBEAR_PREFIX}/include"
    INTERFACE_LINK_LIBRARIES "${CMAKE_DL_LIBS}"
)
