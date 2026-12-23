# The SDK's file CLI and the Core stream-tools package share a single
# front end. Keep the minimal Core SDK library-only for embedders.
if(TARGET ooa_cli)
    target_compile_definitions(ooa_cli PRIVATE OOA_FILE_COMMANDS)
    if(TARGET ooa_transport_host)
        install(TARGETS ooa_transport_host
            RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
            LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}" NAMELINK_SKIP
            ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}" EXCLUDE_FROM_ALL)
    endif()
elseif(TARGET ooa_streams)
    add_executable(ooa_cli examples/c_capabilities.c)
    target_compile_features(ooa_cli PRIVATE c_std_11 cxx_std_20)
    target_compile_definitions(ooa_cli PRIVATE OOA_CLI_CAPABILITIES)
    target_link_libraries(ooa_cli PRIVATE ooa_shared ${CMAKE_DL_LIBS})
    set_target_properties(ooa_cli PROPERTIES OUTPUT_NAME ooa CXX_EXTENSIONS OFF)
    ooa_tool_rpath(ooa_cli)
else()
    return()
endif()

target_sources(ooa_cli PRIVATE src/cli/entry.cpp)
target_compile_definitions(ooa_cli PRIVATE OOA_VERSION="${PROJECT_VERSION}")
target_link_libraries(ooa_cli PRIVATE ooa_truehd_probe_command ooa_truehd_decode_command ooa_truehd_seek_command)
if(TARGET ooa_truehd_render_command)
    target_compile_definitions(ooa_cli PRIVATE OOA_TRUEHD_RENDER_COMMAND)
    target_link_libraries(ooa_cli PRIVATE ooa_truehd_render_command)
endif()
if(TARGET ooa_streams_command)
    target_compile_definitions(ooa_cli PRIVATE OOA_STREAM_COMMANDS)
    target_link_libraries(ooa_cli PRIVATE ooa_streams_command ooa_hdmi_command)
    install(TARGETS ooa_cli ooa_shared ooa_transport_host COMPONENT stream-tools EXCLUDE_FROM_ALL)
endif()

if(BUILD_TESTING AND TARGET ooa_streams_command)
    add_test(NAME ooa.command_line COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/command_line.py" $<TARGET_FILE:ooa_cli>)
endif()
