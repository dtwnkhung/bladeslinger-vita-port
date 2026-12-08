cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "VitaSDK toolchain")
  else()
    message(FATAL_ERROR "VITASDK environment variable is not set")
  endif()
endif()

project(bladeslinger_vita C CXX)
include("${VITASDK}/share/vita.cmake" REQUIRED)

set(VITA_APP_NAME "Bladeslinger")
set(VITA_TITLEID  "BSLG00001")
set(VITA_VERSION  "01.00")
set(VITA_MKSFOEX_FLAGS "-d ATTRIBUTE2=12 -s STITLE=Bladeslinger" CACHE STRING "vita-mksfoex flags" FORCE)

option(BSLG_TEST_HARNESS "Enable replay.txt input injection, heartbeat.txt, and PPM capture (test builds only)" OFF)

add_definitions(
  -D_GNU_SOURCE
  -D__POSIX_VISIBLE=999999
  -DFALSOJNI_DEBUGLEVEL=1
  -DDATA_PATH="ux0:data/bladeslinger/"
)
if(BSLG_TEST_HARNESS)
  add_definitions(-DBSLG_TEST_HARNESS=1)
endif()

set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wl,-q -ffunction-sections -fdata-sections -ffp-contract=off -std=gnu11 -O3 -mtune=cortex-a9 -mfpu=neon -g -Wall -Wno-unused-function -Wno-unused-parameter -Wno-pointer-sign -Wno-incompatible-pointer-types")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wl,-q -ffunction-sections -fdata-sections -ffp-contract=off -std=gnu++17 -O3 -mtune=cortex-a9 -mfpu=neon -g -fno-exceptions -Wno-write-strings -Wno-psabi")
set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,-q -Wl,--gc-sections -Wl,-z,max-page-size=0x10000 -Wl,--wrap=memcpy,--wrap=memmove,--wrap=memset -Wl,--defsym=__sce_headroom=0x10000")

set(KUBRIDGE_STUB "${CMAKE_SOURCE_DIR}/third_party/kubridge/libkubridge_stub_weak.a")
if(NOT EXISTS "${KUBRIDGE_STUB}")
  message(FATAL_ERROR "Missing kubridge stub: ${KUBRIDGE_STUB}")
endif()

add_executable(${PROJECT_NAME}
  src/main.c
  src/loader/so_util.c
  src/reimpl/logger.c
  src/reimpl/crash_handler.c
  src/reimpl/bionic_errno.c
  src/reimpl/bionic_io.c
  src/reimpl/bionic_pthread.c
  src/reimpl/bionic_sys.c
  src/reimpl/mono_gc_vita.c
  src/reimpl/atc_decode.c
  src/reimpl/egl_shim.c
  src/reimpl/fmod_vita.c
  src/reimpl/input_vita.c
  src/reimpl/prefs_store.c
  src/reimpl/vita_overlay.c
  src/reimpl/trainer_vita.c
  src/reimpl/test_harness.c
  src/reimpl/dynlib.c
  src/jni/unity_jni.c
  third_party/falso_jni/FalsoJNI.c
  third_party/falso_jni/FalsoJNI_ImplBridge.c
  third_party/falso_jni/FalsoJNI_Logger.c
  third_party/falso_jni/converter.c
)

target_include_directories(${PROJECT_NAME} PRIVATE
  ${CMAKE_SOURCE_DIR}/src
  ${CMAKE_SOURCE_DIR}/third_party/falso_jni
  ${CMAKE_SOURCE_DIR}/third_party/kubridge
)

target_link_libraries(${PROJECT_NAME}
  vitaGL
  vitashark
  SceShaccCgExt
  mathneon
  stdc++
  z
  -Wl,--whole-archive pthread -Wl,--no-whole-archive
  SceDisplay_stub
  SceCtrl_stub
  SceAudio_stub
  SceAvPlayer_stub
  SceGxm_stub
  SceSysmodule_stub
  SceKernelDmacMgr_stub
  SceTouch_stub
  SceAppMgr_stub
  SceAppUtil_stub
  SceCommonDialog_stub
  ScePower_stub
  SceRtc_stub
  SceNet_stub
  SceNetCtl_stub
  SceLibKernel_stub
  SceShaccCg_stub_weak
  taihen_stub
  "${KUBRIDGE_STUB}"
  m
)

set(LIVEAREA_DIR "${CMAKE_SOURCE_DIR}/sce_sys")

vita_create_self(${PROJECT_NAME}.self ${PROJECT_NAME} UNSAFE NOASLR)
vita_create_vpk(${PROJECT_NAME}.vpk ${VITA_TITLEID} ${PROJECT_NAME}.self
  VERSION ${VITA_VERSION}
  NAME ${VITA_APP_NAME}
  FILE "${LIVEAREA_DIR}/icon0.png" sce_sys/icon0.png
  FILE "${LIVEAREA_DIR}/pic0.png" sce_sys/pic0.png
  FILE "${LIVEAREA_DIR}/livearea/contents/bg.png" sce_sys/livearea/contents/bg.png
  FILE "${LIVEAREA_DIR}/livearea/contents/startup.png" sce_sys/livearea/contents/startup.png
  FILE "${LIVEAREA_DIR}/livearea/contents/template.xml" sce_sys/livearea/contents/template.xml
)
