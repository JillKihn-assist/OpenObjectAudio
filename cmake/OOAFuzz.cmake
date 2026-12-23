# Coverage-guided parser fuzzing (tests/fuzz). One target per untrusted-input
# parser: E-AC-3 access units, EMDF, OAMD, JOC, IAMF OBUs, IAMF in MP4, and,
# when the ADM reader is built, BW64 containers and ADM metadata.
#
# Every test build compiles the targets with a replay main() and lets CTest run
# the generated seeds and the saved regressions through them once, with
# whatever sanitizers the build uses. OOA_BUILD_FUZZERS=ON (Clang only) links
# them with libFuzzer instead and instruments the parser libraries for
# coverage; see tests/fuzz/README.md.

if(NOT BUILD_TESTING AND NOT OOA_BUILD_FUZZERS)
    return()
endif()

set(ooa_fuzz_dir "${PROJECT_SOURCE_DIR}/tests/fuzz")
set(ooa_fuzz_seeds "${CMAKE_CURRENT_BINARY_DIR}/fuzz-seeds")

if(OOA_BUILD_FUZZERS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "OOA_BUILD_FUZZERS needs Clang and its libFuzzer runtime")
    endif()
    # The sanitizer runtime also serves the coverage hooks of instrumented
    # libraries in the test programs that are not fuzz targets.
    if(NOT OOA_ENABLE_SANITIZERS)
        message(FATAL_ERROR "OOA_BUILD_FUZZERS needs OOA_ENABLE_SANITIZERS=ON")
    endif()
    # Coverage on the code under test; third-party prefixes stay as built.
    foreach(ooa_fuzz_library IN ITEMS ooa ooa_adm_document ooa_adm_binding ooa_adm_timeline ooa_adm_reader
            ooa_bw64_source)
        if(TARGET ${ooa_fuzz_library})
            target_compile_options(${ooa_fuzz_library} PRIVATE -fsanitize=fuzzer-no-link)
        endif()
    endforeach()
endif()

# The IAMF parsers stand alone, without libiamf.
add_library(ooa_fuzz_iamf STATIC src/iamf/obu.cpp src/iamf/descriptors.cpp src/iamf/mp4.cpp)
target_link_libraries(ooa_fuzz_iamf PUBLIC ooa)
set_target_properties(ooa_fuzz_iamf PROPERTIES CXX_EXTENSIONS OFF)
if(OOA_BUILD_FUZZERS)
    target_compile_options(ooa_fuzz_iamf PRIVATE -fsanitize=fuzzer-no-link)
endif()

set(ooa_fuzz_targets access_unit emdf oamd joc iamf_obu iamf_mp4 truehd_segments)
if(TARGET ooa_adm_reader)
    list(APPEND ooa_fuzz_targets adm_bw64 adm_axml)
endif()

if(NOT OOA_BUILD_FUZZERS)
    add_library(ooa_fuzz_replay STATIC tests/fuzz/replay_main.cpp)
    target_compile_features(ooa_fuzz_replay PUBLIC cxx_std_20)
    set(ooa_empty_corpus "${CMAKE_CURRENT_BINARY_DIR}/empty-corpus")
    file(MAKE_DIRECTORY "${ooa_empty_corpus}")
    add_test(NAME ooa.fuzz.replay_missing COMMAND ooa_fuzz_iamf_obu "${ooa_empty_corpus}/missing")
    add_test(NAME ooa.fuzz.replay_empty COMMAND ooa_fuzz_iamf_obu "${ooa_empty_corpus}")
    set_tests_properties(ooa.fuzz.replay_missing ooa.fuzz.replay_empty PROPERTIES WILL_FAIL TRUE)
endif()

