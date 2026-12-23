cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
  else()
    message(FATAL_ERROR "Please define VITASDK to point to your SDK path!")
  endif()
endif()

project(lilycam C)
include("${VITASDK}/share/vita.cmake" REQUIRED)

set(VITA_APP_NAME "lily cam")
set(VITA_TITLEID  "LILY00001")
set(VITA_VERSION  "01.40")

add_compile_definitions(LILY_VERSION="1.40")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -std=gnu11 -O3 -mcpu=cortex-a9 -mfpu=neon -ffast-math -Wall")

add_executable(${PROJECT_NAME}
  src/main.c
  src/filter.c
  src/save.c
  src/record.c
  src/gallery.c
  src/player.c
  src/fast.c
)

target_link_libraries(${PROJECT_NAME}
  vita2d
  SceDisplay_stub
  SceGxm_stub
  SceSysmodule_stub
  SceCtrl_stub
  SceTouch_stub
  ScePgf_stub
  ScePvf_stub
  SceCommonDialog_stub
  SceAppUtil_stub
  SceAppMgr_stub
  SceCamera_stub
  ScePower_stub
  SceRtc_stub
  SceAudio_stub
  ScePhotoExport_stub
  SceJpegEnc_stub
  SceAudioIn_stub
  SceMotion_stub
  SceKernelDmacMgr_stub
  freetype
  png
  jpeg
  z
  m
  c
)

# keeps room after the code segment for vita-elf-create (see lilycam.ld)
target_link_options(${PROJECT_NAME} PRIVATE "-Wl,-T,${CMAKE_SOURCE_DIR}/lilycam.ld")

vita_create_self(eboot.bin ${PROJECT_NAME} UNSAFE)
vita_create_vpk(${PROJECT_NAME}.vpk ${VITA_TITLEID} eboot.bin
  VERSION ${VITA_VERSION}
  NAME ${VITA_APP_NAME}
  FILE sce_sys/icon0.png sce_sys/icon0.png
  FILE sce_sys/livearea/contents/bg.png sce_sys/livearea/contents/bg.png
  FILE sce_sys/livearea/contents/startup.png sce_sys/livearea/contents/startup.png
  FILE sce_sys/livearea/contents/template.xml sce_sys/livearea/contents/template.xml
)
