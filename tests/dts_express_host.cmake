# Build the same C11 client against the source tree and the installed C SDK.
function(ooa_express_host_test name library enabled)
    set(dir "${CMAKE_CURRENT_FUNCTION_LIST_DIR}")
    add_executable(ooa_dts_express_host_tests "${dir}/dts_express_host_tests.c")
    target_compile_features(ooa_dts_express_host_tests PRIVATE c_std_11)
    set_target_properties(ooa_dts_express_host_tests PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(ooa_dts_express_host_tests PRIVATE ${library})
    if(enabled)
        set(fixtures "${CMAKE_CURRENT_BINARY_DIR}/express-presentations")
        add_test(NAME "${name}_inputs" COMMAND "${Python3_EXECUTABLE}" -B
            "${dir}/dts_express_presentations.py" --write-fixtures "${fixtures}")
        set_tests_properties("${name}_inputs" PROPERTIES FIXTURES_SETUP express_inputs)
        add_test(NAME "${name}" COMMAND ooa_dts_express_host_tests "${fixtures}/express-pair.dts"
            "${fixtures}/express-surround.dts" "${fixtures}/express-stereo.dts")
        set_tests_properties("${name}" PROPERTIES FIXTURES_REQUIRED express_inputs)
    else()
        add_test(NAME "${name}" COMMAND ooa_dts_express_host_tests)
    endif()
endfunction()
