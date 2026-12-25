cmake_minimum_required(VERSION 3.21)
project(TLOTR_TTA_Recomp LANGUAGES CXX)

# The Lord of the Rings: The Third Age (NTSC-U, SLUS-21027) on BozoEngine: the game's EE code recompiled by
# bozo-recomp, every library and kernel call answered natively by the engine's runtime. No PS2 hardware model.
# The ELF comes from the player's own disc (scripts/extract_iso.sh puts it in game/).

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

set(TTA_GAME_DIR "${CMAKE_SOURCE_DIR}/game" CACHE PATH "User-owned extracted disc files")
set(TTA_ELF_NAME "SLUS_210.27" CACHE STRING "The disc's boot executable, in TTA_GAME_DIR (SLUS_210.27: USA, SLES_528.03: German)")
set(TTA_ISO "${CMAKE_SOURCE_DIR}/Lord of the Rings, The - The Third Age (USA).iso" CACHE FILEPATH
    "User-owned NTSC-U disc image")
# BozoEngine: the release cmake/bozo_engine.json pins, fetched into BozoEngine/ (cmake/bozo_engine_fetch.cmake), unless
# BOZO_ENGINE_DIR names another tree (development: a BozoEngine checkout).
set(BOZO_ENGINE_DIR "" CACHE PATH "BozoEngine's source tree (default: the release cmake/bozo_engine.json pins, in BozoEngine/)")
if(NOT BOZO_ENGINE_DIR OR BOZO_ENGINE_DIR STREQUAL "${CMAKE_SOURCE_DIR}/BozoEngine")
  include("${CMAKE_SOURCE_DIR}/cmake/bozo_engine_fetch.cmake")
  set(BOZO_ENGINE_DIR "${bozo_engine_tree}")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/cmake/bozo_engine.json")
endif()
option(TTA_WINDOW "Build the SDL3 native game window (tta) next to tta-headless" ON)
option(TTA_GUI_SUBSYSTEM "tta.exe without a console window (the release's build, tools/tta_build.py)" OFF)
set(BOZO_APP ${TTA_WINDOW} CACHE BOOL "" FORCE)
set(BOZO_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(BOZO_REQUIRE_FFMPEG ON CACHE BOOL "The movies need native decoding" FORCE)
# The movies' decoder: the minimal static FFmpeg of scripts/build_ffmpeg.sh (MPEG-2 video only; build_runtime.sh
# builds it when missing), handed to BozoEngine as BOZO_FFMPEG_ROOT. Empty, or not built: the system's FFmpeg through
# pkg-config (on Windows MSYS2's, whose ~80 DLLs the post-link step below then copies next to the executables).
set(TTA_FFMPEG_ROOT "${CMAKE_SOURCE_DIR}/build/ffmpeg" CACHE PATH "Minimal static FFmpeg (scripts/build_ffmpeg.sh)")
if(TTA_FFMPEG_ROOT AND EXISTS "${TTA_FFMPEG_ROOT}/lib/libavcodec.a")
  set(BOZO_FFMPEG_ROOT "${TTA_FFMPEG_ROOT}" CACHE PATH "FFmpeg folder (include/, lib/) for libmpeg's decoder" FORCE)
  message(STATUS "TTA: the movies' FFmpeg from ${TTA_FFMPEG_ROOT} (static, MPEG-2 only)")
else()
  set(BOZO_FFMPEG_ROOT "" CACHE PATH "FFmpeg folder (include/, lib/) for libmpeg's decoder" FORCE)
endif()
add_subdirectory("${BOZO_ENGINE_DIR}" BozoEngine)
find_package(Python3 REQUIRED COMPONENTS Interpreter)

set(tta_elf ${TTA_GAME_DIR}/${TTA_ELF_NAME})
# Each release's executable has its own addresses, so its own symbol map.
if(TTA_ELF_NAME STREQUAL "SLUS_210.27")
  set(tta_symbols ${CMAKE_SOURCE_DIR}/recomp/tta_symbols.txt)
else()
  set(tta_symbols ${CMAKE_SOURCE_DIR}/recomp/tta_symbols_${TTA_ELF_NAME}.txt)
endif()
if(NOT EXISTS "${tta_symbols}")
  message(FATAL_ERROR "TTA: no symbol map for ${TTA_ELF_NAME} (${tta_symbols}): this release is not ported yet")
endif()
# And its own table of the addresses the port and the converters use (recomp/regions).
string(TOLOWER "${TTA_ELF_NAME}" tta_region)
set(tta_addresses ${CMAKE_SOURCE_DIR}/recomp/regions/${tta_region}.txt)
if(NOT EXISTS "${tta_addresses}")
  message(FATAL_ERROR "TTA: no address table for ${TTA_ELF_NAME} (${tta_addresses}): this release is not ported yet")
endif()
set(tta_gen ${CMAKE_BINARY_DIR}/tta_gen)
file(MAKE_DIRECTORY ${tta_gen})
file(GLOB tta_port_sources CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/runtime/tta_*.cpp)

# The table as the runtime's constants: tta_addresses.h (addr::) and tta_originals.h (orig::, the recompiled functions).
set(tta_addresses_gen ${CMAKE_BINARY_DIR}/tta_addresses_gen) # bozo-recomp clears tta_gen when it runs
file(GLOB tta_port_headers CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/runtime/tta_*.h)
add_custom_command(OUTPUT ${tta_addresses_gen}/stamp
  BYPRODUCTS ${tta_addresses_gen}/tta_addresses.h ${tta_addresses_gen}/tta_originals.h
  COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_SOURCE_DIR}/tools/tta_addresses.py ${tta_addresses} ${CMAKE_SOURCE_DIR}/runtime ${tta_addresses_gen}
  COMMAND ${CMAKE_COMMAND} -E touch ${tta_addresses_gen}/stamp
  DEPENDS ${tta_addresses} ${CMAKE_SOURCE_DIR}/tools/tta_addresses.py ${tta_port_sources} ${tta_port_headers}
  COMMENT "Writing the addresses of ${TTA_ELF_NAME}")
