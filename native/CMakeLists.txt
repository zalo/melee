cmake_minimum_required(VERSION 3.25)
project(MeleeNative LANGUAGES C CXX)
option(MELEE_MIYOO_FLIP "Build the experimental Miyoo Flip EGL/DRM port" OFF)
if(MELEE_MIYOO_FLIP)
  if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT CMAKE_SYSTEM_PROCESSOR STREQUAL "aarch64")
    message(FATAL_ERROR "The Miyoo Flip build requires Linux AArch64")
  endif()
  add_compile_definitions(MELEE_MIYOO_FLIP)
endif()
if(APPLE)
  enable_language(OBJCXX)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_compile_definitions(_GNU_SOURCE)
  if(MELEE_MIYOO_FLIP)
    # No shared libm on the device build: the game's fighter physics call sinf/cosf/atan2f/sqrtf
    # hundreds of times per frame, and the CFWs ship different glibc versions whose libm differ in
    # the last bit (glibc 2.41 moved several binary32 functions to correctly rounded ones), which
    # desynced two devices in online play while their random sequences stayed identical. The
    # device targets link the build sysroot's libm.a instead (see the MELEE_MIYOO_FLIP target block).
    link_libraries(pthread)
  else()
    link_libraries(m pthread)
  endif()
  # Use Aurora's pinned static SQLite on every Linux host, as validated on the
  # ThinkPad. A runner's preinstalled SQLite must not change the bundle's ABI.
  set(CMAKE_DISABLE_FIND_PACKAGE_SQLite3 TRUE CACHE BOOL "Use pinned SQLite" FORCE)
endif()
include(CheckCCompilerFlag)
check_c_compiler_flag("-Wno-return-mismatch" MELEE_HAS_RETURN_MISMATCH_WARNING)
if(MELEE_HAS_RETURN_MISMATCH_WARNING)
  set(MELEE_RETURN_WARNING -Wno-return-mismatch)
else()
  set(MELEE_RETURN_WARNING -Wno-return-type)
