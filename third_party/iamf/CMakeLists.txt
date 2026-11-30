cmake_minimum_required(VERSION 3.28)
project(ooa_iamf_dependencies LANGUAGES C)
include(FetchContent)

# Static libiamf for the private OOA IAMF adapter. The pinned archive holds
# libiamf's code/ directory; this recipe compiles it against the liboar prefix
# from third_party/oar instead of libiamf's own OAR submodule, so one OAR is
# linked. Codec libraries are not fetched: only LPCM (ipcm) is decoded.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_INSTALL_LIBDIR lib CACHE PATH "" FORCE)
set(IAMF_ARCHIVE "" CACHE FILEPATH "Local pinned libiamf code/ tar")
set(OAR_PREFIX "" CACHE PATH "Prefix built by third_party/oar")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/pinned.json")

file(READ "${CMAKE_CURRENT_SOURCE_DIR}/pinned.json" pin)
string(JSON iamf_sha GET "${pin}" archive_sha256)
string(JSON oar_commit GET "${pin}" oar_commit)
if(NOT EXISTS "${IAMF_ARCHIVE}")
    message(FATAL_ERROR "Supply the local IAMF_ARCHIVE")
endif()
if(NOT EXISTS "${OAR_PREFIX}/ooa-oar.json")
    message(FATAL_ERROR "OAR_PREFIX must be a prefix installed by third_party/oar")
endif()
file(READ "${OAR_PREFIX}/ooa-oar.json" oar_receipt)
string(JSON oar_prefix_commit GET "${oar_receipt}" commit)
if(NOT oar_prefix_commit STREQUAL oar_commit)
    message(FATAL_ERROR "libiamf 2.0.1 builds against OAR ${oar_commit}, the prefix has ${oar_prefix_commit}")
endif()
file(SHA256 "${OAR_PREFIX}/ooa-oar.json" oar_receipt_sha)

# libiamf's own CMake would fetch codecs and build its OAR submodule.
FetchContent_Declare(libiamf URL "${IAMF_ARCHIVE}" URL_HASH SHA256=${iamf_sha} SOURCE_SUBDIR ooa-no-upstream-cmake)
FetchContent_MakeAvailable(libiamf)
set(code "${libiamf_SOURCE_DIR}/code")
file(GLOB_RECURSE sources LIST_DIRECTORIES FALSE "${code}/src/*.c" "${code}/dep_external/src/wav/*.c")
list(SORT sources)
add_library(iamf STATIC ${sources})
set_target_properties(iamf PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_include_directories(iamf PRIVATE
    "${code}/include" "${code}/dep_external/include"
    "${OAR_PREFIX}/include/oar" "${OAR_PREFIX}/include/oar/internal"
    "${code}/src/iamf_dec" "${code}/src/iamf_dec/codec" "${code}/src/iamf_dec/common" "${code}/src/iamf_dec/obu")

install(TARGETS iamf ARCHIVE DESTINATION lib)
install(FILES "${code}/include/IAMF_decoder.h" "${code}/include/IAMF_defines.h" DESTINATION include/iamf)
install(FILES "${code}/LICENSE" "${code}/PATENTS" DESTINATION share/licenses/libiamf)
install(FILES "${code}/src/iamf_dec/resample.license" DESTINATION share/licenses/libiamf RENAME speex-resampler.license)
install(FILES "${code}/dep_external/src/wav/dep_wavwriter.license" DESTINATION share/licenses/libiamf)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/pinned.json" DESTINATION share/ooa-iamf)
configure_file(receipt.cmake.in "${CMAKE_CURRENT_BINARY_DIR}/receipt.cmake" @ONLY)
install(SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/receipt.cmake")