add_custom_target(tta_addresses_generate DEPENDS ${tta_addresses_gen}/stamp)

# The externals list: library and kernel functions named by the symbol map become stubs the runtime answers; every
# address the port registers (tools/tta_overrides_list.py scans runtime/) becomes an override.
set(tta_externals ${tta_gen}/tta_externals.txt)
add_custom_command(OUTPUT ${tta_externals}
  COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_SOURCE_DIR}/tools/tta_overrides_list.py ${CMAKE_SOURCE_DIR}/runtime ${tta_addresses} ${tta_gen}/tta_overrides.txt
  COMMAND bozo-externals ${tta_elf} ${tta_externals} --symbols ${tta_symbols} --overrides ${tta_gen}/tta_overrides.txt
  DEPENDS bozo-externals ${tta_elf} ${tta_symbols} ${CMAKE_SOURCE_DIR}/tools/tta_overrides_list.py
          ${CMAKE_SOURCE_DIR}/tools/tta_addresses.py ${tta_addresses} ${tta_port_sources}
  COMMENT "Listing the externals of ${TTA_ELF_NAME}")

set(tta_chunks 32)
set(tta_sources ${tta_gen}/tta_functions.h ${tta_gen}/tta_table.cpp)
math(EXPR tta_last "${tta_chunks} - 1")
foreach(i RANGE ${tta_last})
  if(i LESS 10)
    list(APPEND tta_sources ${tta_gen}/tta_00${i}.cpp)
  else()
    list(APPEND tta_sources ${tta_gen}/tta_0${i}.cpp)
  endif()
endforeach()
add_custom_command(OUTPUT ${tta_sources}
  COMMAND bozo-recomp ${tta_elf} ${tta_gen} --prefix tta --files ${tta_chunks} --no-comments --externals ${tta_externals}
          --symbols ${tta_symbols} --report ${tta_gen}/tta_report.txt
  DEPENDS bozo-recomp ${tta_elf} ${tta_externals} ${tta_symbols}
  COMMENT "Recompiling ${TTA_ELF_NAME}")
add_custom_target(tta_generate DEPENDS ${tta_sources})

