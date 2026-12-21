# SPDX-License-Identifier: Apache-2.0
set(OOA_MPEGH_HOA_NODES "" CACHE FILEPATH "Local Fliege 900.txt for MPEG-H HOA direction decoding")
set(OOA_MPEGH_HOA_HUFFMAN "" CACHE FILEPATH "Local impeghd_hoa_rom.c for MPEG-H HOA Huffman vectors")

set(OOA_MPEGH_HOA_CODEBOOK "" CACHE FILEPATH "Local impeghd_hoa_rom.c for MPEG-H HOA vector codebooks")

function(ooa_mpegh_hoa_table target option table pin feature)
    if("${${option}}" STREQUAL "")
        return()
    endif()
    if(NOT TARGET ${target})
        message(FATAL_ERROR "${option} requires the MPEG-H FD decoder (streams, AAC and KISS FFT)")
    endif()
    if(NOT Python3_Interpreter_FOUND)
        find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
    endif()
    set(root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/..")
    set(generator "${root}/tools/extract_mpegh_hoa_${table}.py")
    set(output "${CMAKE_CURRENT_BINARY_DIR}/generated/mpegh-hoa")
    execute_process(COMMAND "${Python3_EXECUTABLE}" -B "${generator}" "${${option}}" "${output}"
        COMMAND_ERROR_IS_FATAL ANY)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${${option}}" "${root}/third_party/mpegh-hoa/${pin}.json"
        "${generator}" "${root}/tools/extract_etsi_tables.py" "${output}/ooa_mpegh_hoa_${table}.hpp")
    target_include_directories(${target} PUBLIC "$<BUILD_INTERFACE:${output}>")
    target_compile_definitions(${target} PUBLIC "$<BUILD_INTERFACE:OOA_HAVE_MPEGH_HOA_${feature}>")
endfunction()