endif()
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
get_filename_component(MELEE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
# Aurora is pinned because its native SDK ABI is part of the port: zalo/aurora-arm branch
# gles-direct-submission (upstream + the performance PR set + Flip platform hunks + GLES fast
# path), checked out by tools/bootstrap.py. A review build may point MELEE_AURORA_DIR at another
# checkout and pass its revision as MELEE_AURORA_EXPECTED_REV.
set(MELEE_AURORA_DIR "${MELEE_ROOT}/build/native-deps/aurora" CACHE PATH "Aurora source checkout")
set(MELEE_AURORA_EXPECTED_REV "f6275d6995cd4966cc993cc45a1530bafc2f297e" CACHE STRING "Expected Aurora revision")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tools/prepare_sdk.py")
execute_process(COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/prepare_sdk.py"
  "${CMAKE_CURRENT_BINARY_DIR}/sdk" "${MELEE_AURORA_DIR}" COMMAND_ERROR_IS_FATAL ANY)
file(GLOB_RECURSE GAME_SOURCES CONFIGURE_DEPENDS
  "${MELEE_ROOT}/src/melee/*.c" "${MELEE_ROOT}/src/sysdolphin/*.c")
# The game's text routines read Shift-JIS and the sources spell such strings as UTF-8 text, which the GameCube
# build converts before compiling. The files that have them are compiled from a copy with the bytes escaped.
set(MELEE_SJIS_TOOL "${CMAKE_CURRENT_SOURCE_DIR}/tools/sjis_literals.py")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${MELEE_SJIS_TOOL}")
execute_process(COMMAND "${Python3_EXECUTABLE}" "${MELEE_SJIS_TOOL}" --list
  "${MELEE_ROOT}/src/melee" "${MELEE_ROOT}/src/sysdolphin"
  OUTPUT_VARIABLE MELEE_SJIS_SOURCES OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
string(REPLACE "\n" ";" MELEE_SJIS_SOURCES "${MELEE_SJIS_SOURCES}")
foreach(source IN LISTS MELEE_SJIS_SOURCES)
  list(FIND GAME_SOURCES "${source}" index)
  if(index EQUAL -1)
    message(FATAL_ERROR "${source} has Shift-JIS literals but is not a game source")
  endif()
  file(RELATIVE_PATH relative "${MELEE_ROOT}" "${source}")
  set(converted "${CMAKE_CURRENT_BINARY_DIR}/sjis/${relative}")
  get_filename_component(source_directory "${source}" DIRECTORY)
  add_custom_command(OUTPUT "${converted}"
    COMMAND "${Python3_EXECUTABLE}" "${MELEE_SJIS_TOOL}" "${source}" "${converted}"
    DEPENDS "${source}" "${MELEE_SJIS_TOOL}" VERBATIM)
  list(REMOVE_AT GAME_SOURCES ${index})
  list(APPEND GAME_SOURCES "${converted}")
  # The copy's quoted includes are found beside the original.
  set_source_files_properties("${converted}" PROPERTIES INCLUDE_DIRECTORIES "${source_directory}")
endforeach()
# Rollback: the VI/XFB module is display state that Aurora's GX thread updates as frames are drawn;
# a rewind must never put it back (XFB status assertion / wait for a free XFB forever).
set_source_files_properties("${MELEE_ROOT}/src/sysdolphin/baselib/video.c" PROPERTIES COMPILE_DEFINITIONS MELEE_ROLLBACK_NO_SECTIONS)
add_library(melee_game OBJECT ${GAME_SOURCES})
target_include_directories(melee_game PRIVATE include "${MELEE_ROOT}/src" "${MELEE_ROOT}/libs/doldecomp/include" "${CMAKE_CURRENT_BINARY_DIR}/sdk")
target_compile_definitions(melee_game PRIVATE TARGET_PC MELEE_NATIVE BUILD_VERSION=0 VERSION_GALE01)
target_compile_options(melee_game PRIVATE -include "${CMAKE_CURRENT_SOURCE_DIR}/include/compat.h"
  "SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/include/rollback_sections.h"
  -g
  -fno-strict-aliasing -fgnu89-inline -ffp-contract=off -Wno-incompatible-pointer-types -Wno-int-conversion
  -Wno-deprecated-non-prototype -Wno-macro-redefined -Wno-pointer-sign
  ${MELEE_RETURN_WARNING})

find_package(Git REQUIRED)
find_package(Threads REQUIRED)
execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${MELEE_AURORA_DIR}" rev-parse HEAD
  OUTPUT_VARIABLE MELEE_AURORA_REV OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
if(NOT MELEE_AURORA_REV STREQUAL MELEE_AURORA_EXPECTED_REV)
  message(FATAL_ERROR "Unexpected Aurora revision ${MELEE_AURORA_REV} (expected ${MELEE_AURORA_EXPECTED_REV}). Run native/tools/bootstrap.py in a fresh dependency directory or set MELEE_AURORA_EXPECTED_REV.")
endif()
set(AURORA_DAWN_PROVIDER package CACHE STRING "Dawn dependency provider")
set(AURORA_SDL3_PROVIDER vendor CACHE STRING "SDL dependency provider")
set(AURORA_NOD_PROVIDER package CACHE STRING "Disc reader dependency provider")
add_subdirectory("${MELEE_AURORA_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/aurora" EXCLUDE_FROM_ALL)
if(MELEE_MIYOO_FLIP)
  find_path(MELEE_DRM_INCLUDE_DIR drm.h PATH_SUFFIXES libdrm REQUIRED)
  add_executable(melee_flip_gpu_probe EXCLUDE_FROM_ALL
    platform/flip/gpu_probe.cpp platform/flip/display.cpp platform/flip/present_worker.cpp)
  target_include_directories(melee_flip_gpu_probe PRIVATE "${MELEE_DRM_INCLUDE_DIR}" "${MELEE_AURORA_DIR}/lib")
  target_link_libraries(melee_flip_gpu_probe PRIVATE aurora::core aurora::gx aurora::mtx aurora::vi EGL gbm drm mali m)
endif()
# Record the actual dependency sources, including FetchContent source overrides.
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/package-licenses.txt" "")
foreach(entry "SDL|SDL|LICENSE.txt" "ImGui|imgui|LICENSE.txt" "Abseil|abseil-cpp|LICENSE"
              "Tracy|tracy|LICENSE" "xxHash|xxhash|LICENSE")
  string(REPLACE "|" ";" fields "${entry}")
  list(GET fields 0 notice)
  list(GET fields 1 dependency)
  list(GET fields 2 filename)
  FetchContent_GetProperties(${dependency} SOURCE_DIR dependency_source)
  if(dependency STREQUAL "SDL" AND NOT dependency_source)
    # SDL3 comes from an install (the SDL3-over-SDL2 shim, FLIP_SDL3_ROOT), not a vendored source
    # tree; build_sdl3_shim.sh puts the fork's LICENSE.txt next to it.
    set(dependency_source "${FLIP_SDL3_ROOT}")
  endif()
  if(dependency_source)
    file(APPEND "${CMAKE_CURRENT_BINARY_DIR}/package-licenses.txt" "${notice}.txt\t${dependency_source}/${filename}\n")
  else()
    message(FATAL_ERROR "No source directory for the ${notice} licence notice (dependency ${dependency})")
  endif()
endforeach()
# Keep the game debuggable while avoiding unoptimized texture-cache iteration
# and GX translation in the renderer. Debug assertions remain enabled.
foreach(backend aurora_core aurora_gx)
  target_compile_options(${backend} PRIVATE $<$<CONFIG:Debug>:-O2>)
endforeach()
set_source_files_properties("${MELEE_ROOT}/src/melee/gm/gmmain.c" PROPERTIES COMPILE_DEFINITIONS main=melee_game_main)
add_library(melee_os_runtime OBJECT os_runtime.c)
target_include_directories(melee_os_runtime PRIVATE $<TARGET_PROPERTY:melee_game,INCLUDE_DIRECTORIES>)
target_compile_definitions(melee_os_runtime PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_DEFINITIONS>)
target_compile_options(melee_os_runtime PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_OPTIONS>)
# Rollback: OS emulation state is host state, never rolled back.
target_compile_definitions(melee_os_runtime PRIVATE MELEE_ROLLBACK_NO_SECTIONS)
add_executable(melee_native EXCLUDE_FROM_ALL runtime_main.cpp disc_fonts.cpp gx_bridge.cpp vi_runtime.cpp pad_bridge.cpp settings.c "${MELEE_ROOT}/src/MSL/float.c" $<TARGET_OBJECTS:melee_game> $<TARGET_OBJECTS:melee_os_runtime>)
target_link_libraries(melee_native PRIVATE aurora::core aurora::gx aurora::os aurora::dvd
  aurora::card aurora::mtx aurora::pad aurora::vi aurora::thp)
if(APPLE)
  target_link_options(melee_native PRIVATE -Wl,-dead_strip)
  set_target_properties(melee_native PROPERTIES OUTPUT_NAME melee_mac)
  add_custom_target(melee_mac DEPENDS melee_native)
else()
  target_link_options(melee_native PRIVATE -Wl,--gc-sections)
endif()

enable_testing()
add_executable(native_core_test tests/core_test.c
  "${MELEE_ROOT}/src/sysdolphin/baselib/util.c"
  "${MELEE_ROOT}/src/sysdolphin/baselib/id.c"
  "${MELEE_ROOT}/src/sysdolphin/baselib/objalloc.c"
  "${MELEE_ROOT}/src/sysdolphin/baselib/random.c")
target_include_directories(native_core_test PRIVATE
  $<TARGET_PROPERTY:melee_game,INCLUDE_DIRECTORIES>)
target_compile_definitions(native_core_test PRIVATE
  $<TARGET_PROPERTY:melee_game,COMPILE_DEFINITIONS>)
target_compile_options(native_core_test PRIVATE
  $<TARGET_PROPERTY:melee_game,COMPILE_OPTIONS> -fsanitize=address,undefined)
target_link_options(native_core_test PRIVATE -fsanitize=address,undefined)
add_test(NAME native_core COMMAND native_core_test)
add_executable(native_command_test tests/command_test.c "${MELEE_ROOT}/src/melee/lb/lbcommand.c")
target_include_directories(native_command_test PRIVATE $<TARGET_PROPERTY:melee_game,INCLUDE_DIRECTORIES>)
target_compile_definitions(native_command_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_DEFINITIONS>)
target_compile_options(native_command_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_OPTIONS> -fsanitize=address,undefined)
target_link_options(native_command_test PRIVATE -fsanitize=address,undefined)
add_test(NAME native_command COMMAND native_command_test)
set_tests_properties(native_command PROPERTIES LABELS melee)
add_executable(native_particle_tev_test tests/particle_tev_test.c "${MELEE_ROOT}/src/sysdolphin/baselib/psdisptev.c")
target_include_directories(native_particle_tev_test PRIVATE $<TARGET_PROPERTY:melee_game,INCLUDE_DIRECTORIES>)
target_compile_definitions(native_particle_tev_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_DEFINITIONS>)
target_compile_options(native_particle_tev_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_OPTIONS> -fsanitize=address,undefined)
target_link_options(native_particle_tev_test PRIVATE -fsanitize=address,undefined)
add_test(NAME native_particle_tev COMMAND native_particle_tev_test)
set_tests_properties(native_particle_tev PROPERTIES LABELS melee)
add_executable(native_bytecode_test tests/bytecode_test.c
  "${MELEE_ROOT}/src/sysdolphin/baselib/bytecode.c"
  "${MELEE_ROOT}/src/sysdolphin/baselib/random.c")
target_include_directories(native_bytecode_test PRIVATE $<TARGET_PROPERTY:melee_game,INCLUDE_DIRECTORIES>)
target_compile_definitions(native_bytecode_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_DEFINITIONS>)
target_compile_options(native_bytecode_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_OPTIONS> -fsanitize=address,undefined)
target_link_options(native_bytecode_test PRIVATE -fsanitize=address,undefined)
add_test(NAME native_bytecode COMMAND native_bytecode_test)
set_tests_properties(native_bytecode PROPERTIES LABELS melee)
add_library(melee_assets STATIC asset_archive.cpp)
target_include_directories(melee_assets PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
add_executable(native_archive_test tests/archive_test.cpp asset_archive.cpp)
target_include_directories(native_archive_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_options(native_archive_test PRIVATE -fsanitize=address,undefined)
target_link_options(native_archive_test PRIVATE -fsanitize=address,undefined)
add_test(NAME native_archive COMMAND native_archive_test)
add_executable(melee_asset_probe asset_probe.cpp)
target_link_libraries(melee_asset_probe PRIVATE melee_assets aurora::core aurora::gx aurora::mtx aurora::vi)

set_tests_properties(native_core native_archive PROPERTIES LABELS melee)

if(APPLE)
set_target_properties(melee_asset_probe PROPERTIES MACOSX_BUNDLE TRUE
  MACOSX_BUNDLE_GUI_IDENTIFIER "org.melee.native.asset-probe"
  MACOSX_BUNDLE_BUNDLE_NAME "Melee Asset Diagnostic")
endif()
add_test(NAME native_disc COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_disc.py")
set_tests_properties(native_disc PROPERTIES LABELS melee)
add_test(NAME native_flip_deploy COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_flip_deploy.py")
set_tests_properties(native_flip_deploy PROPERTIES LABELS melee)
add_test(NAME native_flip_launcher COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_flip_launcher.py")
set_tests_properties(native_flip_launcher PROPERTIES LABELS melee)
add_test(NAME native_portmaster_package COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_portmaster_package.py")
set_tests_properties(native_portmaster_package PROPERTIES LABELS melee)
add_executable(native_os_test tests/os_test.c os_runtime.c)
target_include_directories(native_os_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" $<TARGET_PROPERTY:melee_game,INCLUDE_DIRECTORIES>)
target_compile_definitions(native_os_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_DEFINITIONS>)
target_compile_options(native_os_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_OPTIONS> -fsanitize=address,undefined)
target_link_options(native_os_test PRIVATE -fsanitize=address,undefined)
add_test(NAME native_os COMMAND native_os_test)
set_tests_properties(native_os PROPERTIES LABELS melee)
add_executable(native_settings_test tests/settings_test.c settings.c)
target_include_directories(native_settings_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_options(native_settings_test PRIVATE -fsanitize=address,undefined)
target_link_options(native_settings_test PRIVATE -fsanitize=address,undefined)
add_test(NAME native_settings COMMAND native_settings_test)
set_tests_properties(native_settings PROPERTIES LABELS melee)
add_executable(native_ucf_test tests/ucf_test.c ucf.c settings.c)
target_include_directories(native_ucf_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_options(native_ucf_test PRIVATE -fsanitize=address,undefined)
target_link_options(native_ucf_test PRIVATE -fsanitize=address,undefined)
add_test(NAME native_ucf COMMAND native_ucf_test)
set_tests_properties(native_ucf PROPERTIES LABELS melee)

add_executable(native_devcom_test tests/devcom_test.c os_runtime.c
  "${MELEE_ROOT}/src/sysdolphin/baselib/devcom.c")
target_include_directories(native_devcom_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" $<TARGET_PROPERTY:melee_game,INCLUDE_DIRECTORIES>)
target_compile_definitions(native_devcom_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_DEFINITIONS>)
target_compile_options(native_devcom_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_OPTIONS> -fsanitize=address,undefined)
target_link_options(native_devcom_test PRIVATE -fsanitize=address,undefined)
add_test(NAME native_devcom COMMAND native_devcom_test)
add_executable(native_lbarq_test tests/lbarq_test.c arq_runtime.c os_runtime.c
  "${MELEE_ROOT}/src/melee/lb/lbarq.c")
target_include_directories(native_lbarq_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" $<TARGET_PROPERTY:melee_game,INCLUDE_DIRECTORIES>)
target_compile_definitions(native_lbarq_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_DEFINITIONS>)
target_compile_options(native_lbarq_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_OPTIONS> -O3)
add_test(NAME native_lbarq COMMAND native_lbarq_test)
set_tests_properties(native_lbarq PROPERTIES TIMEOUT 15 LABELS melee)
set_tests_properties(native_devcom PROPERTIES LABELS melee)

add_library(melee_gx_probe OBJECT gx_port_probe.c)
target_include_directories(melee_gx_probe PRIVATE $<TARGET_PROPERTY:melee_game,INCLUDE_DIRECTORIES>)
target_compile_definitions(melee_gx_probe PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_DEFINITIONS>)
target_compile_options(melee_gx_probe PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_OPTIONS>)
target_sources(melee_asset_probe PRIVATE $<TARGET_OBJECTS:melee_gx_probe>)

# Developer-only loader probe. Unimplemented functions still fail at their first
# call; the actual melee_native target continues requiring a complete static link.
add_executable(melee_boot_probe EXCLUDE_FROM_ALL runtime_main.cpp disc_fonts.cpp gx_bridge.cpp vi_runtime.cpp pad_bridge.cpp settings.c
  "${MELEE_ROOT}/src/MSL/float.c" $<TARGET_OBJECTS:melee_game> $<TARGET_OBJECTS:melee_os_runtime>)
target_link_libraries(melee_boot_probe PRIVATE aurora::core aurora::gx aurora::os aurora::dvd
  aurora::card aurora::mtx aurora::pad aurora::vi aurora::thp)
if(APPLE)
  target_link_options(melee_boot_probe PRIVATE -Wl,-dead_strip -Wl,-undefined,dynamic_lookup)
endif()
add_library(melee_pad_abi_test OBJECT tests/pad_abi_test.c)
target_include_directories(melee_pad_abi_test PRIVATE $<TARGET_PROPERTY:melee_game,INCLUDE_DIRECTORIES>)
target_compile_definitions(melee_pad_abi_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_DEFINITIONS>)
target_compile_options(melee_pad_abi_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_OPTIONS> -fsanitize=address,undefined)
add_executable(native_pad_test pad_bridge.cpp tests/pad_backend_fixture.cpp $<TARGET_OBJECTS:melee_pad_abi_test>)
target_include_directories(native_pad_test PRIVATE "${MELEE_AURORA_DIR}/include")
target_compile_definitions(native_pad_test PRIVATE TARGET_PC)
target_compile_options(native_pad_test PRIVATE -fsanitize=address,undefined)
target_link_options(native_pad_test PRIVATE -fsanitize=address,undefined)
add_test(NAME native_pad COMMAND native_pad_test)
set_tests_properties(native_pad PROPERTIES LABELS melee)
add_executable(native_pad_swap_test pad_bridge.cpp tests/pad_swap_test.cpp)
target_include_directories(native_pad_swap_test PRIVATE "${MELEE_AURORA_DIR}/include")
target_compile_definitions(native_pad_swap_test PRIVATE TARGET_PC MELEE_MIYOO_FLIP)
target_compile_options(native_pad_swap_test PRIVATE -fsanitize=address,undefined)
target_link_options(native_pad_swap_test PRIVATE -fsanitize=address,undefined)
add_test(NAME native_pad_swap COMMAND native_pad_swap_test)
set_tests_properties(native_pad_swap PROPERTIES LABELS melee)
target_include_directories(melee_native PRIVATE "${MELEE_AURORA_DIR}/lib/dolphin/gx")
target_include_directories(melee_boot_probe PRIVATE "${MELEE_AURORA_DIR}/lib/dolphin/gx")

add_library(melee_audio_runtime OBJECT audio_runtime.c audio_decode.c arq_runtime.c audio_effects.c audio_chorus.c sfx_bank.c archive_bridge.c asset_schema.c movie_runtime.c dev_hardware.c matrix_runtime.c puppet_runtime.c ucf.c)
target_include_directories(melee_audio_runtime PRIVATE $<TARGET_PROPERTY:melee_game,INCLUDE_DIRECTORIES>)
target_compile_definitions(melee_audio_runtime PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_DEFINITIONS>)
target_compile_options(melee_audio_runtime PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_OPTIONS>)
# Rollback: of this library only the audio engine, effects, matrix hooks and UCF are
# simulation state; scripted input, decoders, archives and the ARAM queue stay with the host.
set_source_files_properties(puppet_runtime.c dev_hardware.c archive_bridge.c asset_schema.c movie_runtime.c
  audio_decode.c arq_runtime.c sfx_bank.c
  PROPERTIES COMPILE_DEFINITIONS MELEE_ROLLBACK_NO_SECTIONS)
if(MELEE_MIYOO_FLIP)
  find_path(MELEE_DRM_INCLUDE_DIR drm.h PATH_SUFFIXES libdrm REQUIRED)
  add_executable(melee_flip_scanout tools/flip_scanout.c)
  target_include_directories(melee_flip_scanout PRIVATE "${MELEE_DRM_INCLUDE_DIR}")
  target_link_libraries(melee_flip_scanout PRIVATE drm m)
endif()

if(MELEE_MIYOO_FLIP)
  # The SDK's libEGL/libGLESv2 are libmali wrappers, so linking them directly pins the binary to
  # libmali. Link against stubs with the standard sonames instead; the device's own driver
  # provides the symbols at run time. The stubs are link-only and never shipped.
  # Without a device (CI: prepare_flip.py --no-device) the sysroot holds Debian's glvnd
  # libEGL.so.1/libGLESv2.so.2 instead, which carry the standard sonames and are linked directly.
  # GLES is linked before EGL so it comes first in the run-time lookup order: where libGLESv2.so.2 is
  # the whole vendor driver (libmali) the binary takes its EGL from that same library, and from
  # libEGL.so.1 only where GLES and EGL are separate (Mesa). dArkOS points its SDL2 at libEGL.so
  # (SDL_VIDEO_EGL_DRIVER); on an R36S whose libEGL.so.1 had become a non-Mali library, EGL taken
  # from libEGL.so.1 could not see the context SDL had made current in libmali.
  find_library(MELEE_SDK_MALI mali)
  if(MELEE_SDK_MALI)
    execute_process(COMMAND "${CMAKE_NM}" -D --defined-only "${MELEE_SDK_MALI}" OUTPUT_VARIABLE mali_symbols COMMAND_ERROR_IS_FATAL ANY)
    string(REGEX MATCHALL "[TW] (egl|gl)[A-Za-z0-9_]+" mali_symbols "${mali_symbols}")
    set(egl_stub "")
    set(gles_stub "")
    foreach(symbol IN LISTS mali_symbols)
      string(SUBSTRING "${symbol}" 2 -1 symbol)
      if(symbol MATCHES "^egl")
        string(APPEND egl_stub "void ${symbol}(void) {}\n")
      else()
        string(APPEND gles_stub "void ${symbol}(void) {}\n")
      endif()
    endforeach()
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/gl-stubs/egl.c" "${egl_stub}")
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/gl-stubs/gles.c" "${gles_stub}")
    add_library(melee_egl_stub SHARED "${CMAKE_CURRENT_BINARY_DIR}/gl-stubs/egl.c")
    add_library(melee_gles_stub SHARED "${CMAKE_CURRENT_BINARY_DIR}/gl-stubs/gles.c")
    set_target_properties(melee_egl_stub PROPERTIES OUTPUT_NAME EGL SOVERSION 1 LIBRARY_OUTPUT_DIRECTORY gl-stubs)
    set_target_properties(melee_gles_stub PROPERTIES OUTPUT_NAME GLESv2 SOVERSION 2 LIBRARY_OUTPUT_DIRECTORY gl-stubs)
    set(MELEE_GL_LINK melee_gles_stub melee_egl_stub)
  else()
    find_library(MELEE_SYSROOT_EGL EGL REQUIRED)
    find_library(MELEE_SYSROOT_GLES GLESv2 REQUIRED)
    message(STATUS "No libmali in the sysroot; linking ${MELEE_SYSROOT_EGL} and ${MELEE_SYSROOT_GLES} directly")
    set(MELEE_GL_LINK "${MELEE_SYSROOT_GLES}" "${MELEE_SYSROOT_EGL}")
  endif()
  # C++ runtime: PortMaster ports use the device's libstdc++.so.6, neither bundled nor linked statically.
  # The glibc 2.30 toolchain (native/tools/glibc230_toolchain.sh) holds libstdc++ 6.0.28 in libstdcxx-link
  # as the shared link target, so the binary needs no version above GLIBCXX_3.4.28 (ArkOS, the oldest CFW)
  # while the objects are still compiled with gcc 12's headers. The few symbols those headers use that
  # 6.0.28 lacks come from gcc 12's libstdc++.a, kept out of the dynamic symbol table. That archive must
  # follow every object and archive on the link line (CMake orders the transitive dependencies of Aurora
  # and Dawn after any direct item) and the shared library must precede it, so only what the shared
  # library cannot resolve is taken from it: hence the standard-libraries variable, which CMake appends
  # last. Set here, after add_subdirectory(aurora), it applies to this directory's C++ links only.
  # A toolchain without that directory (the plain SDK of the Flip development flow) links the runtime statically.
  set(MELEE_LIBSTDCXX_LINK_DIR "${FLIP_TOOLCHAIN}/libstdcxx-link")
  if(EXISTS "${MELEE_LIBSTDCXX_LINK_DIR}/libstdc++.so")
    find_library(MELEE_STATIC_LIBSTDCXX NAMES libstdc++.a REQUIRED)
    set(MELEE_DEVICE_LIBSTDCXX ON)
    string(APPEND CMAKE_CXX_STANDARD_LIBRARIES " -lstdc++ -Wl,--exclude-libs,libstdc++.a \"${MELEE_STATIC_LIBSTDCXX}\"")
    message(STATUS "C++ runtime: the device's libstdc++.so.6 (link target ${MELEE_LIBSTDCXX_LINK_DIR}, fallback ${MELEE_STATIC_LIBSTDCXX})")
  else()
    set(MELEE_DEVICE_LIBSTDCXX OFF)
    message(STATUS "C++ runtime: static (no ${MELEE_LIBSTDCXX_LINK_DIR})")
  endif()
endif()

foreach(target melee_native melee_boot_probe)
  if(MELEE_MIYOO_FLIP)
    find_path(MELEE_DRM_INCLUDE_DIR drm.h PATH_SUFFIXES libdrm REQUIRED)
    target_sources(${target} PRIVATE platform/flip/display.cpp platform/flip/present_worker.cpp)
    target_include_directories(${target} PRIVATE "${MELEE_DRM_INCLUDE_DIR}")
    # libdrm and libgbm are dlopen'd by the opt-in direct display path (display.cpp), never linked: the
    # PortMaster binary must load on CFWs whose SDL2 runs on fbdev without a DRM/GBM stack.
    target_link_libraries(${target} PRIVATE ${MELEE_GL_LINK} dl)
    # Dependencies (Aurora, SDL3's config) still name -lm; with every math symbol resolved from the
    # static archive added last below, --as-needed drops the now-unused libm.so.6 from NEEDED.
    target_link_options(${target} PRIVATE -Wl,--as-needed)
    # No build-tree RPATH to the stub directory: the device's own libEGL/libGLESv2 must load.
    set_target_properties(${target} PROPERTIES SKIP_BUILD_RPATH ON)
    if(MELEE_DEVICE_LIBSTDCXX)
      # The link directory makes every -lstdc++ the 6.0.28 library; the version script keeps the
      # executable's own weak std:: code from being exported over the device libstdc++'s.
      set(stdcxx_exports "${CMAKE_CURRENT_SOURCE_DIR}/platform/portmaster/hide-stdcxx.ver")
      target_link_options(${target} PRIVATE "-L${MELEE_LIBSTDCXX_LINK_DIR}" "-Wl,--version-script,${stdcxx_exports}")
      set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${stdcxx_exports}")
    else()
      target_link_options(${target} PRIVATE -static-libstdc++ -static-libgcc)
    endif()
  endif()
  if(APPLE)
    target_sources(${target} PRIVATE platform/macos/launcher.mm)
    target_link_libraries(${target} PRIVATE "-framework AppKit" "-framework UniformTypeIdentifiers")
  else()
    target_sources(${target} PRIVATE platform/linux/launcher.cpp)
  endif()
  target_sources(${target} PRIVATE render_check.cpp)
  target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${MELEE_AURORA_DIR}/lib")
  target_sources(${target} PRIVATE audio_host.cpp movie_host.cpp dvd_bridge.cpp card_bridge.cpp keyboard_input.cpp controls_profile.cpp rollback.cpp archive_runtime.cpp asset_archive.cpp $<TARGET_OBJECTS:melee_audio_runtime>)
  # Native-to-native online play (lockstep session, LAN discovery, handshake).
  target_sources(${target} PRIVATE netplay.cpp netplay_session.cpp)
  target_link_libraries(${target} PRIVATE SDL3::SDL3)
  if(MELEE_MIYOO_FLIP)
    # libm comes from the sysroot as a static archive so every device computes identical math. The
    # whole archive, because CMake orders the transitive -lm of the disc reader and ImGui after any
    # direct item; with every libm object present nothing binds to libm.so.6 and --as-needed drops it.
    find_library(MELEE_STATIC_LIBM NAMES libm.a REQUIRED)
    target_link_libraries(${target} PRIVATE "-Wl,--whole-archive,${MELEE_STATIC_LIBM},--no-whole-archive")
  endif()
endforeach()

# Lockstep session on the loopback interface: delivery, redundancy, desync detection, lost peer.
add_executable(native_netplay_test tests/netplay_test.cpp netplay_session.cpp)
target_compile_options(native_netplay_test PRIVATE -fsanitize=address,undefined)
target_link_options(native_netplay_test PRIVATE -fsanitize=address,undefined)
find_package(Threads REQUIRED)
target_link_libraries(native_netplay_test PRIVATE Threads::Threads)
add_test(NAME native_netplay COMMAND native_netplay_test)
set_tests_properties(native_netplay PROPERTIES LABELS melee TIMEOUT 120)
# Catch-up pacing: retraces per wait against the game thread's lateness (vi_pacing.h).
add_executable(native_vi_pacing_test tests/vi_pacing_test.cpp)
add_test(NAME native_vi_pacing COMMAND native_vi_pacing_test)
set_tests_properties(native_vi_pacing PROPERTIES LABELS melee TIMEOUT 30)
if(APPLE)
  set_source_files_properties(platform/macos/launcher.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
  set(MELEE_APP_ARTWORK platform/macos/resources/MeleeNative.icns platform/macos/resources/SSBM.png)
  set_source_files_properties(${MELEE_APP_ARTWORK} PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
  target_sources(melee_native PRIVATE ${MELEE_APP_ARTWORK})
endif()
add_executable(native_audio_test tests/audio_test.c audio_decode.c audio_runtime.c audio_effects.c audio_chorus.c arq_runtime.c os_runtime.c)
target_include_directories(native_audio_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" $<TARGET_PROPERTY:melee_game,INCLUDE_DIRECTORIES>)
target_compile_definitions(native_audio_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_DEFINITIONS>)
target_compile_options(native_audio_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_OPTIONS> -fsanitize=address,undefined)
target_link_options(native_audio_test PRIVATE -fsanitize=address,undefined)
add_test(NAME native_audio COMMAND native_audio_test)
set_tests_properties(native_audio PROPERTIES LABELS melee)

execute_process(COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/prepare_audio.py"
  "${CMAKE_CURRENT_BINARY_DIR}/audio_coefficients.inc" COMMAND_ERROR_IS_FATAL ANY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tools/prepare_audio.py")
target_include_directories(melee_audio_runtime PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_include_directories(native_audio_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
add_executable(native_sfx_test tests/sfx_test.c sfx_bank.c)
target_include_directories(native_sfx_test PRIVATE $<TARGET_PROPERTY:melee_game,INCLUDE_DIRECTORIES>)
target_compile_definitions(native_sfx_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_DEFINITIONS>)
target_compile_options(native_sfx_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_OPTIONS> -fsanitize=address,undefined)
target_link_options(native_sfx_test PRIVATE -fsanitize=address,undefined)
add_test(NAME native_sfx COMMAND native_sfx_test)
set_tests_properties(native_sfx PROPERTIES LABELS melee)
add_library(melee_audio_device_test OBJECT tests/audio_device_test.c audio_decode.c audio_runtime.c audio_effects.c audio_chorus.c sfx_bank.c os_runtime.c)
target_include_directories(melee_audio_device_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}" $<TARGET_PROPERTY:melee_game,INCLUDE_DIRECTORIES>)
target_compile_definitions(melee_audio_device_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_DEFINITIONS>)
target_compile_options(melee_audio_device_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_OPTIONS> -fsanitize=address,undefined)
add_executable(native_audio_device_test EXCLUDE_FROM_ALL audio_host.cpp tests/audio_device_main.cpp $<TARGET_OBJECTS:melee_audio_device_test>)
target_include_directories(native_audio_device_test PRIVATE "${MELEE_AURORA_DIR}/include")
target_compile_definitions(native_audio_device_test PRIVATE TARGET_PC)
target_compile_options(native_audio_device_test PRIVATE -fsanitize=address,undefined)
target_link_options(native_audio_device_test PRIVATE -fsanitize=address,undefined)
target_link_libraries(native_audio_device_test PRIVATE SDL3::SDL3)
add_library(melee_schema_test OBJECT asset_schema.c tests/scene_layout_test.c)
target_include_directories(melee_schema_test PRIVATE $<TARGET_PROPERTY:melee_game,INCLUDE_DIRECTORIES>)
target_compile_definitions(melee_schema_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_DEFINITIONS>)
target_compile_options(melee_schema_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_OPTIONS> -fsanitize=address,undefined)
add_executable(native_runtime_archive_test tests/runtime_archive_test.cpp archive_runtime.cpp asset_archive.cpp $<TARGET_OBJECTS:melee_schema_test>)
target_include_directories(native_runtime_archive_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_options(native_runtime_archive_test PRIVATE -fsanitize=address,undefined)
target_link_options(native_runtime_archive_test PRIVATE -fsanitize=address,undefined)
add_test(NAME native_runtime_archive COMMAND native_runtime_archive_test)
set_tests_properties(native_runtime_archive PROPERTIES LABELS melee)

if(APPLE)
foreach(target melee_native melee_boot_probe)
  set_target_properties(${target} PROPERTIES MACOSX_BUNDLE TRUE
    MACOSX_BUNDLE_GUI_IDENTIFIER "org.melee.native.${target}"
    MACOSX_BUNDLE_BUNDLE_NAME "${target}")
endforeach()
set_target_properties(melee_native PROPERTIES
  MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/platform/macos/Info.plist.in")
endif()
add_executable(native_card_test card_bridge.cpp tests/card_test.cpp)
target_include_directories(native_card_test PRIVATE "${MELEE_AURORA_DIR}/include")
target_compile_definitions(native_card_test PRIVATE TARGET_PC)
target_compile_options(native_card_test PRIVATE -fsanitize=address,undefined)
target_link_options(native_card_test PRIVATE -fsanitize=address,undefined)
add_test(NAME native_card COMMAND native_card_test)
set_tests_properties(native_card PROPERTIES LABELS melee)
# Melee's save path (lbcardnew.c) driving the HSD memory-card library through
# the card bridge onto an in-memory card, under the game's compile flags.
add_library(melee_hsd_card_test OBJECT
  "${MELEE_ROOT}/src/melee/lb/lbcardnew.c"
  "${MELEE_ROOT}/src/sysdolphin/baselib/card.c"
  "${MELEE_ROOT}/src/sysdolphin/baselib/crypt.c")
target_include_directories(melee_hsd_card_test PRIVATE $<TARGET_PROPERTY:melee_game,INCLUDE_DIRECTORIES>)
target_compile_definitions(melee_hsd_card_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_DEFINITIONS>)
target_compile_options(melee_hsd_card_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_OPTIONS> -fsanitize=address,undefined)
add_executable(native_hsd_card_test tests/hsd_card_test.cpp card_bridge.cpp $<TARGET_OBJECTS:melee_hsd_card_test>)
target_include_directories(native_hsd_card_test PRIVATE "${MELEE_AURORA_DIR}/include")
target_compile_definitions(native_hsd_card_test PRIVATE TARGET_PC)
target_compile_options(native_hsd_card_test PRIVATE -fsanitize=address,undefined)
target_link_options(native_hsd_card_test PRIVATE -fsanitize=address,undefined)
add_test(NAME native_hsd_card COMMAND native_hsd_card_test)
set_tests_properties(native_hsd_card PROPERTIES LABELS melee)
add_library(melee_movie_test OBJECT movie_runtime.c tests/movie_test.c)
target_include_directories(melee_movie_test PRIVATE $<TARGET_PROPERTY:melee_game,INCLUDE_DIRECTORIES>)
target_compile_definitions(melee_movie_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_DEFINITIONS>)
target_compile_options(melee_movie_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_OPTIONS> -fsanitize=address,undefined)
add_executable(native_movie_test movie_host.cpp $<TARGET_OBJECTS:melee_movie_test>)
target_compile_options(native_movie_test PRIVATE -fsanitize=address,undefined)
target_link_options(native_movie_test PRIVATE -fsanitize=address,undefined)
target_link_libraries(native_movie_test PRIVATE aurora::thp)
add_test(NAME native_movie COMMAND native_movie_test)
set_tests_properties(native_movie PROPERTIES LABELS melee)

# Disc-backed integration tests are registered only when the local assets exist.
set(native_menu_assets)
foreach(asset MnSlChr.usd MnSlChr.dat MnSlMap.usd MnSlMap.dat LbAd.dat GmEvent.dat LbRf.dat LbMcSnap.usd MnMaAll.usd GmTtAll.usd TyDatai.usd NtMemAc.usd NtMsgWin.dat SdMsgBox.usd)
  if(EXISTS "${CMAKE_CURRENT_BINARY_DIR}/assets/${asset}")
    list(APPEND native_menu_assets "${CMAKE_CURRENT_BINARY_DIR}/assets/${asset}")
  endif()
endforeach()
if(native_menu_assets)
  add_test(NAME native_menu_assets COMMAND native_runtime_archive_test ${native_menu_assets})
  set_tests_properties(native_menu_assets PROPERTIES LABELS melee)
endif()
file(GLOB native_effect_assets "${CMAKE_CURRENT_BINARY_DIR}/assets/Ef*Data.dat")
if(native_effect_assets)
  add_test(NAME native_effect_assets COMMAND native_runtime_archive_test ${native_effect_assets})
  set_tests_properties(native_effect_assets PROPERTIES LABELS melee)
endif()
set(native_match_assets)
foreach(asset PlCo.dat PdPm.dat ItCo.dat ItCo.usd GrOt.dat GrOt.usd IfAll.dat IfAll.usd LbBf.dat PlKbCpFx.dat PlKbCpMr.dat PlKbCpDr.dat PlKbCpLg.dat PlKbCpYs.dat PlFx.dat GmPause.dat GmPause.usd GmTrain.dat GmTrain.usd GmRst.dat GmRst.usd)
  if(EXISTS "${CMAKE_CURRENT_BINARY_DIR}/assets/${asset}")
    list(APPEND native_match_assets "${CMAKE_CURRENT_BINARY_DIR}/assets/${asset}")
  endif()
endforeach()
if(native_match_assets)
  add_test(NAME native_match_assets COMMAND native_runtime_archive_test ${native_match_assets})
  set_tests_properties(native_match_assets PROPERTIES LABELS melee)
endif()
file(GLOB native_fighter_animations "${CMAKE_CURRENT_BINARY_DIR}/assets/Pl??AJ.dat")
if(native_fighter_animations)
  add_test(NAME native_fighter_animations COMMAND native_runtime_archive_test --animation-bundle ${native_fighter_animations})
  set_tests_properties(native_fighter_animations PROPERTIES LABELS melee)
endif()
file(GLOB native_fighter_assets "${CMAKE_CURRENT_BINARY_DIR}/assets/Pl??.dat")
if(native_fighter_assets)
  add_test(NAME native_fighter_assets COMMAND native_runtime_archive_test ${native_fighter_assets})
  set_tests_properties(native_fighter_assets PROPERTIES LABELS melee)
endif()
file(GLOB native_stage_assets "${CMAKE_CURRENT_BINARY_DIR}/assets/Gr*.dat")
if(native_stage_assets)
  add_test(NAME native_stage_core_assets COMMAND native_runtime_archive_test --stage-core ${native_stage_assets})
  set_tests_properties(native_stage_core_assets PROPERTIES LABELS melee)
endif()
if(EXISTS "${CMAKE_CURRENT_BINARY_DIR}/assets/GrIz.dat")
  set(native_vs_stage_assets)
  foreach(stage Bb Cn Cs Fs Fz Gb Gd Gr I1 I2 Im Iz Kg Kr Mc NBa NLa Ok Op Ot Oy Ps Ps1 Ps2 Ps3 Ps4 Pu Rc Sh St Ve Yt Ze)
    list(APPEND native_vs_stage_assets "${CMAKE_CURRENT_BINARY_DIR}/assets/Gr${stage}.dat")
  endforeach()
  add_test(NAME native_vs_stage_assets COMMAND native_runtime_archive_test ${native_vs_stage_assets})
  set_tests_properties(native_vs_stage_assets PROPERTIES LABELS melee)
endif()
if(EXISTS "${CMAKE_CURRENT_BINARY_DIR}/assets/MvOpen.mth")
  add_test(NAME native_opening_movie COMMAND native_movie_test "${CMAKE_CURRENT_BINARY_DIR}/assets/MvOpen.mth")
  set_tests_properties(native_opening_movie PROPERTIES LABELS melee)
endif()

option(MELEE_SANITIZE_GAME "Instrument the native game and boundary for runtime diagnosis" OFF)
if(MELEE_SANITIZE_GAME)
  foreach(target melee_game melee_audio_runtime melee_native)
    target_compile_options(${target} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
  endforeach()
  target_link_options(melee_native PRIVATE -fsanitize=address,undefined)
endif()

add_executable(native_fobj_stream_test tests/fobj_stream_test.c "${MELEE_ROOT}/src/sysdolphin/baselib/fobj.c")
target_include_directories(native_fobj_stream_test PRIVATE $<TARGET_PROPERTY:melee_game,INCLUDE_DIRECTORIES>)
target_compile_definitions(native_fobj_stream_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_DEFINITIONS>)
target_compile_options(native_fobj_stream_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_OPTIONS> -fsanitize=address,undefined)
target_link_options(native_fobj_stream_test PRIVATE -fsanitize=address,undefined)
add_test(NAME native_fobj_stream COMMAND native_fobj_stream_test)
set_tests_properties(native_fobj_stream PROPERTIES LABELS melee)

add_executable(native_jump_test tests/jump_test.c)
target_include_directories(native_jump_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_options(native_jump_test PRIVATE -fsanitize=address,undefined)
target_link_options(native_jump_test PRIVATE -fsanitize=address,undefined)
add_test(NAME native_jump COMMAND native_jump_test)
set_tests_properties(native_jump PROPERTIES LABELS melee)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(native_linux_platform_test tests/linux_platform_test.cpp platform/linux/launcher.cpp)
  target_include_directories(native_linux_platform_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  target_link_libraries(native_linux_platform_test PRIVATE SDL3::SDL3)
  add_test(NAME native_linux_platform COMMAND native_linux_platform_test)
  set_tests_properties(native_linux_platform PROPERTIES LABELS melee)
endif()
# Component assertions remain active in Release CI/package builds as well.
get_property(native_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(target IN LISTS native_targets)
  if(target MATCHES "^native_.*_test$")
    target_compile_options(${target} PRIVATE -UNDEBUG)
  endif()
endforeach()

add_executable(native_item_pick_test tests/item_pick_test.c "${MELEE_ROOT}/src/melee/it/itspawn.c")
target_include_directories(native_item_pick_test PRIVATE $<TARGET_PROPERTY:melee_game,INCLUDE_DIRECTORIES>)
target_compile_definitions(native_item_pick_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_DEFINITIONS>)
target_compile_options(native_item_pick_test PRIVATE $<TARGET_PROPERTY:melee_game,COMPILE_OPTIONS>
  -UNDEBUG -ffunction-sections -fdata-sections -fsanitize=address,undefined)
target_link_options(native_item_pick_test PRIVATE -fsanitize=address,undefined
  $<$<PLATFORM_ID:Darwin>:-Wl,-dead_strip> $<$<PLATFORM_ID:Linux>:-Wl,--gc-sections>)
add_test(NAME native_item_pick COMMAND native_item_pick_test)
set_tests_properties(native_item_pick PROPERTIES LABELS melee)
