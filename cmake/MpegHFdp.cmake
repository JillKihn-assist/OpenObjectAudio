# SPDX-License-Identifier: Apache-2.0
set(OOA_MPEGH_FDP "" CACHE FILEPATH "Local ia_core_coder_rom.c for MPEG-H frequency-domain prediction")

if(NOT "${OOA_MPEGH_FDP}" STREQUAL "")
    if(NOT TARGET ooa_mpegh_fd)
        message(FATAL_ERROR "OOA_MPEGH_FDP requires the MPEG-H FD decoder (streams, AAC and KISS FFT)")
    endif()
    if(NOT Python3_Interpreter_FOUND)
        find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
    endif()
    set(ooa_fdp_generator "${PROJECT_SOURCE_DIR}/tools/extract_mpegh_fdp.py")
    set(ooa_fdp_output "${CMAKE_CURRENT_BINARY_DIR}/generated/mpegh-fdp")
    execute_process(COMMAND "${Python3_EXECUTABLE}" -B "${ooa_fdp_generator}" "${OOA_MPEGH_FDP}" "${ooa_fdp_output}"
        COMMAND_ERROR_IS_FATAL ANY)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${OOA_MPEGH_FDP}" "${PROJECT_SOURCE_DIR}/third_party/mpegh-fdp/pinned.json"
        "${ooa_fdp_generator}" "${PROJECT_SOURCE_DIR}/tools/extract_etsi_tables.py"
        "${ooa_fdp_output}/ooa_mpegh_fdp.hpp")
    target_include_directories(ooa_mpegh_fd PUBLIC "$<BUILD_INTERFACE:${ooa_fdp_output}>")
    target_compile_definitions(ooa_mpegh_fd PUBLIC "$<BUILD_INTERFACE:OOA_HAVE_MPEGH_FDP>")
endif()
