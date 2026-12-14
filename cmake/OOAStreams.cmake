# Source-tree workers share core bit readers. libooa has no dependency
# on the stream tools, the transport ABI or any platform device API.
function(ooa_stream_module name)
    add_library(ooa_${name} STATIC ${ARGN})
    target_link_libraries(ooa_${name} PUBLIC ooa)
    set_target_properties(ooa_${name} PROPERTIES CXX_EXTENSIONS OFF)
endfunction()

ooa_stream_module(dts src/dts/probe.cpp src/dts/hd.cpp src/dts/access_unit.cpp
    src/dts/uhd.cpp src/dts/height.cpp)

# Reuse the exact backend already selected for E-AC-3 and IAMF/AAC.
# Prefixes predating DCA still support inspection and transport.
if(TARGET ooa_ffmpeg_dependencies)
    string(JSON ooa_codecs GET "${ooa_backend_manifest}" configure)
    if(ooa_codecs MATCHES "\"--enable-decoder=dca\"")
        ooa_stream_module(dts_decoder src/dts/decoder.cpp)
        target_link_libraries(ooa_dts_decoder PRIVATE ooa_dts ooa_ffmpeg_dependencies)
    endif()
endif()

if(BUILD_TESTING)
    function(ooa_stream_test name target)
        add_executable(ooa_${name}_tests tests/${name}_tests.cpp)
        target_link_libraries(ooa_${name}_tests PRIVATE ${target})
        set_target_properties(ooa_${name}_tests PROPERTIES CXX_EXTENSIONS OFF)
        add_test(NAME ooa.${name} COMMAND ooa_${name}_tests)
    endfunction()
    foreach(suite IN ITEMS dts_probe dts_hd dts_uhd dts_access_unit dts_height)
        ooa_stream_test(${suite} ooa_dts)
    endforeach()
    if(TARGET ooa_dts_decoder)
        ooa_stream_test(dts_decoder ooa_dts_decoder)
        ooa_stream_test(codec_workers ooa_dts_decoder)
        target_link_libraries(ooa_codec_workers_tests PRIVATE ooa_eac3_backend)
    endif()
endif()
