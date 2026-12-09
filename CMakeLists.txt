cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain")
  else()
    message(FATAL_ERROR "Please define VITASDK environment variable to point to your VitaSDK path.")
  endif()
endif()

project(PSVitaHub C CXX)
include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

set(VITA_APP_NAME "PS Vita Hub")
set(VITA_TITLEID  "PSVITAHUB")
set(VITA_VERSION  "01.40")
# Unsafe homebrew SFO attributes: full ux0/ur0/bgdl/PromoterUtil access + extended memory budget
set(VITA_MKSFOEX_FLAGS "${VITA_MKSFOEX_FLAGS} -d PARENTAL_LEVEL=1 -d ATTRIBUTE=0 -d ATTRIBUTE2=12")

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Build resident user-space background daemon plugin (psvitahub_daemon.suprx)
add_subdirectory(src/daemon)

set(SOURCES
  src/main.cpp
  src/common/logger.c
  src/common/native_bgdl.c
  src/input/touch_controller.cpp
  src/ui/ps5_renderer.cpp
  src/ui/screens.cpp
  src/net/catalog_manager.cpp
  src/net/reviews_manager.cpp
  src/net/texture_cache.cpp
  src/net/trailer_manager.cpp
  src/net/video_trailer_player.cpp
  src/system/audio_bgm.cpp
  src/system/bgdl_manager.cpp
  src/system/plugin_installer.cpp
  src/system/self_updater.cpp
  src/system/storage_manager.cpp
  third_party/minizip/ioapi.c
  third_party/minizip/unzip.c
)

add_executable(${PROJECT_NAME} ${SOURCES})

set_source_files_properties(
  third_party/minizip/ioapi.c
  third_party/minizip/unzip.c
  PROPERTIES
    LANGUAGE C
    COMPILE_DEFINITIONS "NOUNCRYPT;IOAPI_NO_64"
)

target_include_directories(${PROJECT_NAME} PRIVATE
  ${CMAKE_SOURCE_DIR}/src
  ${CMAKE_SOURCE_DIR}/third_party/stb
  ${CMAKE_SOURCE_DIR}/third_party/minizip
  ${CMAKE_SOURCE_DIR}/third_party/nlohmann
)

target_compile_options(${PROJECT_NAME} PRIVATE
  $<$<COMPILE_LANGUAGE:CXX>:-Os -ffunction-sections -fdata-sections -Wall -Wextra -Wno-unused-parameter -fno-rtti>
  $<$<COMPILE_LANGUAGE:C>:-Os -ffunction-sections -fdata-sections -Wno-unused-parameter>
)

target_link_options(${PROJECT_NAME} PRIVATE -Wl,--gc-sections)

target_link_libraries(${PROJECT_NAME}
  vitaGL
  vitashark
  SceShaccCgExt
  mathneon
  curl
  zstd
  ssl
  crypto
  z
  taihen_stub
  SceGxm_stub
  SceDisplay_stub
  SceAvPlayer_stub
  SceVideodec_stub
  SceAudiodec_stub
  SceAudio_stub
  SceCtrl_stub
  SceTouch_stub
  SceRtc_stub
  ScePower_stub
  SceAppUtil_stub
  SceAppMgr_stub
  SceCommonDialog_stub
  SceIme_stub
  SceSysmodule_stub
  SceIofilemgr_stub
  SceLibKernel_stub
  SceKernelThreadMgr_stub
  SceSysmem_stub
  SceNet_stub
  SceNetCtl_stub
  SceHttp_stub
  SceSsl_stub
  ScePromoterUtil_stub
  SceShellSvc_stub
  SceVshBridge_stub
  SceShaccCg_stub
  SceKernelDmacMgr_stub
  m
  "-Wl,--wrap=invoke_splashscreen"
  "-Wl,--start-group"
  stdc++
  pthread
  "-Wl,--end-group"
)

# UNSAFE is required for ux0:bgdl/t/, SceShellSvc IPMI, and ScePromoterUtility
vita_create_self(${PROJECT_NAME}.self ${PROJECT_NAME} UNSAFE)

set(VPK_EXTRA_FILES
  FILE sce_sys/icon0.png sce_sys/icon0.png
  FILE sce_sys/livearea/contents/bg.png sce_sys/livearea/contents/bg.png
  FILE sce_sys/livearea/contents/startup.png sce_sys/livearea/contents/startup.png
  FILE sce_sys/livearea/contents/template.xml sce_sys/livearea/contents/template.xml
  FILE assets/fonts/Inter-Light.ttf assets/fonts/Inter-Light.ttf
  FILE assets/fonts/Inter-Regular.ttf assets/fonts/Inter-Regular.ttf
  FILE assets/fonts/Inter-Medium.ttf assets/fonts/Inter-Medium.ttf
  FILE assets/fonts/Inter-Bold.ttf assets/fonts/Inter-Bold.ttf
  FILE assets/audio/bgm_ambient.ogg assets/audio/bgm_ambient.ogg
  FILE assets/splash_psvitahub.png assets/splash_psvitahub.png
  FILE assets/certs/roots.pem assets/certs/roots.pem
  FILE "${CMAKE_CURRENT_BINARY_DIR}/src/daemon/psvitahub_daemon.suprx" plugins/psvitahub_daemon.suprx
)

foreach(_plug nonpdrm.skprx 0syscall6.skprx itls.skprx)
  if(EXISTS "${CMAKE_SOURCE_DIR}/assets/plugins/${_plug}")
    list(APPEND VPK_EXTRA_FILES FILE "assets/plugins/${_plug}" "plugins/${_plug}")
  endif()
endforeach()

vita_create_vpk(${PROJECT_NAME}.vpk ${VITA_TITLEID} ${PROJECT_NAME}.self
  VERSION ${VITA_VERSION}
  NAME ${VITA_APP_NAME}
  ${VPK_EXTRA_FILES}
)

if(TARGET psvitahub_daemon.suprx-self)
  add_dependencies(${PROJECT_NAME}.vpk-vpk psvitahub_daemon.suprx-self)
elseif(TARGET psvitahub_daemon.suprx)
  add_dependencies(${PROJECT_NAME}.vpk psvitahub_daemon.suprx)
endif()
