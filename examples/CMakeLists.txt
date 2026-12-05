cmake_minimum_required(VERSION 3.20)
project(OpenObjectAudioExamples LANGUAGES C)

find_package(OpenObjectAudio 0.2.0 EXACT CONFIG REQUIRED)

foreach(example IN ITEMS decode render iamf_player)
    add_executable(ooa_c_${example} c_${example}.c)
    target_compile_features(ooa_c_${example} PRIVATE c_std_11)
    set_target_properties(ooa_c_${example} PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(ooa_c_${example} PRIVATE OOA::ooa)
endforeach()
