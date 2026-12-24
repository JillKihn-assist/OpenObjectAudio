include_guard(DIRECTORY)
# The MPEG-H and AAC-LC front ends share one scale-factor codebook.
function(ooa_aac_tables directory pin_var notices_var)
    set(root "${PROJECT_SOURCE_DIR}/third_party/${directory}")
    file(READ "${root}/pinned.json" pin)
    string(JSON header GET "${pin}" header)
    string(JSON expected GET "${pin}" header_sha256)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${root}/pinned.json" "${root}/${header}")
    file(SHA256 "${root}/${header}" actual)
    if(NOT actual STREQUAL expected)
        message(FATAL_ERROR "${directory}/${header} differs from the pinned spectral data")
    endif()
    set(${pin_var} "${pin}" PARENT_SCOPE)
    set(${notices_var} "${root}/LICENSE" "${root}/NOTICE" "${root}/README.md"
        "${root}/pinned.json" PARENT_SCOPE)
endfunction()

ooa_aac_tables(mpegh-aac ooa_aac_pin ooa_aac_notices)
