cmake_minimum_required(VERSION 3.20)
project(OpenObjectAudioExamples LANGUAGES C)

find_package(OpenObjectAudio 0.2.0 EXACT CONFIG REQUIRED)
option(OOA_COPY_RUNTIME_DLLS "Copy the SDK DLL beside each Windows example" ON)

foreach(example IN ITEMS capabilities decode render iamf_player truehd dts)
    add_executable(ooa_c_${example} c_${example}.c)
    target_compile_features(ooa_c_${example} PRIVATE c_std_11)
    set_target_properties(ooa_c_${example} PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(ooa_c_${example} PRIVATE OOA::ooa)
    # Windows finds DLLs beside the program; elsewhere the build RPATH names the SDK's library directory.
    if(WIN32 AND OOA_COPY_RUNTIME_DLLS AND NOT CMAKE_VERSION VERSION_LESS 3.21)
        add_custom_command(TARGET ooa_c_${example} POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different $<TARGET_RUNTIME_DLLS:ooa_c_${example}>
                "$<TARGET_FILE_DIR:ooa_c_${example}>"
            COMMAND_EXPAND_LISTS)
    endif()
endforeach()

target_link_libraries(ooa_c_capabilities PRIVATE ${CMAKE_DL_LIBS})
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(ooa_c_capabilities PRIVATE _GNU_SOURCE)
endif()