add_library(tta_game STATIC ${tta_sources})
target_link_libraries(tta_game PUBLIC bozo_runtime_headers)
target_include_directories(tta_game PUBLIC ${tta_gen})
target_compile_options(tta_game PRIVATE -O1 -w -ffp-contract=off)

# EA's sound driver and LIBSD, statically compiled from the player's disc (docs/native-irx.md in BozoEngine).
set(tta_audio_gen ${CMAKE_BINARY_DIR}/tta_audio_gen)
set(tta_audio_outputs ${tta_audio_gen}/tta_audio_modules.h ${tta_audio_gen}/libsd_iop.cpp ${tta_audio_gen}/audiopf_iop.cpp)
add_custom_command(OUTPUT ${tta_audio_outputs}
  COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_SOURCE_DIR}/tools/tta_bozo_audio.py ${TTA_GAME_DIR} ${tta_audio_gen} ${BOZO_ENGINE_DIR} ${tta_addresses}
  DEPENDS ${TTA_GAME_DIR}/MODULES/LIBSD.IRX ${TTA_GAME_DIR}/MODULES/AUDIOPF.IRX ${CMAKE_SOURCE_DIR}/tools/tta_bozo_audio.py
          ${CMAKE_SOURCE_DIR}/tools/tta_addresses.py ${tta_addresses}
          ${BOZO_ENGINE_DIR}/tools/native_irx/relocate.py ${BOZO_ENGINE_DIR}/tools/native_irx/recompile.py
  COMMENT "Statically compiling EA's sound driver and LIBSD (strict mode)")
add_library(tta_audio_code OBJECT ${tta_audio_gen}/libsd_iop.cpp ${tta_audio_gen}/audiopf_iop.cpp)
target_link_libraries(tta_audio_code PRIVATE bozo_runtime_headers)
target_compile_options(tta_audio_code PRIVATE -O1 -w)

# TTA's VU0 microprograms as native C++, from the microcode in the player's ELF.
set(tta_vu0_gen ${CMAKE_BINARY_DIR}/tta_vu0_gen)
file(MAKE_DIRECTORY ${tta_vu0_gen})
set(tta_vu0_programs ${tta_vu0_gen}/tta_vu0_programs.cpp) # bozo-recomp clears tta_gen when it runs
add_custom_command(OUTPUT ${tta_vu0_programs}
  COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_SOURCE_DIR}/tools/tta_vu0_gen.py ${tta_elf} ${tta_vu0_programs} ${tta_addresses}
  DEPENDS ${tta_elf} ${CMAKE_SOURCE_DIR}/tools/tta_vu0_gen.py ${CMAKE_SOURCE_DIR}/tools/tta_addresses.py ${tta_addresses}
  COMMENT "Translating the VU0 microprograms")
add_custom_target(tta_vu0_generate DEPENDS ${tta_vu0_programs})

# The textures, converted once from the player's disc (tools/tta_textures.py): one file per texture id, read by the
# 2D and 3D draws (runtime/tta_2d.cpp). Never committed.
set(tta_textures ${CMAKE_BINARY_DIR}/textures)
add_custom_command(OUTPUT ${tta_textures}/index.txt
  COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_SOURCE_DIR}/tools/tta_textures.py ${TTA_GAME_DIR} ${tta_textures}
  DEPENDS ${tta_elf} ${CMAKE_SOURCE_DIR}/tools/tta_textures.py
  COMMENT "Converting the disc's textures (once, ~1 min)")
add_custom_target(tta_textures_generate DEPENDS ${tta_textures}/index.txt)
# The meshes (terrain, trees, static objects) converted the same way (tools/tta_meshes.py): one file per resource, the
# game's VIF packets turned into vertex batches once, never parsed at runtime (runtime/tta_3d.cpp).
set(tta_meshes ${CMAKE_BINARY_DIR}/meshes)
add_custom_command(OUTPUT ${tta_meshes}/index.txt
  COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_SOURCE_DIR}/tools/tta_meshes.py ${TTA_GAME_DIR} ${tta_meshes}
  DEPENDS ${tta_elf} ${CMAKE_SOURCE_DIR}/tools/tta_meshes.py ${CMAKE_SOURCE_DIR}/tools/tta_textures.py
          ${CMAKE_SOURCE_DIR}/tools/tta_addresses.py ${tta_addresses}
  COMMENT "Converting the disc's meshes (once, ~1 min)")
