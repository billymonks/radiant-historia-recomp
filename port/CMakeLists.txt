cmake_minimum_required(VERSION 3.16)
project(rh_port C)

# Portable core is C99 so it can also build for the Dreamcast (SH-4, KallistiOS GCC).
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(RH_REPO_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(RH_DATA_DIR "" CACHE PATH "ROM file root (folder holding Data/) used by the Data.bin test")

if(MSVC)
  add_compile_options(/W3 /utf-8)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
else()
  add_compile_options(-Wall -Wextra -Wno-unused-parameter)
endif()

# ---- Portable core: no OS or backend dependencies ----

# Data.bin file layer, compositor, small helpers.
add_library(rh_port_base STATIC
  core/compositor.c
  core/databin.c
  core/util.c
)
target_include_directories(rh_port_base PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)
# The PC's runtime settings (port/include/port/platform.h): the Dreamcast's Makefile leaves it out.
target_compile_definitions(rh_port_base PUBLIC PORT_PC)

# Runtime (frame loop, V-blank) and the NitroSDK shims. Needs a backend (Platform_*).
add_library(rh_port_runtime STATIC
  core/port.c
  core/nitro_fs.c
  core/nitro_input.c
  core/nitro_os.c
)
target_link_libraries(rh_port_runtime PUBLIC rh_port_base)

# ---- PC backend: SDL2 ----

option(RH_FETCH_SDL2 "Download the official SDL2 development package if SDL2 is not installed" ${WIN32})

find_package(SDL2 CONFIG QUIET)
if(NOT SDL2_FOUND AND RH_FETCH_SDL2)
  if(NOT WIN32)
    message(FATAL_ERROR "Install SDL2 development files (e.g. libsdl2-dev) and re-run CMake.")
  endif()
  include(FetchContent)
  set(RH_SDL2_VERSION 2.30.9)
  FetchContent_Declare(sdl2_vc
    URL https://github.com/libsdl-org/SDL/releases/download/release-${RH_SDL2_VERSION}/SDL2-devel-${RH_SDL2_VERSION}-VC.zip
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  )
  FetchContent_MakeAvailable(sdl2_vc)
  set(SDL2_DIR ${sdl2_vc_SOURCE_DIR}/cmake)
  find_package(SDL2 CONFIG REQUIRED)
elseif(NOT SDL2_FOUND)
  find_package(SDL2 REQUIRED)
endif()

add_library(rh_port_sdl2 STATIC sdl2/sdl_platform.c sdl2/gl_api.c sdl2/png_write.c)
target_link_libraries(rh_port_sdl2 PUBLIC rh_port_base SDL2::SDL2)

# The Vulkan renderer (sdl2/vk_core.c, sdl2/vk_gpu.c): built where the Vulkan headers are (the
# Vulkan SDK or a system package); the library itself is loaded at run time, and rh_pc
# without it has the OpenGL and software renderers alone. Its shaders are sdl2/vk_spv.h
# (tools/vk_shaders.py), kept in the repository.
option(RH_VULKAN "Build the Vulkan renderer" ON)
set(RH_VULKAN_ON OFF)
if(RH_VULKAN)
  find_package(Vulkan QUIET)
  if(Vulkan_INCLUDE_DIRS)
    set(RH_VULKAN_ON ON)
    target_sources(rh_port_sdl2 PRIVATE sdl2/vk_core.c)
    target_compile_definitions(rh_port_sdl2 PUBLIC RH_VULKAN)
    target_compile_definitions(rh_port_runtime PRIVATE RH_VULKAN) # the renderer hotkey's round
    target_include_directories(rh_port_sdl2 PUBLIC ${Vulkan_INCLUDE_DIRS})
  else()
    message(STATUS "Vulkan headers not found: rh_pc without the Vulkan renderer")
  endif()
endif()

# The Direct3D 11 renderer (Windows): sdl2/dx_core.cpp under the Vulkan renderer's layer, so
# it is built where that is (the Vulkan headers give the layer its types; nothing of Vulkan
# is needed to run it). Its shaders are sdl2/dx_dxbc.h (tools/vk_shaders.py), kept in the
# repository.
option(RH_D3D "Build the Direct3D 11 renderer" ON)
set(RH_D3D_ON OFF)
if(RH_D3D AND WIN32 AND RH_VULKAN_ON)
  enable_language(CXX)
  set(RH_D3D_ON ON)
  target_sources(rh_port_sdl2 PRIVATE sdl2/dx_core.cpp)
  target_compile_definitions(rh_port_sdl2 PUBLIC RH_D3D)
  target_compile_definitions(rh_port_runtime PRIVATE RH_D3D)
  target_link_libraries(rh_port_sdl2 PUBLIC d3d11 dxgi)
endif()

# Face buttons as on an Xbox pad (labels A bottom, B right, X left, Y top): A and B by label,
# the game's X (camp) on the top button and its Y (sword) on the left one, with the game's X/Y
# badges and texts relabelled to match (rt/xbox_buttons.c). Off: positional (Nintendo layout).
# A setting (xbox_buttons in rh_port.ini, the launcher's controls); this is its default.
option(RH_XBOX_BUTTONS "Xbox face-button layout and labels by default" OFF)
if(RH_XBOX_BUTTONS)
  target_compile_definitions(rh_port_runtime PRIVATE PORT_XBOX_BUTTONS_DEFAULT)
endif()

# ---- Demo ----

add_executable(rh_demo demo/main.c demo/g2d_decode.c)
target_link_libraries(rh_demo PRIVATE rh_port_runtime rh_port_sdl2)
if(WIN32)
  add_custom_command(TARGET rh_demo POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:SDL2::SDL2> $<TARGET_FILE_DIR:rh_demo>
  )
endif()

# ---- Tests ----

enable_testing()

add_executable(test_compositor tests/test_compositor.c)
target_link_libraries(test_compositor PRIVATE rh_port_base)
add_test(NAME compositor COMMAND test_compositor)

add_executable(databin_list tests/databin_list.c)
target_link_libraries(databin_list PRIVATE rh_port_base)

find_package(Python3 COMPONENTS Interpreter)
if(RH_DATA_DIR AND Python3_FOUND)
  add_test(NAME databin_vs_python
    COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_databin.py
            $<TARGET_FILE:databin_list> ${RH_DATA_DIR}/Data
  )
else()
  message(STATUS "Data.bin test disabled: set -DRH_DATA_DIR=<ROM file root> to enable it")
endif()

# ---- PC runtime: translated game code on the DS hardware model ----
# The translated code is generated from the user's ROM (tools/recomp/recomp.py) into
# build/recomp and is never committed. Re-run CMake after regenerating it.

# RH_GAME_MODULE (a release's build, docs/build_from_rom.md): rh_pc holds no translated code
# and needs none to build. It loads the code as a game module, which it makes on the player's
# machine from their ROM with the game_build folder `--target dist` puts beside it. Off (the
# default, and the Dreamcast's only way): the translated code is linked in, as below.
option(RH_GAME_MODULE "rh_pc without translated code: it builds a game module from the player's ROM" OFF)
set(RH_TCC_DIR "" CACHE PATH "A TinyCC (the folder holding tcc.exe) to put in a release's game_build")
set(RH_DIST_ROM "" CACHE STRING "ROMs (;-separated) whose translations' SHA-1s a release's game_build records")

set(RH_RECOMP_DIR ${RH_REPO_ROOT}/build/recomp CACHE PATH "Output of tools/recomp/recomp.py")
set(RH_ROM ${RH_REPO_ROOT}/baserom.nds CACHE FILEPATH "The Radiant Historia (USA) ROM the game code is translated from")
if(NOT RH_GAME_MODULE AND NOT EXISTS ${RH_RECOMP_DIR}/sources.txt AND EXISTS ${RH_ROM})
  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_FOUND)
    message(STATUS "Translating game code into ${RH_RECOMP_DIR}")
    execute_process(COMMAND ${Python3_EXECUTABLE} ${RH_REPO_ROOT}/tools/recomp/recomp.py --rom ${RH_ROM} --out ${RH_RECOMP_DIR})
  endif()
