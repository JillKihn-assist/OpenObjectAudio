# Optional MPEG-H admission adapter over the pinned, unmodified mpeghdec prefix
# (third_party/mpeghdec). Without OOA_MPEGHDEC_PREFIX the build has no MPEG-H
# dependency. mpeghdec is licensed without any patent licence: the adapter is
# never part of the SDK, its installation or the C ABI.
set(ooa_mpegh_pin "${PROJECT_SOURCE_DIR}/third_party/mpeghdec/pinned.json")
set(ooa_mpegh_installed_pin "${OOA_MPEGHDEC_PREFIX}/share/ooa-mpeghdec/pinned.json")
set(ooa_mpegh_receipt_file "${OOA_MPEGHDEC_PREFIX}/ooa-mpeghdec.json")
if(NOT EXISTS "${ooa_mpegh_receipt_file}" OR NOT EXISTS "${ooa_mpegh_installed_pin}")
    message(FATAL_ERROR "OOA_MPEGHDEC_PREFIX must be a prefix installed by third_party/mpeghdec")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${ooa_mpegh_pin}" "${ooa_mpegh_installed_pin}" "${ooa_mpegh_receipt_file}")
file(SHA256 "${ooa_mpegh_pin}" ooa_mpegh_expected)
file(SHA256 "${ooa_mpegh_installed_pin}" ooa_mpegh_installed)
if(NOT ooa_mpegh_expected STREQUAL ooa_mpegh_installed)
    message(FATAL_ERROR "OOA_MPEGHDEC_PREFIX differs from the pinned mpeghdec recipe")
endif()
# Every artifact the receipt records is checked now and whenever it changes.
file(READ "${ooa_mpegh_receipt_file}" ooa_mpegh_receipt)
string(JSON ooa_mpegh_count LENGTH "${ooa_mpegh_receipt}" artifacts_sha256)
math(EXPR ooa_mpegh_last "${ooa_mpegh_count} - 1")
foreach(index RANGE ${ooa_mpegh_last})
    string(JSON path MEMBER "${ooa_mpegh_receipt}" artifacts_sha256 ${index})
    string(JSON recorded GET "${ooa_mpegh_receipt}" artifacts_sha256 "${path}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${OOA_MPEGHDEC_PREFIX}/${path}")
    file(SHA256 "${OOA_MPEGHDEC_PREFIX}/${path}" digest)
    if(NOT recorded STREQUAL digest)
        message(FATAL_ERROR "mpeghdec artifact differs from its receipt: ${OOA_MPEGHDEC_PREFIX}/${path}\n"
            "  receipt SHA-256 ${recorded}\n  file    SHA-256 ${digest}")
    endif()
endforeach()
set(ooa_mpegh_libraries)
string(JSON ooa_mpegh_count LENGTH "${ooa_mpegh_receipt}" link)
math(EXPR ooa_mpegh_last "${ooa_mpegh_count} - 1")
foreach(index RANGE ${ooa_mpegh_last})
    string(JSON path GET "${ooa_mpegh_receipt}" link ${index})
    list(APPEND ooa_mpegh_libraries "${OOA_MPEGHDEC_PREFIX}/${path}")
endforeach()
add_library(ooa_mpegh_dependencies INTERFACE)
target_include_directories(ooa_mpegh_dependencies INTERFACE "${OOA_MPEGHDEC_PREFIX}/include")
# The prefix holds static libraries; their public headers select the static
# declarations with MPEGHDEC_STATIC.
target_compile_definitions(ooa_mpegh_dependencies INTERFACE MPEGHDEC_STATIC=1)
target_link_libraries(ooa_mpegh_dependencies INTERFACE ${ooa_mpegh_libraries})
if(UNIX)
    target_link_libraries(ooa_mpegh_dependencies INTERFACE m)
endif()

add_library(ooa_mpegh_adapter STATIC src/mpegh/rendered_decoder.cpp)
target_link_libraries(ooa_mpegh_adapter PUBLIC ooa PRIVATE ooa_mpegh_dependencies)
target_include_directories(ooa_mpegh_adapter PUBLIC "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src/mpegh>")
set_target_properties(ooa_mpegh_adapter PROPERTIES CXX_EXTENSIONS OFF)

if(BUILD_TESTING)
    set(OOA_MPEGH_MATERIALS_DIR "" CACHE PATH
        "Directory with the pinned MPEG-H test content of tests/corpus/mpegh-test-content.json")
    add_executable(ooa_mpegh_admission_tests tests/mpegh_admission_tests.cpp)
    target_link_libraries(ooa_mpegh_admission_tests PRIVATE ooa_mpegh_adapter)
    set_target_properties(ooa_mpegh_admission_tests PROPERTIES CXX_EXTENSIONS OFF)
    # Without material: the layout table, the decoder's refusals and its
    # handling of malformed MHAS. With material: the admission evidence; it
    # reports itself skipped (77) when the directory is unset or incomplete.
    add_test(NAME ooa.mpegh_interface COMMAND ooa_mpegh_admission_tests interface)
    add_test(NAME ooa.mpegh_admission
        COMMAND ooa_mpegh_admission_tests material "${OOA_MPEGH_MATERIALS_DIR}")
    set_tests_properties(ooa.mpegh_admission PROPERTIES SKIP_RETURN_CODE 77)
    if(OOA_MPEGH_MATERIALS_DIR)
        # The material's bytes against their pins, before any evidence is drawn from them.
        add_test(NAME ooa.mpegh_materials
            COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tools/corpus_manifest.py" verify
                "${PROJECT_SOURCE_DIR}/tests/corpus/mpegh-test-content.json" --root "${OOA_MPEGH_MATERIALS_DIR}")
        set_tests_properties(ooa.mpegh_materials PROPERTIES FIXTURES_SETUP mpegh_materials)
        set_tests_properties(ooa.mpegh_admission PROPERTIES FIXTURES_REQUIRED mpegh_materials)
    endif()
endif()
