cmake_minimum_required(VERSION 3.20)
project(hunter3rd C CXX)
# MESABO2_ROOT: checkout of ifrittrifi/MesaBO2-Switch. MESA_SDK: output of its tools/fetch-sdk.sh.
include(${MESABO2_ROOT}/cmake/MesaBO2Switch.cmake)
get_filename_component(ROOT ${CMAKE_CURRENT_LIST_DIR}/.. ABSOLUTE)
set(P ${ROOT}/third_party/psprecomp)
file(GLOB GENERATED ${ROOT}/generated/*.c)
if(NOT GENERATED)
  message(FATAL_ERROR "generated/ is empty: run sh port/build.sh on a PC and commit it (private repo only)")
endif()
set(RUNTIME
    ${P}/src/cpu.c ${P}/src/mem.c ${P}/src/dispatch.c ${P}/src/ovl.c ${P}/src/interp.c ${P}/src/ctors.c
    ${P}/src/render.c ${P}/src/render_vk.c ${P}/src/ge_xform.c ${P}/src/vfpu.c
    ${P}/src/hle/hle.c ${P}/src/hle/sysmem.c ${P}/src/hle/threadman.c ${P}/src/hle/display.c
    ${P}/src/hle/ge.c ${P}/src/hle/sascore.c ${P}/src/hle/iofilemgr.c ${P}/src/hle/misc.c)
add_executable(Hunter-3rd main.c vk_present.c audio.c ${ROOT}/port/hle/mhp_hle.c ${ROOT}/port/hle/mhp_at3.c ${ROOT}/port/hle/at3_codec_av.c ${RUNTIME} ${GENERATED})
target_include_directories(Hunter-3rd PRIVATE ${P}/include ${ROOT}/generated ${ROOT}/port/hle)
target_compile_definitions(Hunter-3rd PRIVATE __SWITCH__ _GNU_SOURCE PSP_MEM_FAST)
target_compile_options(Hunter-3rd PRIVATE -O1 -g0 -w -ffp-contract=off -fno-strict-aliasing -fwrapv
    -foptimize-sibling-calls -fno-var-tracking "SHELL:-include ${CMAKE_CURRENT_LIST_DIR}/nx_compat.h")
set_target_properties(Hunter-3rd PROPERTIES C_STANDARD 11 C_EXTENSIONS ON LINKER_LANGUAGE CXX)
set_source_files_properties(${P}/src/render_vk.c ${P}/src/hle/ge.c PROPERTIES COMPILE_OPTIONS -O2)
set_source_files_properties(${P}/src/render.c ${P}/src/ge_xform.c PROPERTIES COMPILE_OPTIONS -O3)
# Music: ATRAC3 / ATRAC3+ decoders from FFmpeg (package switch-ffmpeg).
find_package(PkgConfig REQUIRED)
pkg_check_modules(FFMPEG REQUIRED libavcodec libavutil)
target_include_directories(Hunter-3rd PRIVATE ${FFMPEG_STATIC_INCLUDE_DIRS})
target_link_directories(Hunter-3rd PRIVATE ${FFMPEG_STATIC_LIBRARY_DIRS})
target_link_libraries(Hunter-3rd PRIVATE MesaBO2::Runtime ${FFMPEG_STATIC_LIBRARIES})
nx_generate_nacp(hunter3rd.nacp NAME "Hunter-3rd" AUTHOR "homebrew" VERSION "0.1")
nx_create_nro(Hunter-3rd NACP hunter3rd.nacp)