endif()

if(RH_GAME_MODULE OR EXISTS ${RH_RECOMP_DIR}/sources.txt)

  # the tv layer (port/tv): re-run CMake after adding a file there
  file(GLOB RH_TV_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/tv/*.c)
  set(RH_HW_SOURCES hw/state.c hw/vram.c hw/gpu2d.c hw/gpu3d.c hw/parallel.c hw/sound.c hw/spi.c
      hw/rtc.c hw/backup.c)

  if(NOT RH_GAME_MODULE)
    file(STRINGS ${RH_RECOMP_DIR}/sources.txt RH_RECOMP_NAMES)
    set(RH_RECOMP_SOURCES "")
    foreach(n ${RH_RECOMP_NAMES})
      list(APPEND RH_RECOMP_SOURCES ${RH_RECOMP_DIR}/${n})
    endforeach()
    add_library(rh_recomp STATIC ${RH_RECOMP_SOURCES})
    target_include_directories(rh_recomp PRIVATE rt hw ${CMAKE_CURRENT_SOURCE_DIR}/include)
    if(MSVC)
      target_compile_options(rh_recomp PRIVATE /bigobj /W0 /MP)
    else()
      target_compile_options(rh_recomp PRIVATE -w)
    endif()
  endif()

  # ---- The launcher and menus (Dear ImGui, fetched) ----
  enable_language(CXX)
  set(CMAKE_CXX_STANDARD 11)
  include(FetchContent)
  FetchContent_Declare(imgui
    URL https://github.com/ocornut/imgui/archive/refs/tags/v1.91.8.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  )
  FetchContent_MakeAvailable(imgui)
  add_library(rh_imgui STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl2.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_sdlrenderer2.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp
  )
  target_include_directories(rh_imgui PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
  target_compile_definitions(rh_imgui PUBLIC IMGUI_DISABLE_OBSOLETE_FUNCTIONS)
  if(RH_VULKAN_ON)
    target_sources(rh_imgui PRIVATE ${imgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp)
    target_compile_definitions(rh_imgui PUBLIC VK_NO_PROTOTYPES)
    target_include_directories(rh_imgui PUBLIC ${Vulkan_INCLUDE_DIRS})
  endif()
  if(RH_D3D_ON)
    target_sources(rh_imgui PRIVATE ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp)
  endif()
  target_link_libraries(rh_imgui PUBLIC SDL2::SDL2)

  add_library(rh_frontend STATIC frontend/frontend.cpp frontend/rom.c frontend/states.c frontend/gamebuild.c frontend/lang.c)
  target_include_directories(rh_frontend PRIVATE sdl2)
  if(RH_GAME_MODULE)
    target_compile_definitions(rh_frontend PRIVATE RH_GAME_MODULE)
    target_sources(rh_frontend PRIVATE translate/translate.cpp) # the translator (tools/recomp in C++)
  endif()
  target_link_libraries(rh_frontend PRIVATE rh_imgui rh_port_runtime rh_port_sdl2)
  # the launcher's version line: the commit the build was configured at
  execute_process(COMMAND git describe --always --dirty WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
                  OUTPUT_VARIABLE RH_PC_VERSION OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  if(RH_PC_VERSION)
    target_compile_definitions(rh_frontend PRIVATE RH_PC_VERSION="${RH_PC_VERSION}")
  endif()
  if(WIN32)
    target_link_libraries(rh_frontend PRIVATE comdlg32)
  endif()

  set(RH_PC_EXTRA "")
  if(MSVC)
    # The process's code page is UTF-8, so paths with any characters open with fopen.
    set(RH_PC_EXTRA frontend/rh_pc.manifest)
  endif()
  add_executable(rh_pc rt/main.c rt/interp.c rt/cpu.c rt/bus.c rt/io.c rt/sched.c rt/boot.c rt/hle.c rt/natives_lib.c rt/natives_game.c rt/g3d_interp.c rt/tv.c ${RH_TV_SOURCES} rt/savestate.c rt/xbox_buttons.c sdl2/gl_gpu.c sdl2/gpu_shared.c ${RH_HW_SOURCES} ${RH_PC_EXTRA})
  target_include_directories(rh_pc PRIVATE rt hw sdl2 frontend)
  if(RH_VULKAN_ON)
    # FSR 3 / 4: AMD's FSR API (third_party/ffx_api: its headers). The code is AMD's signed
    # libraries, loaded at run time from beside rh_pc: RH_FSR_DIR names the folder of the FSR
    # SDK that holds them (Kits/FidelityFX/signedbin), and they are then copied beside rh_pc
    # and into the release. Without them rh_pc has FSR 1 alone.
    target_sources(rh_pc PRIVATE sdl2/vk_gpu.c sdl2/vk_fsr.cpp)
    target_include_directories(rh_pc PRIVATE third_party/ffx_api)
    set(RH_FSR_DIR "" CACHE PATH "Folder with AMD's signed FSR libraries (amd_fidelityfx_loader_vk.dll, amd_fidelityfx_upscaler_vk.dll)")
    set(RH_FSR_FILES "")
    if(NOT RH_FSR_DIR AND EXISTS ${RH_REPO_ROOT}/build/fsr_sdk/sdk/FidelityFX-SDK-2.4.0/Kits/FidelityFX/signedbin/amd_fidelityfx_loader_vk.dll)
      set(RH_FSR_DIR ${RH_REPO_ROOT}/build/fsr_sdk/sdk/FidelityFX-SDK-2.4.0/Kits/FidelityFX/signedbin CACHE PATH "" FORCE)
    endif()
    if(WIN32 AND RH_FSR_DIR AND EXISTS ${RH_FSR_DIR}/amd_fidelityfx_loader_vk.dll AND EXISTS ${RH_FSR_DIR}/amd_fidelityfx_upscaler_vk.dll)
      set(RH_FSR_FILES ${RH_FSR_DIR}/amd_fidelityfx_loader_vk.dll ${RH_FSR_DIR}/amd_fidelityfx_upscaler_vk.dll)
      add_custom_command(TARGET rh_pc POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${RH_FSR_FILES} $<TARGET_FILE_DIR:rh_pc>
        VERBATIM)
    else()
      message(STATUS "AMD's FSR libraries not found (RH_FSR_DIR): rh_pc with FSR 1 alone")
    endif()
  endif()
  # The X/Y relabelling is always built; the xbox_buttons setting switches it (rt_xbox_buttons).
  # The hardware renderer (sdl2/gl_gpu.c, OpenGL 3.3) is chosen at run time beside the software one.
  # RT_ROM_TRIMMED: the player's ROM may be cut to its data, as a fan translation's patcher
  # makes it. RT_ROM_PATCHED: it may be an image of game_data/variants.txt. Always on here; the
  # Dreamcast sets both from the image it is built with.
  target_compile_definitions(rh_pc PRIVATE PORT_XBOX_BUTTONS RH_FRONTEND RH_HW_RENDERER RT_ROM_TRIMMED RT_ROM_PATCHED)
  target_link_libraries(rh_pc PRIVATE rh_frontend rh_port_runtime rh_port_sdl2)
  if(RH_GAME_MODULE)
    target_sources(rh_pc PRIVATE rt/module.c)
    target_compile_definitions(rh_pc PRIVATE RH_GAME_MODULE RT_MODULE_HOST)
    if(NOT WIN32)
      target_link_libraries(rh_pc PRIVATE ${CMAKE_DL_LIBS})
    endif()
  else()
    target_link_libraries(rh_pc PRIVATE rh_recomp)
  endif()
  # The native check (port/rt/native_check.c, docs/pc_runtime.md): rh_pc that can run a native
  # and the translated code it stands in for on the same call and compare them (RH_NATIVE_CHECK
  # at run time). g3d_interp.c's natives are built for it (RT_G3D_CHECK); without the
  # variable they decline, as in the usual build. For a build folder of its own.
  option(RH_NATIVE_CHECK "rh_pc with the native check (a developer's build)" OFF)
  if(RH_NATIVE_CHECK)
    if(RH_GAME_MODULE)
      message(FATAL_ERROR "RH_NATIVE_CHECK needs the translated code linked in (RH_GAME_MODULE=OFF)")
    endif()
    target_sources(rh_pc PRIVATE rt/native_check.c)
    target_compile_definitions(rh_pc PRIVATE RT_NATIVE_CHECK RT_G3D_CHECK)
    target_compile_definitions(rh_recomp PRIVATE RT_NATIVE_CHECK RT_NCHK_SITES)
  endif()
  if(MSVC)
    target_compile_options(rh_pc PRIVATE /MP)
  endif()
  if(WIN32)
    add_custom_command(TARGET rh_pc POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:SDL2::SDL2> $<TARGET_FILE_DIR:rh_pc>
    )
  endif()
  # `--target dist`: only the files a player needs, in build/port/dist (emptied first), so
  # the tests, tools and libraries the build leaves beside rh_pc are never shipped.
  set(RH_DIST_DIR ${CMAKE_CURRENT_BINARY_DIR}/dist)
  set(RH_DIST_FILES $<TARGET_FILE:rh_pc>)
  if(WIN32)
    list(APPEND RH_DIST_FILES $<TARGET_FILE:SDL2::SDL2>)
  endif()
  list(APPEND RH_DIST_FILES ${RH_FSR_FILES})
  # The licenses of everything in the release, in its licenses folder
  set(RH_DIST_LICENSES "")
  function(rh_dist_license file name)
    if(NOT EXISTS ${file})
      message(FATAL_ERROR "A release needs the license ${file}")
    endif()
    list(APPEND RH_DIST_LICENSES COMMAND ${CMAKE_COMMAND} -E copy ${file} ${RH_DIST_DIR}/licenses/${name})
    set(RH_DIST_LICENSES ${RH_DIST_LICENSES} PARENT_SCOPE)
  endfunction()
  rh_dist_license(${CMAKE_CURRENT_SOURCE_DIR}/third_party/notices.txt README.txt)
  rh_dist_license(${RH_REPO_ROOT}/LICENSE recomp.txt)
  rh_dist_license(${CMAKE_CURRENT_SOURCE_DIR}/third_party/fsr1/license.txt fsr1.txt)
  rh_dist_license(${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffx_api/LICENSE.md fidelityfx_api.md)
  rh_dist_license(${CMAKE_CURRENT_SOURCE_DIR}/third_party/tinycc/COPYING tinycc.txt)
  if(RH_GAME_MODULE AND RH_TCC_DIR) # the LGPL asks for the source beside the program
    set(RH_TCC_SOURCE ${CMAKE_CURRENT_BINARY_DIR}/tcc-0.9.27.tar.bz2)
    file(DOWNLOAD https://download.savannah.gnu.org/releases/tinycc/tcc-0.9.27.tar.bz2 ${RH_TCC_SOURCE}
      EXPECTED_HASH SHA256=de23af78fca90ce32dff2dd45b3432b2334740bb9bb7b05bf60fdbfc396ceb9c)
    rh_dist_license(${RH_TCC_SOURCE} tcc-0.9.27.tar.bz2)
  endif()
  if(imgui_SOURCE_DIR)
    rh_dist_license(${imgui_SOURCE_DIR}/LICENSE.txt imgui.txt)
  endif()
  if(sdl2_vc_SOURCE_DIR)
    rh_dist_license(${sdl2_vc_SOURCE_DIR}/COPYING.txt SDL2.txt)
  endif()
  # With RH_GAME_MODULE also the game_build folder the program makes its game module with
  # (tools/recomp/build_game.py bundle): the headers a module is compiled against, the
  # translator's data and, when RH_TCC_DIR names it, the compiler a player then need not have.
  set(RH_DIST_BUNDLE "")
  if(RH_GAME_MODULE)
    if(NOT Python3_FOUND)
      message(FATAL_ERROR "RH_GAME_MODULE: Python 3 is needed to write the release's game_build folder")
    endif()
    set(RH_DIST_BUNDLE COMMAND Python3::Interpreter ${RH_REPO_ROOT}/tools/recomp/build_game.py bundle
                               --out ${RH_DIST_DIR}/game_build)
    if(RH_TCC_DIR)
      list(APPEND RH_DIST_BUNDLE --tcc ${RH_TCC_DIR})
    endif()
    foreach(rom IN LISTS RH_DIST_ROM)
      list(APPEND RH_DIST_BUNDLE --rom ${rom})
    endforeach()
  endif()
  add_custom_target(dist
    COMMAND ${CMAKE_COMMAND} -E rm -rf ${RH_DIST_DIR}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${RH_DIST_DIR}/licenses
    COMMAND ${CMAKE_COMMAND} -E copy ${RH_DIST_FILES} ${RH_DIST_DIR}
    ${RH_DIST_LICENSES}
    ${RH_DIST_BUNDLE}
    DEPENDS rh_pc
    COMMENT "Release files in ${RH_DIST_DIR}"
    VERBATIM
  )
  # Save states resume the game exactly (needs the ROM; about 2.5 minutes).
  set(RH_TEST_ROM "" CACHE FILEPATH "ROM for the save-state replay test (port/tests/check_savestate.py)")
  if(RH_TEST_ROM AND Python3_FOUND)
    add_test(NAME savestate_replay
      COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_savestate.py
              $<TARGET_FILE:rh_pc> ${RH_TEST_ROM} --work ${CMAKE_CURRENT_BINARY_DIR}/savestate_test
    )
  endif()
else()
  message(STATUS "rh_pc disabled: no translated code (run tools/recomp/recomp.py)")
endif()

# ---- Hardware model tests (no game data needed) ----

add_executable(test_gpu2d hw/tests/test_gpu2d.c hw/gpu2d.c hw/vram.c hw/state.c)
target_include_directories(test_gpu2d PRIVATE hw ${CMAKE_CURRENT_SOURCE_DIR}/include)
add_test(NAME hw_gpu2d COMMAND test_gpu2d)

add_executable(test_gpu3d hw/tests/test_gpu3d.c hw/gpu3d.c hw/parallel.c hw/state.c)
target_include_directories(test_gpu3d PRIVATE hw ${CMAKE_CURRENT_SOURCE_DIR}/include)
add_test(NAME hw_gpu3d COMMAND test_gpu3d)

add_executable(test_devices hw/tests/test_devices.c hw/sound.c hw/spi.c hw/rtc.c hw/backup.c hw/state.c)
target_include_directories(test_devices PRIVATE hw ${CMAKE_CURRENT_SOURCE_DIR}/include)
add_test(NAME hw_devices COMMAND test_devices ${CMAKE_CURRENT_BINARY_DIR})

find_package(Threads)
if(Threads_FOUND)
  target_link_libraries(test_gpu3d PRIVATE Threads::Threads)
  if(TARGET rh_pc)
    target_link_libraries(rh_pc PRIVATE Threads::Threads)
  endif()
endif()

if(NOT MSVC)
  target_link_libraries(test_gpu3d PRIVATE m)
  target_link_libraries(test_devices PRIVATE m)
  if(TARGET rh_pc)
    target_link_libraries(rh_pc PRIVATE m)
  endif()
endif()
