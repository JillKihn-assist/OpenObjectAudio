# The private observer API is built together with this pinned decoder patch.
set(ooa_backend_receipt "${OOA_FFMPEG_PREFIX}/ooa-backend.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ooa_backend_receipt}")
file(READ "${ooa_backend_receipt}" ooa_backend_manifest)
string(JSON ooa_backend_release GET "${ooa_backend_manifest}" release)
if(NOT ooa_backend_release STREQUAL "ffmpeg-9.0.2")
    message(FATAL_ERROR "The OOA backend requires FFmpeg 9.0.2")
endif()
foreach(ooa_backend_file IN ITEMS eac3-observer.patch ooa_eac3.h)
    set(ooa_backend_input "${PROJECT_SOURCE_DIR}/third_party/ffmpeg/${ooa_backend_file}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ooa_backend_input}")
    file(SHA256 "${ooa_backend_input}" ooa_source_hash)
    string(JSON ooa_built_hash GET "${ooa_backend_manifest}" sha256 "${ooa_backend_file}")
    if(NOT ooa_source_hash STREQUAL ooa_built_hash)
        message(FATAL_ERROR "Rebuild the FFmpeg backend for the current ${ooa_backend_file}")
    endif()
endforeach()

find_package(Threads REQUIRED)
add_library(ooa_ffmpeg_dependencies INTERFACE)
target_include_directories(ooa_ffmpeg_dependencies INTERFACE "${OOA_FFMPEG_PREFIX}/include")
target_link_libraries(ooa_ffmpeg_dependencies INTERFACE
    "${OOA_FFMPEG_PREFIX}/lib/libavcodec.a"
    "${OOA_FFMPEG_PREFIX}/lib/libavutil.a"
    Threads::Threads ${CMAKE_DL_LIBS}
)
if(UNIX)
    target_link_libraries(ooa_ffmpeg_dependencies INTERFACE m)
endif()
