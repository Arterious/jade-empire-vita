cmake_minimum_required(VERSION 3.10)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
  else()
    message(FATAL_ERROR "Please define VITASDK to point to your SDK path!")
  endif()
endif()

project(JadeEmpire C CXX ASM)
include("${VITASDK}/share/vita.cmake" REQUIRED)

option(JE_STOCK_VITAGL "Boot test: link stock vitaGL with stand-ins for the vitaGL-je additions" OFF)
if(JE_STOCK_VITAGL)
  # A separate application, so the installed release stays as it is.
  set(VITA_APP_NAME "Jade Empire (boot test)")
  set(VITA_TITLEID  "JADE00002")
  add_definitions(-DJE_VERSION="0.1.21-boottest" -DJE_STOCK_VITAGL)
else()
  set(VITA_APP_NAME "Jade Empire")
  set(VITA_TITLEID  "JADE00001")
endif()
add_definitions(-DJE_TITLEID="${VITA_TITLEID}")
set(VITA_VERSION  "01.50")
# ATTRIBUTE2=12: extended memory partition, needed for the large newlib heap.
set(VITA_MKSFOEX_FLAGS "-d ATTRIBUTE2=12")

# The toolchain is the softfp VitaSDK world, matching the Android armeabi-v7a
# calling convention, so floats cross the .so boundary without shims.
set(LOADER_FLAGS "-g -Wl,-q -Wl,-z,max-page-size=0x10000 -O2 -Wall -Wno-unused-function -fno-optimize-sibling-calls -D_GNU_SOURCE")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${LOADER_FLAGS}")
# The final link runs through the C++ driver (see LINKER_LANGUAGE below) and
# CMake gives that link CMAKE_CXX_FLAGS, so the same flags go there too: they
# carry -Wl,-z,max-page-size=0x10000, which the shipped eboot was linked with.
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${LOADER_FLAGS}")

include_directories(${CMAKE_SOURCE_DIR}/loader)

add_executable(JadeEmpire
  loader/replace.c
  loader/main.c
  loader/so_util.c
  loader/log.c
  loader/plat_vita.c
  loader/crash.c
  loader/bionic_libc.c
  loader/bionic_stdio.c
  loader/bionic_pthread.c
  loader/android.c
  loader/jni.c
  loader/lang.c
  loader/sdl_glue.c
  loader/gl_glue.c
  loader/gl_glsl.c
  loader/gl_wrap.c
  loader/opensl.c
  loader/input.c
  loader/apk.c
  loader/debugScreen.c
  loader/usercfg.c
  loader/gamepatch.c
  loader/watchdog.c
  loader/clocks.c
  loader/sndcache.c
  loader/guicache.c
  loader/zahead.c
  loader/shaderwarm.c
  loader/vbgpu.c
  loader/glthread.c
  loader/pacing.c
  loader/psvs_stub.S
  loader/directcall.c
  loader/directcall_tramp.S
  loader/d3dq.c
  loader/d3dq_stubs.S
  loader/heap.c
  $<$<BOOL:${JE_STOCK_VITAGL}>:loader/vitagl_je_bootstub.c>
  loader/prof.c
  loader/pf.c
)

# vitaGL's GLSL preprocessor (source/utils/preprocessor/*.cpp) and
# SceShaccCgExt are C++, so the link needs libstdc++: link with the C++ driver.
set_target_properties(JadeEmpire PROPERTIES LINKER_LANGUAGE CXX)

# heap.c wraps newlib's _read_r and _lseek_r so the loader's own stdio reads
# are counted in the [io] card figures (the binary's newlib calls land there).
target_link_options(JadeEmpire PRIVATE -Wl,--wrap=_read_r -Wl,--wrap=_lseek_r -Wl,--wrap=sceKernelCreateThread)
# The default linker script with an extra 64 KB page before the data segment
# (see link/vita.ld): otherwise vita-elf-create can run out of room for the
# SCE data when the code happens to end just below a 64 KB boundary.
target_link_options(JadeEmpire PRIVATE -Wl,-T,${CMAKE_SOURCE_DIR}/link/vita.ld)

# Which vitaGL to link: the installed (vitaGL-je) one, or a given archive.
set(JE_VITAGL_LIB vitaGL CACHE STRING "vitaGL library to link")
target_link_libraries(JadeEmpire
  -Wl,--whole-archive pthread -Wl,--no-whole-archive
  SDL2
  ${JE_VITAGL_LIB}
  vitashark
  SceShaccCgExt
  mathneon
  taihen_stub
  kubridge_stub
  z
  m
  SceAppMgr_stub
  SceAppUtil_stub
  SceAudio_stub
  SceAudioIn_stub
  SceCtrl_stub
  SceCommonDialog_stub
  SceDisplay_stub
  SceGxm_stub
  SceShaccCg_stub
  SceSysmodule_stub
  ScePower_stub
  SceTouch_stub
  SceMotion_stub
  SceHid_stub
  SceIme_stub
  SceKernelDmacMgr_stub
  SceNet_stub
  SceVshBridge_stub
  SceRtc_stub
)

vita_create_self(eboot.bin JadeEmpire UNSAFE)
vita_create_vpk(JadeEmpire.vpk ${VITA_TITLEID} eboot.bin
  VERSION ${VITA_VERSION}
  NAME ${VITA_APP_NAME}
  FILE ${CMAKE_SOURCE_DIR}/assets/loading.gz assets/loading.gz
       ${CMAKE_SOURCE_DIR}/sce_sys/icon0.png sce_sys/icon0.png
       ${CMAKE_SOURCE_DIR}/sce_sys/livearea/contents/bg.png sce_sys/livearea/contents/bg.png
       ${CMAKE_SOURCE_DIR}/sce_sys/livearea/contents/startup.png sce_sys/livearea/contents/startup.png
       ${CMAKE_SOURCE_DIR}/sce_sys/livearea/contents/template.xml sce_sys/livearea/contents/template.xml
)
