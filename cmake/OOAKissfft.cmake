set(ooa_kissfft_pin_file "${PROJECT_SOURCE_DIR}/third_party/kissfft/pinned.json")
set(ooa_kissfft_receipt "${OOA_KISSFFT_PREFIX}/ooa-kissfft.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${ooa_kissfft_pin_file}" "${ooa_kissfft_receipt}")
file(READ "${ooa_kissfft_pin_file}" ooa_kissfft_pin)
file(READ "${ooa_kissfft_receipt}" ooa_kissfft_build)
foreach(ooa_kissfft_key IN ITEMS version commit archive_sha256)
    string(JSON ooa_expected GET "${ooa_kissfft_pin}" "${ooa_kissfft_key}")
    string(JSON ooa_built GET "${ooa_kissfft_build}" "${ooa_kissfft_key}")
    if(NOT ooa_expected STREQUAL ooa_built)
        message(FATAL_ERROR "KISS FFT build differs from pinned ${ooa_kissfft_key}")
    endif()
endforeach()

# Release 131.2.0 retains the upstream package version 131.1.0. The receipt
# above identifies the source; the config package supplies double/static usage.
set(kissfft_DIR "${OOA_KISSFFT_PREFIX}/lib/cmake/kissfft")
find_package(kissfft CONFIG REQUIRED COMPONENTS STATIC
    PATHS "${OOA_KISSFFT_PREFIX}/lib/cmake/kissfft" NO_DEFAULT_PATH
)
if(NOT TARGET kissfft::kissfft-double)
    message(FATAL_ERROR "The KISS FFT prefix must provide kissfft::kissfft-double")
endif()
get_target_property(ooa_kissfft_imported kissfft::kissfft-double IMPORTED)
get_target_property(ooa_kissfft_type kissfft::kissfft-double TYPE)
if(NOT ooa_kissfft_imported OR NOT ooa_kissfft_type STREQUAL "STATIC_LIBRARY")
    message(FATAL_ERROR "kissfft::kissfft-double must be an imported static library from ${OOA_KISSFFT_PREFIX}")
endif()

# Upstream preserves a target already imported by the host. Resolve the archive
# CMake will use, including any host configuration mappings.
file(REAL_PATH "${OOA_KISSFFT_PREFIX}/lib/${CMAKE_STATIC_LIBRARY_PREFIX}kissfft-double${CMAKE_STATIC_LIBRARY_SUFFIX}"
    ooa_kissfft_archive)
set(ooa_kissfft_locations)
foreach(ooa_config IN LISTS CMAKE_CONFIGURATION_TYPES CMAKE_BUILD_TYPE)
    list(APPEND ooa_kissfft_locations "LOCATION_${ooa_config}")
endforeach()
if(NOT ooa_kissfft_locations)
    set(ooa_kissfft_locations LOCATION)
endif()
foreach(ooa_property IN LISTS ooa_kissfft_locations)
    get_target_property(ooa_location kissfft::kissfft-double "${ooa_property}")
    file(REAL_PATH "${ooa_location}" ooa_location_real)
    if(NOT ooa_location_real STREQUAL ooa_kissfft_archive)
        message(FATAL_ERROR "kissfft::kissfft-double ${ooa_property} points to ${ooa_location}. Expected ${ooa_kissfft_archive}")
    endif()
endforeach()