add_custom_target(tta_meshes_generate DEPENDS ${tta_meshes}/index.txt)

add_executable(tta-headless ${tta_port_sources} ${tta_vu0_programs} $<TARGET_OBJECTS:tta_audio_code>)
set_source_files_properties(${tta_vu0_programs} PROPERTIES COMPILE_OPTIONS "-O2;-ffp-contract=off;-frounding-math")
add_dependencies(tta-headless tta_addresses_generate tta_vu0_generate tta_textures_generate tta_meshes_generate)
target_link_libraries(tta-headless PRIVATE tta_game bozo_host)
target_include_directories(tta-headless PRIVATE ${tta_audio_gen} ${tta_addresses_gen})
set_source_files_properties(${CMAKE_SOURCE_DIR}/runtime/tta_audio.cpp PROPERTIES OBJECT_DEPENDS ${tta_audio_gen}/tta_audio_modules.h)
target_compile_definitions(tta-headless PRIVATE TTA_DEFAULT_ELF="${tta_elf}" TTA_DEFAULT_ISO="${TTA_ISO}"
                                                TTA_SYMBOL_MAP="${tta_symbols}" TTA_TEXTURE_DIR="${tta_textures}"
                                                TTA_MESH_DIR="${tta_meshes}")
if(MINGW)
  target_link_options(tta-headless PRIVATE -static)
endif()

# The game in a window (SDL3, OpenGL 3.3): the same port, the PC's pads and sound.
if(TTA_WINDOW)
  add_executable(tta ${tta_port_sources} ${tta_vu0_programs} $<TARGET_OBJECTS:tta_audio_code>)
  target_link_libraries(tta PRIVATE tta_game bozo_host bozo_app)
  add_dependencies(tta tta_addresses_generate tta_vu0_generate tta_textures_generate tta_meshes_generate)
  if(WIN32)
    # The window's icon (docs/branding/make_logo.py tta), the UTF-8 manifest and the version information.
    enable_language(RC)
    set_source_files_properties(runtime/app/tta.rc PROPERTIES OBJECT_DEPENDS
      "${CMAKE_SOURCE_DIR}/runtime/app/tta.ico;${CMAKE_SOURCE_DIR}/runtime/app/tta.manifest")
    target_sources(tta PRIVATE runtime/app/tta.rc)
    if(TTA_GUI_SUBSYSTEM)
      set_target_properties(tta PROPERTIES WIN32_EXECUTABLE TRUE)
    endif()
  endif()
  target_include_directories(tta PRIVATE ${tta_audio_gen} ${tta_addresses_gen})
  target_compile_definitions(tta PRIVATE TTA_WITH_WINDOW TTA_DEFAULT_ELF="${tta_elf}" TTA_DEFAULT_ISO="${TTA_ISO}"
                                         TTA_SYMBOL_MAP="${tta_symbols}" TTA_TEXTURE_DIR="${tta_textures}"
                                                TTA_MESH_DIR="${tta_meshes}")
  if(MINGW)
    target_link_options(tta PRIVATE -static)
  endif()
endif()

# MinGW with the system's FFmpeg (TTA_SYSTEM_FFMPEG=1, MSYS2's: everything else is linked static): its DLLs copied next
# to the executables after each link, so tta.exe starts from Explorer without MSYS2 on the PATH. With the minimal FFmpeg
# (build/ffmpeg) nothing is left to copy.
if(MINGW)
  get_filename_component(tta_toolchain_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
  foreach(exe tta-headless tta)
    if(TARGET ${exe})
      add_custom_command(TARGET ${exe} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -DEXE=$<TARGET_FILE:${exe}> -DSEARCH=${tta_toolchain_bin}
                -P ${CMAKE_SOURCE_DIR}/cmake/copy_runtime_dlls.cmake
        VERBATIM)
    endif()
  endforeach()
endif()
