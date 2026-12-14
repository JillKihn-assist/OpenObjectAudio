# Optional TrueHD adapter: a Rust shim (third_party/truehd/shim) over the
# pinned truehd crate, built by Cargo from the committed Cargo.lock into a
# static library. Cargo checks every crate against the lock's SHA-256; without
# OOA_TRUEHD the core build has no Rust dependency.
set(ooa_truehd_dir "${PROJECT_SOURCE_DIR}/third_party/truehd")
set(ooa_truehd_shim "${ooa_truehd_dir}/shim")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${ooa_truehd_dir}/pinned.json" "${ooa_truehd_shim}/Cargo.toml" "${ooa_truehd_shim}/Cargo.lock")

find_program(OOA_CARGO cargo)
if(NOT OOA_CARGO)
    message(FATAL_ERROR "OOA_TRUEHD requires Cargo (Rust 1.88 or later); set OOA_CARGO")
endif()

# Every crate pinned.json records must stand in the lock with its version and
# checksum, so the recorded licences cover what Cargo builds.
file(READ "${ooa_truehd_dir}/pinned.json" ooa_truehd_pin)
file(READ "${ooa_truehd_shim}/Cargo.lock" ooa_truehd_lock)
string(JSON ooa_truehd_count LENGTH "${ooa_truehd_pin}" crates)
math(EXPR ooa_truehd_last "${ooa_truehd_count} - 1")
foreach(index RANGE ${ooa_truehd_last})
    string(JSON name GET "${ooa_truehd_pin}" crates ${index} name)
    string(JSON version GET "${ooa_truehd_pin}" crates ${index} version)
    string(JSON checksum GET "${ooa_truehd_pin}" crates ${index} sha256)
    set(stanza "name = \"${name}\"\nversion = \"${version}\"\nsource = \"registry+https://github.com/rust-lang/crates.io-index\"\nchecksum = \"${checksum}\"")
    string(FIND "${ooa_truehd_lock}" "${stanza}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "third_party/truehd/shim/Cargo.lock does not pin ${name} ${version} with the recorded SHA-256")
    endif()
endforeach()
# ...and the lock may hold no registry crate beyond them.
string(REGEX MATCHALL "source = \"registry\\+" ooa_truehd_sources "${ooa_truehd_lock}")
list(LENGTH ooa_truehd_sources ooa_truehd_locked)
if(NOT ooa_truehd_locked EQUAL ooa_truehd_count)
    message(FATAL_ERROR "third_party/truehd/shim/Cargo.lock holds ${ooa_truehd_locked} registry crates; pinned.json records ${ooa_truehd_count}")
endif()

set(OOA_TRUEHD_CARGO_OFFLINE OFF CACHE BOOL "Build the TrueHD shim from Cargo's local cache without network access")
set(ooa_truehd_target_dir "${CMAKE_BINARY_DIR}/truehd-cargo")
if(MSVC)
    set(ooa_truehd_library "${ooa_truehd_target_dir}/release/ooa_truehd_shim.lib")
else()
    set(ooa_truehd_library "${ooa_truehd_target_dir}/release/libooa_truehd_shim.a")
endif()
set(ooa_truehd_cargo_args build --locked --release --manifest-path "${ooa_truehd_shim}/Cargo.toml"
    --target-dir "${ooa_truehd_target_dir}")
if(OOA_TRUEHD_CARGO_OFFLINE)
    list(APPEND ooa_truehd_cargo_args --offline)
endif()
# Under Makefile generators Cargo then shares make's job slots (CMake 3.28+).
set(ooa_truehd_jobserver)
if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.28)
    set(ooa_truehd_jobserver JOB_SERVER_AWARE TRUE)
endif()
add_custom_command(
    OUTPUT "${ooa_truehd_library}"
    COMMAND "${OOA_CARGO}" ${ooa_truehd_cargo_args}
    DEPENDS "${ooa_truehd_shim}/src/lib.rs" "${ooa_truehd_shim}/Cargo.toml" "${ooa_truehd_shim}/Cargo.lock"
    COMMENT "Building the TrueHD shim with Cargo"
    ${ooa_truehd_jobserver}
    VERBATIM
)
add_custom_target(ooa_truehd_shim_build DEPENDS "${ooa_truehd_library}")
add_library(ooa_truehd_shim STATIC IMPORTED)
set_target_properties(ooa_truehd_shim PROPERTIES IMPORTED_LOCATION "${ooa_truehd_library}")
add_dependencies(ooa_truehd_shim ooa_truehd_shim_build)
find_package(Threads REQUIRED)
if(WIN32)
    target_link_libraries(ooa_truehd_shim INTERFACE ws2_32 userenv ntdll bcrypt advapi32)
else()
    target_link_libraries(ooa_truehd_shim INTERFACE Threads::Threads ${CMAKE_DL_LIBS})
    if(NOT APPLE)
        target_link_libraries(ooa_truehd_shim INTERFACE m rt util)
    endif()
endif()

add_library(ooa_truehd_adapter STATIC src/truehd/truehd_decoder.cpp)
target_include_directories(ooa_truehd_adapter PRIVATE "${ooa_truehd_shim}")
target_link_libraries(ooa_truehd_adapter PUBLIC ooa PRIVATE ooa_truehd_shim)
set_target_properties(ooa_truehd_adapter PROPERTIES CXX_EXTENSIONS OFF)

if(BUILD_TESTING)
    # The truehd repository's encoder fixtures, fetched and checked against
    # tests/corpus/truehd-fixtures.json; never part of this repository.
    set(OOA_TRUEHD_CORPUS_DIR "" CACHE PATH "Directory holding the fixtures listed in tests/corpus/truehd-fixtures.json")
    add_executable(ooa_truehd_decoder_tests tests/truehd_decoder_tests.cpp)
    # The test also reads the crate's own OAMD parse through the shim.
    target_include_directories(ooa_truehd_decoder_tests PRIVATE "${ooa_truehd_shim}")
    target_link_libraries(ooa_truehd_decoder_tests PRIVATE ooa_truehd_adapter ooa_truehd_shim)
    set_target_properties(ooa_truehd_decoder_tests PROPERTIES CXX_EXTENSIONS OFF)
    add_test(NAME ooa.truehd_decoder COMMAND ooa_truehd_decoder_tests "${OOA_TRUEHD_CORPUS_DIR}")
    # Exit code 77: the corpus directory is unset or lacks a fixture.
    set_tests_properties(ooa.truehd_decoder PROPERTIES SKIP_RETURN_CODE 77)
endif()