foreach(ooa_fuzz_target IN LISTS ooa_fuzz_targets)
    set(ooa_fuzz_exe ooa_fuzz_${ooa_fuzz_target})
    add_executable(${ooa_fuzz_exe} tests/fuzz/${ooa_fuzz_target}_fuzz.cpp)
    set_target_properties(${ooa_fuzz_exe} PROPERTIES CXX_EXTENSIONS OFF)
    if(ooa_fuzz_target MATCHES "^iamf_")
        target_link_libraries(${ooa_fuzz_exe} PRIVATE ooa_fuzz_iamf)
    elseif(ooa_fuzz_target MATCHES "^adm_")
        target_link_libraries(${ooa_fuzz_exe} PRIVATE ooa_adm_reader)
    else()
        target_link_libraries(${ooa_fuzz_exe} PRIVATE ooa)
    endif()
    if(OOA_BUILD_FUZZERS)
        target_compile_options(${ooa_fuzz_exe} PRIVATE -fsanitize=fuzzer)
        target_link_options(${ooa_fuzz_exe} PRIVATE -fsanitize=fuzzer)
    else()
        target_link_libraries(${ooa_fuzz_exe} PRIVATE ooa_fuzz_replay)
    endif()
endforeach()

# JOC with the TS 103 420 Annex A codebooks when the pinned tables are present,
# otherwise with balanced codebooks of the same alphabets.
if(OOA_ETSI_TABLES_DIR AND ooa_etsi_header)
    file(REAL_PATH "${ooa_etsi_header}" ooa_fuzz_etsi_header)
    target_compile_definitions(ooa_fuzz_joc PRIVATE OOA_FUZZ_ETSI_HEADER="${ooa_fuzz_etsi_header}")
endif()

if(NOT BUILD_TESTING)
    return()
endif()

add_executable(ooa_fuzz_seeds tests/fuzz/seeds.cpp)
target_compile_features(ooa_fuzz_seeds PRIVATE cxx_std_20)
set(ooa_fuzz_seed_args "${ooa_fuzz_seeds}" "${PROJECT_SOURCE_DIR}/tests")
if(TARGET ooa_adm_reader_tests)
    set(ooa_fuzz_adm_fixtures "${CMAKE_CURRENT_BINARY_DIR}/fuzz-adm-fixtures")
    add_test(NAME ooa.fuzz.adm_fixtures COMMAND ooa_adm_reader_tests --write-fixtures "${ooa_fuzz_adm_fixtures}")
    set_tests_properties(ooa.fuzz.adm_fixtures PROPERTIES FIXTURES_SETUP ooa_fuzz_adm)
    list(APPEND ooa_fuzz_seed_args "${ooa_fuzz_adm_fixtures}")
endif()
add_test(NAME ooa.fuzz.seeds COMMAND ooa_fuzz_seeds ${ooa_fuzz_seed_args})
set_tests_properties(ooa.fuzz.seeds PROPERTIES FIXTURES_SETUP ooa_fuzz_seeds)
if(TARGET ooa_adm_reader_tests)
    set_tests_properties(ooa.fuzz.seeds PROPERTIES FIXTURES_REQUIRED ooa_fuzz_adm)
endif()

foreach(ooa_fuzz_target IN LISTS ooa_fuzz_targets)
    set(ooa_fuzz_inputs "${ooa_fuzz_seeds}/${ooa_fuzz_target}")
    # libFuzzer refuses a missing corpus directory; empty ones are not in Git.
    if(EXISTS "${ooa_fuzz_dir}/regressions/${ooa_fuzz_target}")
        list(APPEND ooa_fuzz_inputs "${ooa_fuzz_dir}/regressions/${ooa_fuzz_target}")
    endif()
    if(OOA_BUILD_FUZZERS)
        set(ooa_fuzz_options -runs=0)
    else()
        set(ooa_fuzz_options)
    endif()
    add_test(NAME ooa.fuzz.${ooa_fuzz_target} COMMAND ooa_fuzz_${ooa_fuzz_target} ${ooa_fuzz_options} ${ooa_fuzz_inputs})
    set_tests_properties(ooa.fuzz.${ooa_fuzz_target} PROPERTIES FIXTURES_REQUIRED ooa_fuzz_seeds)
endforeach()
