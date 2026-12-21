# SPDX-License-Identifier: Apache-2.0
set(OOA_MPEGH_HOA_NODES "" CACHE FILEPATH "Local Fliege 900.txt for MPEG-H HOA direction decoding")

function(ooa_mpegh_hoa_nodes target)
    if(OOA_MPEGH_HOA_NODES STREQUAL "")
        return()
    endif()
    if(NOT TARGET ${target})
        message(FATAL_ERROR "OOA_MPEGH_HOA_NODES requires the MPEG-H FD decoder (streams, AAC and KISS FFT)")
    endif()
    if(NOT Python3_Interpreter_FOUND)
        find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
    endif()
    set(root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/..")
    set(generator "${root}/tools/extract_mpegh_hoa_nodes.py")
    set(output "${CMAKE_CURRENT_BINARY_DIR}/generated/mpegh-hoa")
    execute_process(COMMAND "${Python3_EXECUTABLE}" -B "${generator}" "${OOA_MPEGH_HOA_NODES}" "${output}"
        COMMAND_ERROR_IS_FATAL ANY)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${OOA_MPEGH_HOA_NODES}" "${root}/third_party/mpegh-hoa/pinned.json"
        "${generator}" "${root}/tools/extract_etsi_tables.py" "${output}/ooa_mpegh_hoa_nodes.hpp")
    target_include_directories(${target} PRIVATE "${output}")
    target_compile_definitions(${target} PUBLIC "$<BUILD_INTERFACE:OOA_HAVE_MPEGH_HOA_DIRECTIONS>")
endfunction()
