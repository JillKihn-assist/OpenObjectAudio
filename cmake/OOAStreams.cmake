# Source-tree workers share core bit readers. libooa has no dependency
# on the stream tools, the transport ABI or any platform device API.
function(ooa_stream_module name)
    add_library(ooa_${name} STATIC ${ARGN})
    target_link_libraries(ooa_${name} PUBLIC ooa)
    set_target_properties(ooa_${name} PROPERTIES CXX_EXTENSIONS OFF)
endfunction()

ooa_stream_module(dts src/dts/probe.cpp src/dts/hd.cpp src/dts/access_unit.cpp
    src/dts/uhd.cpp src/dts/height.cpp)
ooa_stream_module(transport src/transport/iec61937.cpp src/transport/truehd_mat.cpp
    src/transport/dts_hd_burst.cpp)
target_link_libraries(ooa_transport PRIVATE ooa_dts)

# Reuse the exact backend already selected for E-AC-3 and IAMF/AAC.
# Prefixes predating DCA still support inspection and transport.
if(TARGET ooa_ffmpeg_dependencies)
    string(JSON ooa_codecs GET "${ooa_backend_manifest}" configure)
    if(ooa_codecs MATCHES "\"--enable-decoder=dca\"")
        ooa_stream_module(dts_decoder src/dts/decoder.cpp)
        target_link_libraries(ooa_dts_decoder PRIVATE ooa_dts ooa_ffmpeg_dependencies)
    endif()
endif()

if(APPLE)
    add_executable(ooa_hdmi tools/ooa_hdmi.cpp)
    target_compile_features(ooa_hdmi PRIVATE cxx_std_20)
    target_link_libraries(ooa_hdmi PRIVATE "-framework CoreAudio")
    set_target_properties(ooa_hdmi PROPERTIES CXX_EXTENSIONS OFF)
endif()

# The C boundary has its own soname, exports and opt-in installation component.
add_library(ooa_transport_host SHARED src/transport/host.cpp)
target_link_libraries(ooa_transport_host PRIVATE ooa_transport)
target_compile_definitions(ooa_transport_host PRIVATE OOA_TRANSPORT_BUILD_SHARED)
target_include_directories(ooa_transport_host PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
set_target_properties(ooa_transport_host PROPERTIES CXX_EXTENSIONS OFF
    EXPORT_NAME transport_host SOVERSION 1 VERSION 1.0.0)
if(APPLE)
    target_link_options(ooa_transport_host PRIVATE "LINKER:-exported_symbol,_ooa_transport_get_api")
elseif(UNIX)
    set(ooa_transport_map "${CMAKE_CURRENT_LIST_DIR}/transport.map")
    target_link_options(ooa_transport_host PRIVATE "LINKER:--version-script=${ooa_transport_map}")
    set_property(TARGET ooa_transport_host APPEND PROPERTY LINK_DEPENDS "${ooa_transport_map}")
endif()
install(TARGETS ooa_transport_host EXPORT OOATransportTargets
    COMPONENT transport EXCLUDE_FROM_ALL)
install(FILES include/ooa/transport.h DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/ooa"
    COMPONENT transport EXCLUDE_FROM_ALL)
install(EXPORT OOATransportTargets NAMESPACE OOA:: FILE OOATransportConfig.cmake
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/OOATransport" COMPONENT transport EXCLUDE_FROM_ALL)
install(FILES LICENSE docs/TRANSPORT_API.md DESTINATION "${CMAKE_INSTALL_DATADIR}/OOATransport"
    COMPONENT transport EXCLUDE_FROM_ALL)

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
    foreach(suite IN ITEMS iec61937 truehd_mat dts_hd_burst)
        ooa_stream_test(${suite} ooa_transport)
    endforeach()
    ooa_stream_test(hdmi_formats ooa)
    if(TARGET ooa_dts_decoder)
        ooa_stream_test(dts_decoder ooa_dts_decoder)
        ooa_stream_test(codec_workers ooa_dts_decoder)
        target_link_libraries(ooa_codec_workers_tests PRIVATE ooa_eac3_backend)
    endif()

    add_executable(ooa_transport_host_tests tests/transport_host_tests.c)
    target_compile_features(ooa_transport_host_tests PRIVATE c_std_11)
    target_link_libraries(ooa_transport_host_tests PRIVATE ooa_transport_host)
    if(OOA_ENABLE_SANITIZERS)
        target_compile_options(ooa_transport_host_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(ooa_transport_host_tests PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME ooa.transport_host COMMAND ooa_transport_host_tests
        "${PROJECT_SOURCE_DIR}/tests/c_api_mono.ac3" "${PROJECT_SOURCE_DIR}/tests/c_api_room.ec3")
endif()
