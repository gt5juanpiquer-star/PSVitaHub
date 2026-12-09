cmake_minimum_required(VERSION 3.16)

project(psvitahub_daemon C)
include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

# Pure-C BearSSL 0.6 static library (zero SceLibc, zero POSIX time/urandom, modern TLS 1.2 + ECDSA + ChaCha20/AES-GCM)
file(GLOB_RECURSE BEARSSL_SOURCES
  "${CMAKE_SOURCE_DIR}/third_party/bearssl/src/*.c"
)

# Ultra-lightweight pure-C SceShell (*main) user plugin:
# - ZERO SceLibc_stub (SceShell does NOT load SceLibc!)
# - ZERO SceHttp / SceSsl dependency (BearSSL provides full TLS 1.2 ECDSA/RSA directly over SceNet!)
# - Uses ONLY SceShell-resident SceLibKernel + SceIofilemgr + SceSysmem + SceSysmodule + taihen
set(DAEMON_SOURCES
  daemon_main.c
  ${CMAKE_SOURCE_DIR}/src/common/native_bgdl.c
  daemon_libc_shim.c
  daemon_tls_http.c
  ${CMAKE_SOURCE_DIR}/third_party/minizip/ioapi.c
  ${CMAKE_SOURCE_DIR}/third_party/minizip/unzip.c
  ${BEARSSL_SOURCES}
)

add_executable(psvitahub_daemon ${DAEMON_SOURCES})

set_source_files_properties(
  ${CMAKE_SOURCE_DIR}/third_party/minizip/ioapi.c
  ${CMAKE_SOURCE_DIR}/third_party/minizip/unzip.c
  PROPERTIES
    LANGUAGE C
    COMPILE_DEFINITIONS "NOUNCRYPT;IOAPI_NO_64"
)

set_source_files_properties(
  ${BEARSSL_SOURCES}
  PROPERTIES
    LANGUAGE C
    COMPILE_DEFINITIONS "BR_64=0;BR_LE_UNALIGNED=1;BR_USE_UNIX_TIME=0;BR_USE_GETENTROPY=0;BR_USE_URANDOM=0;BR_USE_WIN32_RAND=0;BR_USE_WIN32_TIME=0;BR_NO_ARITH_SHIFT=0"
    COMPILE_OPTIONS "-O3;-w"
)

target_include_directories(psvitahub_daemon PRIVATE
  ${CMAKE_SOURCE_DIR}/src
  ${CMAKE_SOURCE_DIR}/third_party/minizip
  ${CMAKE_SOURCE_DIR}/third_party/bearssl/inc
  ${CMAKE_SOURCE_DIR}/third_party/bearssl/src
)

target_compile_options(psvitahub_daemon PRIVATE
  -Os -Wall -Wextra -Wno-unused-parameter -fno-builtin -ffunction-sections -fdata-sections
)

target_link_options(psvitahub_daemon PRIVATE
  -nostdlib
  -Wl,-q
  -Wl,--gc-sections
  -Wl,--undefined=module_start
  -Wl,--undefined=module_stop
)

target_link_libraries(psvitahub_daemon
  z
  taihen_stub
  SceNet_stub_weak
  ScePromoterUtil_stub_weak
  SceSysmodule_stub
  SceIofilemgr_stub
  SceLibKernel_stub
  SceKernelModulemgr_stub
  SceKernelThreadMgr_stub
  SceSysmem_stub
  gcc
)

vita_create_self(psvitahub_daemon.suprx psvitahub_daemon
  CONFIG "${CMAKE_CURRENT_SOURCE_DIR}/exports.yml"
  UNSAFE
  STRIPPED
)
