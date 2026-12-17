cmake_minimum_required(VERSION 3.10)

# Portable audio code for the PC and Dreamcast builds: CRI ADX decoding and a
# DS sound engine (SDAT/SSEQ/SBNK/SWAR). The core library is plain C99 with
# no platform dependencies; the CLIs only add stdio.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(rh_audio C)
endif()

option(RH_AUDIO_TOOLS "Build the adx2wav and sdat2wav tools" ON)

add_library(rh_audio STATIC
    src/adx.c
    src/sdat.c
    src/snd.c
)
target_include_directories(rh_audio PUBLIC include)
set_target_properties(rh_audio PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)

if(MSVC)
    target_compile_options(rh_audio PRIVATE /W4)
    target_compile_definitions(rh_audio PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(rh_audio PRIVATE -Wall -Wextra -pedantic)
    find_library(RH_AUDIO_LIBM m)
    if(RH_AUDIO_LIBM)
        target_link_libraries(rh_audio PUBLIC ${RH_AUDIO_LIBM})
    endif()
endif()

if(RH_AUDIO_TOOLS)
    foreach(tool adx2wav sdat2wav)
        add_executable(${tool} tools/${tool}.c tools/wav.c)
        target_link_libraries(${tool} PRIVATE rh_audio)
        set_target_properties(${tool} PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON)
        if(MSVC)
            target_compile_options(${tool} PRIVATE /W4)
            target_compile_definitions(${tool} PRIVATE _CRT_SECURE_NO_WARNINGS)
        else()
            target_compile_options(${tool} PRIVATE -Wall -Wextra)
        endif()
    endforeach()
endif()

option(RH_AUDIO_TESTS "Build the audio self-tests" ON)
if(RH_AUDIO_TESTS)
    enable_testing()
    add_executable(snd_selftest tests/snd_selftest.c)
    target_link_libraries(snd_selftest PRIVATE rh_audio)
    set_target_properties(snd_selftest PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON)
    if(MSVC)
        target_compile_definitions(snd_selftest PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif()
    add_test(NAME snd_selftest COMMAND snd_selftest)
endif()
