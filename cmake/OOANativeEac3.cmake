# One codec implementation per build. Container support is independent.
target_sources(ooa_eac3_backend PRIVATE
    src/backends/native_eac3.cpp
    src/backends/eac3_aht.cpp
    src/backends/eac3_spectrum.cpp
    src/backends/eac3_spx.cpp
    src/backends/eac3_transient.cpp
    src/backends/eac3_imdct.cpp)
target_compile_definitions(ooa_eac3_backend PUBLIC OOA_EAC3_NATIVE=1)
target_link_libraries(ooa_eac3_backend PRIVATE kissfft::kissfft-double)

if(OOA_EAC3_AHT_TABLES_DIR)
    set(ooa_aht_pin_path "${PROJECT_SOURCE_DIR}/third_party/etsi/eac3-aht-pinned.json")
    set(ooa_aht_header "${OOA_EAC3_AHT_TABLES_DIR}/ooa_eac3_aht.hpp")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ooa_aht_pin_path}" "${ooa_aht_header}")
    file(READ "${ooa_aht_pin_path}" ooa_aht_pin)
    string(JSON expected GET "${ooa_aht_pin}" header_sha256)
    file(SHA256 "${ooa_aht_header}" actual)
    if(NOT actual STREQUAL expected)
        message(FATAL_ERROR "Re-extract the pinned AHT vectors with tools/extract_eac3_aht.py")
    endif()
    target_compile_definitions(ooa_eac3_backend PUBLIC OOA_HAVE_EAC3_AHT_VQ=1)
    target_include_directories(ooa_eac3_backend PRIVATE "${OOA_EAC3_AHT_TABLES_DIR}")
endif()

if(BUILD_TESTING)
    foreach(suite IN ITEMS eac3_imdct eac3_spx eac3_aht eac3_transient eac3_ecpl)
        add_executable(ooa_${suite}_tests tests/${suite}_tests.cpp)
        target_link_libraries(ooa_${suite}_tests PRIVATE ooa_eac3_backend)
        add_test(NAME ooa.${suite} COMMAND ooa_${suite}_tests)
    endforeach()
    if(OOA_EAC3_AHT_TABLES_DIR)
        target_include_directories(ooa_eac3_aht_tests PRIVATE "${OOA_EAC3_AHT_TABLES_DIR}")
    endif()
    add_executable(ooa_eac3_pcm_dump tests/eac3_pcm_dump.cpp)
    target_link_libraries(ooa_eac3_pcm_dump PRIVATE ooa_eac3_backend)
endif()
