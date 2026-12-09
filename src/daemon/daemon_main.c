/*
 * psvitahub_daemon.suprx — Ultra-lightweight pure-C SceShell (*main) background watcher
 *
 * Design guarantees for SceShell stability:
 * - Zero newlib heap, zero C++ runtime, zero libcurl/OpenSSL inside SceShell.
 * - module_start() ONLY spawns a single low-priority 16 KB stack thread and returns immediately.
 * - Worker waits 15 full seconds after boot before touching ux0: or opening any file.
 * - Watches ux0:data/PSVitaHub/queue/ JSON records and ux0:bgdl/t/<id>/ every 3 seconds:
 *     * .pkg      -> decodes zRIF and writes NoNpDrm work.bin
 *     * data_zip  -> extracts Data Files via minizip into ux0:data/<folder>/ and cleans .zip
 *     * .vpk      -> extracts via minizip, builds head.bin (standalone SHA-1), promotes via ScePromoterUtil
 */

#include <psp2/io/dirent.h>
#include <psp2/io/devctl.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/net/net.h>
#include <psp2/promoterutil.h>
#include <psp2/sysmodule.h>
#include <taihen.h>
#include <zlib.h>

#include "common/version.hpp"
#include "common/native_bgdl.h"
#include "common/vita_minizip64.h"
#include "common/vita_zip_install.h"
#include "daemon_tls_http.h"
#include "unzip.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DAEMON_BUF_SIZE   (32 * 1024)
#define PROXY_PORT        19850
#define QUEUE_DIR         "ux0:data/PSVitaHub/queue"
#define READY_DIR         "ux0:data/PSVitaHub/ready"
#define HEARTBEAT_PATH    "ux0:data/PSVitaHub/daemon_alive.txt"
#define AUDIT_LOG_PATH    "ux0:data/PSVitaHub/daemon_audit.log"
#define DEBUG_LOG_PATH    "ux0:data/PSVitaHub/debug.log"
#define VPK_STAGE_DIR     "ux0:data/psvitahub_vpk"
#define NONPDRM_RIF_NAME  "6488b73b912a753a492e2714e9b38bc7.rif"

static volatile int gRunning = 0;
static volatile int gProxyAlive = 0;
static int gProxyListenSock = -1;
static SceUID gWatcherThread = -1;
static SceUID gProxyThread = -1;
static SceUID gExportHookUid = -1;
static tai_hook_ref_t gExportFileRef;
static SceUID gLaunchByUriHookUid = -1;
static tai_hook_ref_t gLaunchByUriRef;
static SceUID gLaunchByName2HookUid = -1;
static tai_hook_ref_t gLaunchByName2Ref;
static SceUID gLaunchByNameHookUid = -1;
static tai_hook_ref_t gLaunchByNameRef;
static SceUID gLsdbSendHookUid = -1;
static tai_hook_ref_t gLsdbSendHookRef;
/* Native SceShell / SceLsdb notification helpers (verified 3.60 & 3.65 Retail offsets, VitaDB-compatible) */
typedef int (*SceShellNoticeInitFn)(void* data);
typedef int (*SceShellSetUtf8Fn)(void* data, const char* text, SceSize len);
typedef int (*SceShellNoticeCleanFn)(void* data);
typedef int (*SceLsdbSendNoticeFn)(void* data, int flags);

static SceShellNoticeInitFn  gSceShellNoticeInit  = NULL;
static SceShellSetUtf8Fn     gSceShellSetUtf8     = NULL;
static SceShellNoticeCleanFn gSceShellNoticeClean = NULL;
static SceLsdbSendNoticeFn   gSceLsdbSendNotice   = NULL;
static volatile int gSendingOwnNotice = 0;
static volatile uint64_t gLastExportInterceptUs = 0;
static SceKernelLwMutexWork gAuditMtx;
static int gAuditMtxReady = 0;
static SceKernelLwMutexWork gCompMtx;
static int gCompMtxReady = 0;
static void* gDaemonNetMem = NULL;

#define MAX_COMPLETED_NOTES 16
typedef struct {
    uint32_t bgdlId;
    char taskId[64];
    char titleId[16];
    int hasBubble;
    int consumed;
    uint64_t timestampUs;
} CompletedBgdlNote;

static CompletedBgdlNote gCompletedNotes[MAX_COMPLETED_NOTES];
static int gCompletedNoteCount = 0;

static void daemon_log_to_file(const char* filePath, const char* tag, const char* fmt, va_list ap) {
    if (!gAuditMtxReady) {
        if (sceKernelCreateLwMutex(&gAuditMtx, "VitaHubAud", 0, 0, NULL) >= 0) {
            gAuditMtxReady = 1;
        }
    }
    if (gAuditMtxReady) sceKernelLockLwMutex(&gAuditMtx, 1, NULL);

    char msg[512];
    char line[600];
    sceClibVsnprintf(msg, sizeof(msg), fmt, ap);

    unsigned long long ms = (unsigned long long)(sceKernelGetProcessTimeWide() / 1000ULL);
    int len = sceClibSnprintf(line, sizeof(line), "[%10llu ms] [%s] %s\n", ms, tag ? tag : "DAEMON", msg);
    if (len > 0) {
        if ((size_t)len >= sizeof(line)) len = (int)(sizeof(line) - 1);
        sceIoMkdir("ux0:data/PSVitaHub", 0777);
        SceUID fd = sceIoOpen(filePath, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
        if (fd >= 0) {
            sceIoWrite(fd, line, (SceSize)len);
            sceIoClose(fd);
        }
    }

    if (gAuditMtxReady) sceKernelUnlockLwMutex(&gAuditMtx, 1);
}

static void audit_log(const char* fmt, ...) {
    if (!fmt) return;
    va_list ap;
    va_start(ap, fmt);
    daemon_log_to_file(AUDIT_LOG_PATH, "DAEMON", fmt, ap);
    va_end(ap);
}

static void log_debug(const char* tag, const char* fmt, ...) {
    if (!fmt) return;
    va_list ap;
    va_start(ap, fmt);
    daemon_log_to_file(DEBUG_LOG_PATH, tag, fmt, ap);
    va_end(ap);
}

/* Static buffers keep SceShell stack and heap pressure near zero */
static uint8_t gIoBuf[DAEMON_BUF_SIZE];
static char gJsonBuf[8192];
static char gOutJsonBuf[8192];
static char gQueueWriteReadBuf[8192];
static SceKernelLwMutexWork gQueueWriteMutex;
static int gQueueWriteReady;

/* Standard 1072-byte fake package head.bin template */
static const uint8_t kHeadTemplate[1072] = {
    0x7f,0x50,0x4b,0x47,0x00,0x00,0x00,0x01,0x00,0x00,0x02,0x80,0x00,0x00,0x00,0x0b,
    0x00,0x00,0x01,0x90,0x00,0x00,0x00,0x03,0x00,0x00,0x00,0x00,0x00,0x01,0x90,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x0a,0x90,0x00,0x00,0x00,0x00,0x00,0x00,0x03,0x10,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0xa6,0x89,0x94,0x38,0x19,0xf2,0xdd,0x05,0x87,0x94,0xb0,0xb6,0x7f,0xc9,0x30,0x76,
    0xdc,0x2f,0x22,0xf2,0x25,0x40,0xc6,0xdf,0x94,0xcb,0xb7,0x78,0xf8,0xa2,0x54,0x95,
    0x8c,0xe6,0xfd,0x74,0x81,0x0c,0xf7,0x9d,0x47,0xb2,0x86,0x60,0x3c,0x2e,0x00,0xbb,
    0xa2,0x07,0x59,0x51,0xe7,0x95,0xa4,0xed,0x83,0x50,0x35,0xbc,0x65,0x63,0xfe,0x70,
    0x8b,0xab,0x0c,0x49,0x73,0x9d,0xa3,0xc9,0x1f,0x74,0x48,0x22,0x70,0x93,0xfc,0xe9,
    0x40,0xca,0x74,0x97,0xba,0xf1,0xde,0x1c,0xaa,0x67,0xb7,0x41,0x78,0xd7,0x15,0x68,
    0x7f,0x65,0x78,0x74,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x40,0x00,0x00,0x01,0x80,
    0x00,0x00,0x01,0x00,0x00,0x00,0x04,0x10,0x00,0x00,0x00,0x00,0x00,0x00,0x0d,0xe0,
    0x00,0x00,0x00,0x00,0xc0,0x00,0x00,0x02,0x00,0x00,0x04,0x20,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
    0x0a,0xa2,0xcb,0x21,0x8b,0x37,0x06,0x2d,0x3e,0x05,0xfa,0x11,0x72,0x72,0x88,0x85,
    0xc9,0x7b,0x03,0x99,0xa0,0x70,0x9c,0xf8,0xcf,0x9d,0x41,0x01,0xd6,0x17,0x9f,0xd3,
    0x57,0x79,0x67,0xf9,0xb6,0xf8,0x56,0x3d,0xca,0xfc,0xa1,0x98,0xe2,0xc7,0xcf,0xd6,
    0x2e,0x1b,0xd6,0x1b,0xbe,0x6f,0xc1,0x92,0xbe,0xe0,0xb3,0xc2,0xe5,0x65,0x5a,0x45,
    0xd9,0x88,0xb4,0x97,0x5e,0x16,0x31,0x3d,0xa2,0x3e,0x16,0xae,0xd4,0xb7,0xd5,0x36,
    0xe3,0xac,0x80,0x8f,0x18,0xfe,0xad,0x1a,0x85,0x20,0xce,0xee,0xda,0x5d,0xb7,0x95,
    0x46,0x34,0xcc,0x49,0x52,0x09,0xf6,0xeb,0xa5,0x0a,0xe5,0x7c,0xb5,0x7f,0xaf,0x6f,
    0x4c,0x06,0x8c,0xe4,0xd8,0x5a,0x03,0xaf,0x92,0x4e,0x95,0x5b,0xbc,0xe0,0xc2,0xac,
    0xff,0x12,0x95,0x31,0x92,0xad,0x06,0xe8,0x17,0x2c,0xb1,0xdc,0x36,0xa4,0xc3,0x9b,
    0xe2,0x3e,0x2b,0xec,0x65,0x53,0xeb,0x58,0x84,0x49,0x09,0x0b,0xf4,0xc6,0xb4,0x02,
    0x70,0xf3,0x64,0x58,0x75,0x14,0x00,0xf8,0x68,0x88,0x46,0x7e,0x5c,0xbc,0xbe,0x8b,
    0x5f,0xac,0xe0,0xe4,0xa6,0xf5,0x77,0xdd,0xd9,0xe5,0xaf,0x05,0xf0,0x5d,0xae,0x22,
    0x7f,0xb4,0xd1,0x1c,0x7f,0xcc,0x3e,0x98,0x55,0xb9,0x69,0xd2,0xd2,0x10,0x55,0x45,
    0x4b,0x3c,0x95,0x70,0xb7,0xc3,0xdb,0xfe,0x23,0xaf,0xcd,0x27,0xa2,0xd3,0xac,0x8c,
    0x11,0x09,0xbf,0xf6,0xb2,0x01,0x62,0x09,0xc1,0xda,0xfd,0xa7,0x47,0xa9,0x48,0xf4,
    0x46,0x26,0x06,0xf2,0x76,0x4d,0xfe,0x6f,0x3f,0x10,0xb0,0x1c,0x1a,0xde,0x73,0x8b,
    0x14,0x73,0x3c,0x39,0xb6,0xc6,0x1b,0xa1,0x65,0x99,0xb8,0x33,0xac,0xb8,0x16,0xb4,
    0xe6,0xa5,0xec,0x02,0x0b,0x5b,0x70,0x23,0xeb,0x24,0x1a,0xf7,0x8c,0xda,0x55,0x96,
    0xdd,0x4b,0x1c,0x85,0x83,0x49,0x01,0xb2,0x39,0xbc,0x31,0x3b,0xe8,0xf1,0x5a,0x49,
    0xcc,0xcf,0x0f,0x85,0x5f,0x54,0x79,0xe8,0x31,0x8d,0x57,0x1b,0xb1,0xc2,0x93,0x87,
    0xe2,0xe6,0x56,0xcf,0x92,0x51,0xfc,0x49,0x94,0xcd,0xb5,0x04,0x1b,0x04,0x47,0xf7,
    0xb4,0xd2,0x67,0x31,0x54,0xf0,0xad,0x3a,0xd4,0x25,0x8c,0xed,0xe9,0x9b,0x12,0xfc,
    0x47,0x1c,0xfc,0x6e,0x81,0x29,0x8b,0x39,0xab,0xbb,0xf0,0x35,0x00,0x87,0x88,0x87,
    0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x04,0x00,0x00,0x00,0x02,0x00,0x00,0x00,0x02,
    0x00,0x00,0x00,0x04,0x00,0x00,0x00,0x15,0x00,0x00,0x00,0x03,0x00,0x00,0x00,0x04,
    0x00,0x00,0x00,0x0e,0x00,0x00,0x00,0x04,0x00,0x00,0x00,0x08,0x00,0x00,0x00,0x00,
    0x00,0x01,0x90,0x00,0x00,0x00,0x00,0x05,0x00,0x00,0x00,0x04,0x19,0x67,0x01,0x00,
    0x00,0x00,0x00,0x08,0x00,0x00,0x00,0x08,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x09,0x00,0x00,0x00,0x08,0x00,0x00,0x00,0x00,0x00,0x00,0x24,0x00,
    0x00,0x00,0x00,0x0d,0x00,0x00,0x00,0x28,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xb0,
    0x1a,0x92,0x07,0x04,0x61,0x0c,0x9d,0x14,0x55,0x8e,0x17,0x74,0xb6,0x44,0xd2,0x5c,
    0x93,0xf3,0xc1,0x58,0x0f,0x91,0x22,0x2f,0xfd,0xb4,0x42,0xaa,0x64,0xfc,0x8a,0xd0,
    0x00,0x00,0x00,0x0f,0x00,0x00,0x00,0x48,0x00,0x00,0x05,0x90,0x00,0x00,0x03,0x20,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x01,0x01,0x01,0x01,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0xbe,0x9a,0x07,0x26,0x1a,0x91,0xd6,0x35,0x93,0xcd,0x59,0xf4,0x13,0x23,0x34,0x05,
    0x5b,0xc4,0xf5,0xc3,0x31,0xf3,0xf9,0xf1,0x7e,0xdb,0x7f,0x53,0x0f,0x1a,0x0a,0x79,
    0x00,0x00,0x00,0x10,0x00,0x00,0x00,0x38,0x00,0x00,0x0a,0x30,0x00,0x00,0x00,0x60,
    0xc2,0x00,0x00,0x00,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0xc3,0x2a,0xa0,0xf7,0x3a,0x41,0x84,0x7c,0xb8,0x66,0x43,0x7b,0xca,0xcd,0x68,0x5e,
    0x44,0xab,0xd9,0x85,0xc9,0x6b,0xad,0x33,0xa9,0xbc,0x88,0xc6,0x75,0xc5,0x23,0x9e,
    0x00,0x00,0x00,0x11,0x00,0x00,0x00,0x28,0x01,0x72,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x7a,0xfe,0xf5,0x79,0x30,0xaf,0x76,0xe0,0x46,0xfc,0x75,0xdf,0x08,0x4e,0xb8,0x45,
    0x3d,0x4f,0xcb,0xf4,0x3d,0x9b,0xfa,0x5f,0x61,0x99,0x6a,0xde,0x9c,0x2e,0x1a,0x9c,
    0x19,0x15,0x10,0x1d,0x71,0xe6,0xc0,0x5a,0x84,0x3d,0x20,0xe8,0xae,0x1e,0x1c,0x71,
    0x94,0xee,0xbc,0x73,0x4d,0x2c,0x46,0xbf,0x3c,0xf3,0x5b,0x30,0x3a,0xc3,0x18,0x20,
    0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
    0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff
};

/* 1024-byte NoPayStation preset dictionary for zRIF */
static const uint8_t kZrifDict[1024] = {
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    48,48,48,48,57,0,0,0,0,0,0,0,0,0,0,0,
    48,48,48,48,54,48,48,48,48,55,48,48,48,48,56,0,
    48,48,48,48,51,48,48,48,48,52,48,48,48,48,53,48,
    95,48,48,45,65,68,68,67,79,78,84,48,48,48,48,50,
    45,80,67,83,71,48,48,48,48,48,48,48,48,48,48,49,
    45,80,67,83,69,48,48,48,45,80,67,83,70,48,48,48,
    45,80,67,83,67,48,48,48,45,80,67,83,68,48,48,48,
    45,80,67,83,65,48,48,48,45,80,67,83,66,48,48,48,
    0,1,0,1,0,1,0,2,239,205,171,137,103,69,35,1
};

/* Standalone SHA-1 (zero OpenSSL dependency inside SceShell) */
static uint32_t rol32(uint32_t v, unsigned n) { return (v << n) | (v >> (32u - n)); }

static void sha1_block(uint32_t h[5], const uint8_t blk[64]) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) {
        w[i] = ((uint32_t)blk[i * 4] << 24) | ((uint32_t)blk[i * 4 + 1] << 16) |
               ((uint32_t)blk[i * 4 + 2] << 8) | (uint32_t)blk[i * 4 + 3];
    }
    for (int i = 16; i < 80; ++i) {
        w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
        uint32_t f, k;
        if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
        else if (i < 40) { f = b ^ c ^ d;            k = 0x6ED9EBA1u; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
        else             { f = b ^ c ^ d;            k = 0xCA62C1D6u; }
        uint32_t t = rol32(a, 5) + f + e + k + w[i];
        e = d; d = c; c = rol32(b, 30); b = a; a = t;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

static void sha1_compute(const uint8_t* data, size_t len, uint8_t out[20]) {
    uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    uint8_t tail[128];
    size_t i = 0;
    while (i + 64 <= len) {
        sha1_block(h, data + i);
        i += 64;
    }
    size_t rem = len - i;
    sceClibMemset(tail, 0, sizeof(tail));
    if (rem > 0) sceClibMemcpy(tail, data + i, rem);
    tail[rem] = 0x80;
    size_t total = (rem < 56) ? 64 : 128;
    uint64_t bits = (uint64_t)len * 8ULL;
    for (int b = 0; b < 8; ++b) {
        tail[total - 1 - b] = (uint8_t)((bits >> (b * 8)) & 0xFFu);
    }
    sha1_block(h, tail);
    if (total == 128) sha1_block(h, tail + 64);
    for (int j = 0; j < 5; ++j) {
        out[j * 4]     = (uint8_t)(h[j] >> 24);
        out[j * 4 + 1] = (uint8_t)(h[j] >> 16);
        out[j * 4 + 2] = (uint8_t)(h[j] >> 8);
        out[j * 4 + 3] = (uint8_t)(h[j]);
    }
}

static void fpkg_hmac(const uint8_t* data, size_t len, uint8_t out[16]) {
    uint8_t sha1[20], buf[64];
    sha1_compute(data, len, sha1);
    sceClibMemset(buf, 0, sizeof(buf));
    sceClibMemcpy(&buf[0], &sha1[4], 8);
    sceClibMemcpy(&buf[8], &sha1[4], 8);
    sceClibMemcpy(&buf[16], &sha1[12], 4);
    buf[20] = sha1[16]; buf[21] = sha1[1]; buf[22] = sha1[2]; buf[23] = sha1[3];
    sceClibMemcpy(&buf[24], &buf[16], 8);
    sha1_compute(buf, sizeof(buf), sha1);
    sceClibMemcpy(out, sha1, 16);
}

static uint16_t rd_le16(const uint8_t* p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t rd_le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint32_t rd_be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int path_exists(const char* path) {
    SceIoStat st;
    return sceIoGetstat(path, &st) >= 0;
}

static int is_valid_title_id(const char* tid) {
    if (!tid) return 0;
    size_t n = strlen(tid);
    if (n != 9) return 0;
    for (size_t i = 0; i < 9; ++i) {
        char c = tid[i];
        int ok = ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'));
        if (!ok) return 0;
    }
    return 1;
}

static int is_bubble_installed(const char* tid) {
    if (!is_valid_title_id(tid)) return 0;
    char p[96];
    sceClibSnprintf(p, sizeof(p), "ux0:app/%s/eboot.bin", tid);
    if (path_exists(p)) return 1;
    sceClibSnprintf(p, sizeof(p), "ux0:app/%s/sce_sys/param.sfo", tid);
    return path_exists(p);
}

static int daemon_module_get_offset(SceUID modid, SceSize segidx, uint32_t offset, void* stub_out) {
    if (segidx > 3 || !stub_out) return -1;
    SceKernelModuleInfo kinfo;
    sceClibMemset(&kinfo, 0, sizeof(kinfo));
    kinfo.size = sizeof(kinfo);
    int res = sceKernelGetModuleInfo(modid, &kinfo);
    if (res < 0) return res;
    if (offset > kinfo.segments[segidx].memsz) return -3;
    *(uint32_t*)stub_out = (uint32_t)((uintptr_t)kinfo.segments[segidx].vaddr + offset);
    return 0;
}

/*
 * Send a 100% native PS Vita LiveArea notification via SceLsdb (0x315B9FD6) with:
 * - Real game icon (ux0:app/<TITLE_ID>/sce_sys/icon0.png or fallback icon)
 * - Custom Spanish completion text (ZERO mention of [Foto]!)
 * - Direct launch of the installed game when tapped (data[0x28]=0x02, data[0xC8]=0x20000, data[0xCC]=titleId)
 *   or purely informational notice (data[0x28]=0x00) when no app bubble exists.
 */
static int send_native_game_notification(const char* titleId,
                                          const char* displayTitle,
                                          const char* subtitleMsg,
                                          int openGameOnTap) {
    if (!gSceShellNoticeInit || !gSceShellSetUtf8 || !gSceShellNoticeClean || !gSceLsdbSendNotice) {
        return 0;
    }

    int hasValidTid = is_valid_title_id(titleId);
    const char* senderTid = hasValidTid ? titleId : "PSVITAHUB";

    char iconPath[160];
    iconPath[0] = '\0';
    if (hasValidTid) {
        sceClibSnprintf(iconPath, sizeof(iconPath), "ux0:app/%s/sce_sys/icon0.png", titleId);
        if (!path_exists(iconPath)) iconPath[0] = '\0';
    }
    if (iconPath[0] == '\0' && path_exists("ux0:bgdl/icon_staged.png")) {
        sceClibSnprintf(iconPath, sizeof(iconPath), "ux0:bgdl/icon_staged.png");
    }
    if (iconPath[0] == '\0') {
        sceClibSnprintf(iconPath, sizeof(iconPath), "ux0:bgdl/icon0.png");
    }

    char msg[192];
    if (displayTitle && displayTitle[0] && subtitleMsg && subtitleMsg[0]) {
        sceClibSnprintf(msg, sizeof(msg), "%s — %s", displayTitle, subtitleMsg);
    } else if (subtitleMsg && subtitleMsg[0]) {
        sceClibSnprintf(msg, sizeof(msg), "%s", subtitleMsg);
    } else {
        sceClibSnprintf(msg, sizeof(msg), "Instalado en LiveArea. Pulsa para jugar.");
    }

    uint8_t data[0x100];
    sceClibMemset(data, 0, sizeof(data));
    gSceShellNoticeInit(data);

    gSceShellSetUtf8(&data[0x00], senderTid, strlen(senderTid));
    gSceShellSetUtf8(&data[0x0C], "PSVHUB", 6);
    data[0x2C] = 0x01;
    gSceShellSetUtf8(&data[0x30], iconPath, strlen(iconPath));
    gSceShellSetUtf8(&data[0xBC], msg, strlen(msg));

    if (openGameOnTap && hasValidTid) {
        *(uint32_t*)(&data[0x28]) = 0x02u;      /* Enable direct App launch on tap */
        *(uint32_t*)(&data[0xC8]) = 0x00020000u; /* Launch directly into game */
        gSceShellSetUtf8(&data[0xCC], titleId, strlen(titleId));
        gSceShellSetUtf8(&data[0xD8], "", 0);
    } else {
        *(uint32_t*)(&data[0x28]) = 0x00u;      /* Informational only — never opens Photos */
    }
    *(uint32_t*)(&data[0xFC]) = 0x10u;

    gSendingOwnNotice = 1;
    int rSend = gSceLsdbSendNotice(data, 1);
    gSendingOwnNotice = 0;

    gSceShellNoticeClean(data);
    audit_log("Sent native SceLsdb notice: tid='%s' open=%d icon='%s' msg='%s' -> ret=0x%08X",
              senderTid, (openGameOnTap && hasValidTid) ? 1 : 0, iconPath, msg, (unsigned)rSend);
    return rSend >= 0;
}

static int read_sfo_ids(const char* sfoPath, char* outTid, size_t tidCap, char* outCid, size_t cidCap,
                        char* outVersion, size_t versionCap) {
    if (outTid && tidCap > 0) outTid[0] = '\0';
    if (outCid && cidCap > 0) outCid[0] = '\0';
    if (outVersion && versionCap > 0) outVersion[0] = '\0';
    SceUID fd = sceIoOpen(sfoPath, SCE_O_RDONLY, 0);
    if (fd < 0) return 0;
    uint8_t* buf = (uint8_t*)malloc(32 * 1024);
    if (!buf) { sceIoClose(fd); return 0; }
    int sfoLen = sceIoRead(fd, buf, 32 * 1024);
    sceIoClose(fd);
    if (sfoLen < 0x14 || sceClibMemcmp(buf, "\0PSF", 4) != 0) {
        free(buf);
        return 0;
    }
    uint32_t keyOff = rd_le32(&buf[8]);
    uint32_t dataOff = rd_le32(&buf[12]);
    uint32_t count = rd_le32(&buf[16]);
    for (uint32_t i = 0; i < count && (0x14u + i * 16u + 16u) <= (uint32_t)sfoLen; ++i) {
        size_t e = 0x14u + i * 16u;
        uint16_t k = rd_le16(&buf[e]);
        uint32_t dlen = rd_le32(&buf[e + 4]);
        uint32_t doff = rd_le32(&buf[e + 12]);
        if (keyOff + k >= (uint32_t)sfoLen || dataOff + doff >= (uint32_t)sfoLen ||
            dlen > (uint32_t)sfoLen - (dataOff + doff)) continue;
        const char* kn = (const char*)&buf[keyOff + k];
        if (outTid && strcmp(kn, "TITLE_ID") == 0 && dlen > 0) {
            size_t cpy = (dlen < tidCap) ? (size_t)dlen : (tidCap - 1);
            sceClibMemcpy(outTid, &buf[dataOff + doff], cpy);
            outTid[cpy] = '\0';
        } else if (outCid && strcmp(kn, "CONTENT_ID") == 0 && dlen > 0) {
            size_t cpy = (dlen < cidCap) ? (size_t)dlen : (cidCap - 1);
            sceClibMemcpy(outCid, &buf[dataOff + doff], cpy);
            outCid[cpy] = '\0';
        } else if (outVersion && versionCap > 0 && strcmp(kn, "APP_VER") == 0 && dlen > 0) {
            size_t cpy = (dlen < versionCap) ? (size_t)dlen : (versionCap - 1);
            sceClibMemcpy(outVersion, &buf[dataOff + doff], cpy);
            outVersion[cpy] = '\0';
        }
    }
    free(buf);
    return (outTid && is_valid_title_id(outTid)) || (outVersion && outVersion[0]);
}

static void record_completed_note(uint32_t bgdlId, const char* taskId, const char* titleId, int hasBubble) {
    if (!gCompMtxReady) {
        if (sceKernelCreateLwMutex(&gCompMtx, "VitaHubCmp", 0, 0, NULL) >= 0) {
            gCompMtxReady = 1;
        }
    }
    if (gCompMtxReady) sceKernelLockLwMutex(&gCompMtx, 1, NULL);

    uint64_t nowUs = sceKernelGetProcessTimeWide();
    int idx = -1;
    for (int i = 0; i < gCompletedNoteCount; ++i) {
        if ((bgdlId > 0 && gCompletedNotes[i].bgdlId == bgdlId) ||
            (taskId && taskId[0] && strcmp(gCompletedNotes[i].taskId, taskId) == 0)) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        if (gCompletedNoteCount < MAX_COMPLETED_NOTES) {
            idx = gCompletedNoteCount++;
        } else {
            /* Evict oldest entry */
            idx = 0;
            for (int i = 1; i < MAX_COMPLETED_NOTES; ++i) {
                if (gCompletedNotes[i].timestampUs < gCompletedNotes[idx].timestampUs) idx = i;
            }
        }
        sceClibMemset(&gCompletedNotes[idx], 0, sizeof(gCompletedNotes[idx]));
    }

    if (bgdlId > 0) gCompletedNotes[idx].bgdlId = bgdlId;
    if (taskId && taskId[0]) sceClibSnprintf(gCompletedNotes[idx].taskId, sizeof(gCompletedNotes[idx].taskId), "%s", taskId);
    if (titleId && is_valid_title_id(titleId)) {
        sceClibSnprintf(gCompletedNotes[idx].titleId, sizeof(gCompletedNotes[idx].titleId), "%s", titleId);
    }
    gCompletedNotes[idx].hasBubble = hasBubble ? 1 : 0;
    gCompletedNotes[idx].consumed = 0;
    gCompletedNotes[idx].timestampUs = nowUs;

    if (gCompMtxReady) sceKernelUnlockLwMutex(&gCompMtx, 1);
    audit_log("Recorded completed note: bgdlId=%u task='%s' tid='%s' hasBubble=%d",
              (unsigned)bgdlId, taskId ? taskId : "",
              (titleId && is_valid_title_id(titleId)) ? titleId : "", hasBubble ? 1 : 0);
}

static int lookup_completed_note_for_launch(const char* hintStr, char* outTid, size_t tidCap, int* outHasBubble) {
    if (outTid && tidCap > 0) outTid[0] = '\0';
    if (outHasBubble) *outHasBubble = 0;
    if (!gCompMtxReady) return 0;

    sceKernelLockLwMutex(&gCompMtx, 1, NULL);
    int best = -1;
    /* 1) Prefer exact match by taskId or %08x folder id in URI/param hint */
    if (hintStr && hintStr[0]) {
        for (int i = 0; i < gCompletedNoteCount; ++i) {
            if (gCompletedNotes[i].taskId[0] && strstr(hintStr, gCompletedNotes[i].taskId) != NULL) {
                best = i;
                break;
            }
            if (gCompletedNotes[i].bgdlId > 0) {
                char hex[16];
                sceClibSnprintf(hex, sizeof(hex), "%08x", (unsigned)gCompletedNotes[i].bgdlId);
                if (strstr(hintStr, hex) != NULL) {
                    best = i;
                    break;
                }
            }
        }
    }
    /* 2) Otherwise select most recent unconsumed completed PSVitaHub BGDL notification */
    if (best < 0) {
        uint64_t newest = 0;
        for (int i = 0; i < gCompletedNoteCount; ++i) {
            if (!gCompletedNotes[i].consumed && gCompletedNotes[i].timestampUs >= newest) {
                newest = gCompletedNotes[i].timestampUs;
                best = i;
            }
        }
    }
    int found = 0;
    if (best >= 0) {
        found = 1;
        if (outTid && tidCap > 0) {
            sceClibSnprintf(outTid, tidCap, "%s", gCompletedNotes[best].titleId);
        }
        int hasB = gCompletedNotes[best].hasBubble;
        if (!hasB && is_valid_title_id(gCompletedNotes[best].titleId) &&
            is_bubble_installed(gCompletedNotes[best].titleId)) {
            hasB = 1;
            gCompletedNotes[best].hasBubble = 1;
        }
        if (outHasBubble) *outHasBubble = hasB;
        gCompletedNotes[best].consumed = 1;
    }
    sceKernelUnlockLwMutex(&gCompMtx, 1);
    return found;
}

static void make_dirs(const char* path) {
    char tmp[320];
    size_t len = strlen(path);
    if (len >= sizeof(tmp)) len = sizeof(tmp) - 1;
    sceClibMemcpy(tmp, path, len);
    tmp[len] = '\0';
    for (size_t i = 4; i < len; ++i) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            sceIoMkdir(tmp, 0777);
            tmp[i] = '/';
        }
    }
    sceIoMkdir(tmp, 0777);
}

static void remove_tree_depth(const char* path, int depth) {
    if (depth > 8) return;
    SceIoStat st;
    if (sceIoGetstat(path, &st) < 0) return;
    if (!SCE_S_ISDIR(st.st_mode)) {
        sceIoRemove(path);
        return;
    }
    SceUID dfd = sceIoDopen(path);
    if (dfd >= 0) {
        SceIoDirent ent;
        while (sceIoDread(dfd, &ent) > 0) {
            if (strcmp(ent.d_name, ".") == 0 || strcmp(ent.d_name, "..") == 0) continue;
            char child[320];
            sceClibSnprintf(child, sizeof(child), "%s/%s", path, ent.d_name);
            remove_tree_depth(child, depth + 1);
        }
        sceIoDclose(dfd);
    }
    sceIoRmdir(path);
}

static int write_file_bytes(const char* path, const uint8_t* data, size_t len) {
    char parent[320];
    const char* slash = strrchr(path, '/');
    if (slash) {
        size_t plen = (size_t)(slash - path);
        if (plen < sizeof(parent)) {
            sceClibMemcpy(parent, path, plen);
            parent[plen] = '\0';
            make_dirs(parent);
        }
    }
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) return 0;
    size_t done = 0;
    while (done < len) {
        int n = sceIoWrite(fd, data + done, (SceSize)(len - done));
        if (n <= 0) { sceIoClose(fd); return 0; }
        done += (size_t)n;
    }
    sceIoClose(fd);
    return 1;
}

static int json_get_str(const char* json, const char* key, char* out, size_t outCap) {
    char needle[64];
    out[0] = '\0';
    sceClibSnprintf(needle, sizeof(needle), "\"%s\"", key);
    const char* p = strstr(json, needle);
    if (!p) return 0;
    p = strchr(p + strlen(needle), ':');
    if (!p) return 0;
    ++p;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p != '\"') return 0;
    ++p;
    size_t w = 0;
    while (*p && *p != '\"' && w + 1 < outCap) {
        char c = *p++;
        if (c == '\\' && *p) {
            c = *p++;
            if (c == 'n') c = '\n';
            else if (c == 'r') c = '\r';
            else if (c == 't') c = '\t';
        }
        out[w++] = c;
    }
    out[w] = '\0';
    return w > 0;
}

static uint64_t json_get_u64(const char* json, const char* key) {
    char needle[64];
    sceClibSnprintf(needle, sizeof(needle), "\"%s\"", key);
    const char* p = strstr(json, needle);
    if (!p) return 0;
    p = strchr(p + strlen(needle), ':');
    if (!p) return 0;
    ++p;
    while (*p == ' ' || *p == '\t') ++p;
    uint64_t v = 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10ULL + (uint64_t)(*p - '0');
        ++p;
    }
    return v;
}

typedef struct {
    char taskId[64];
    char gameId[64];
    char title[160];
    char titleId[16];
    char contentId[64];
    char platform[24];
    char kind[16];
    char url[512];
    char extractPath[192];
    char zrif[512];
    char bgdlFolder[16];
    char status[24];
    char statusText[160];
    char previousVersion[24];
    uint32_t bgdlId;
    uint64_t downloadedBytes;
    uint64_t totalBytes;
    uint32_t speedBps;
    int progressPct;
} DaemonRecord;

static int read_queue_record_buf(const char* path, DaemonRecord* rec, char* buf, size_t bufCap) {
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return 0;
    int n = sceIoRead(fd, buf, (SceSize)(bufCap - 1));
    sceIoClose(fd);
    if (n <= 2) return 0;
    buf[n] = '\0';

    sceClibMemset(rec, 0, sizeof(*rec));
    json_get_str(buf, "task_id", rec->taskId, sizeof(rec->taskId));
    json_get_str(buf, "game_id", rec->gameId, sizeof(rec->gameId));
    json_get_str(buf, "title", rec->title, sizeof(rec->title));
    json_get_str(buf, "title_id", rec->titleId, sizeof(rec->titleId));
    json_get_str(buf, "content_id", rec->contentId, sizeof(rec->contentId));
    json_get_str(buf, "platform", rec->platform, sizeof(rec->platform));
    if (!json_get_str(buf, "kind", rec->kind, sizeof(rec->kind))) {
        json_get_str(buf, "type", rec->kind, sizeof(rec->kind));
    }
    json_get_str(buf, "url", rec->url, sizeof(rec->url));
    json_get_str(buf, "extract_path", rec->extractPath, sizeof(rec->extractPath));
    json_get_str(buf, "zrif", rec->zrif, sizeof(rec->zrif));
    json_get_str(buf, "bgdl_folder", rec->bgdlFolder, sizeof(rec->bgdlFolder));
    json_get_str(buf, "status", rec->status, sizeof(rec->status));
    json_get_str(buf, "previous_version", rec->previousVersion, sizeof(rec->previousVersion));
    json_get_str(buf, "status_text", rec->statusText, sizeof(rec->statusText));
    rec->bgdlId = (uint32_t)json_get_u64(buf, "bgdl_id");
    rec->downloadedBytes = json_get_u64(buf, "downloaded_bytes");
    rec->totalBytes = json_get_u64(buf, "total_bytes");
    rec->speedBps = (uint32_t)json_get_u64(buf, "speed_bps");
    rec->progressPct = (int)json_get_u64(buf, "progress_pct");
    return rec->taskId[0] != '\0';
}

static int read_queue_record(const char* path, DaemonRecord* rec) {
    return read_queue_record_buf(path, rec, gJsonBuf, sizeof(gJsonBuf));
}

static int append_json_string(char* output, size_t capacity, size_t* used,
                              const char* key, const char* value) {
    int prefix = sceClibSnprintf(output + *used, capacity - *used, "  \"%s\": \"", key);
    if (prefix < 0 || (size_t)prefix >= capacity - *used) return 0;
    *used += (size_t)prefix;
    while (*value) {
        unsigned char c = (unsigned char)*value++;
        if (capacity - *used < 6) return 0;
        if (c == '\"' || c == '\\') {
            output[(*used)++] = '\\';
        } else if (c == '\n' || c == '\r' || c == '\t') {
            output[(*used)++] = '\\';
            c = c == '\n' ? 'n' : (c == '\r' ? 'r' : 't');
        } else if (c < 0x20) {
            c = ' ';
        }
        output[(*used)++] = (char)c;
    }
    if (capacity - *used < 4) return 0;
    output[(*used)++] = '\"';
    output[(*used)++] = ',';
    output[(*used)++] = '\n';
    return 1;
}

static void write_queue_record_atomic(const char* finalPath, const DaemonRecord* rec) {
    if (!gQueueWriteReady || sceKernelLockLwMutex(&gQueueWriteMutex, 1, NULL) < 0) return;
    if (!path_exists(finalPath)) goto done;
    if (rec->bgdlFolder[0] && strcmp(rec->status, "downloading") == 0) {
        DaemonRecord current;
        if (!read_queue_record_buf(finalPath, &current, gQueueWriteReadBuf, sizeof(gQueueWriteReadBuf)) || current.bgdlId != rec->bgdlId ||
            strcmp(current.bgdlFolder, rec->bgdlFolder) != 0 ||
            (strcmp(current.status, "queued") != 0 && strcmp(current.status, "downloading") != 0) ||
            current.downloadedBytes > rec->downloadedBytes) goto done;
        char folder[96];
        sceClibSnprintf(folder, sizeof(folder), "ux0:bgdl/t/%s", rec->bgdlFolder);
        if (!path_exists(folder)) goto done;
    }

    const struct { const char* key; const char* value; } fields[] = {
        { "task_id", rec->taskId }, { "game_id", rec->gameId }, { "title", rec->title },
        { "title_id", rec->titleId }, { "content_id", rec->contentId }, { "platform", rec->platform },
        { "kind", rec->kind }, { "url", rec->url }, { "extract_path", rec->extractPath },
        { "zrif", rec->zrif }, { "bgdl_folder", rec->bgdlFolder }, { "status", rec->status },
        { "status_text", rec->statusText }, { "previous_version", rec->previousVersion },
    };
    gOutJsonBuf[0] = '{';
    gOutJsonBuf[1] = '\n';
    size_t used = 2;
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        if (!append_json_string(gOutJsonBuf, sizeof(gOutJsonBuf), &used, fields[i].key, fields[i].value)) goto done;
    }
    int tail = sceClibSnprintf(gOutJsonBuf + used, sizeof(gOutJsonBuf) - used,
        "  \"bgdl_id\": %u,\n  \"downloaded_bytes\": %llu,\n  \"total_bytes\": %llu,\n"
        "  \"speed_bps\": %u,\n  \"progress_pct\": %d\n}\n",
        (unsigned)rec->bgdlId, (unsigned long long)rec->downloadedBytes,
        (unsigned long long)rec->totalBytes, (unsigned)rec->speedBps, rec->progressPct);
    if (tail < 0 || (size_t)tail >= sizeof(gOutJsonBuf) - used) goto done;

    char tmpPath[320], backupPath[320];
    sceClibSnprintf(tmpPath, sizeof(tmpPath), "%s.tmp", finalPath);
    if (!write_file_bytes(tmpPath, (const uint8_t*)gOutJsonBuf, used + (size_t)tail)) goto done;
    if (!path_exists(finalPath)) {
        sceIoRemove(tmpPath);
        goto done;
    }
    if (sceIoRename(tmpPath, finalPath) >= 0) goto done;

    sceClibSnprintf(backupPath, sizeof(backupPath), "%s.previous", finalPath);
    sceIoRemove(backupPath);
    if (sceIoRename(finalPath, backupPath) < 0) {
        sceIoRemove(tmpPath);
        goto done;
    }
    if (sceIoRename(tmpPath, finalPath) >= 0) {
        sceIoRemove(backupPath);
    } else {
        sceIoRename(backupPath, finalPath);
        sceIoRemove(tmpPath);
    }
done:
    sceKernelUnlockLwMutex(&gQueueWriteMutex, 1);
}

static uint32_t b64_decode(const char* in, uint8_t* out, uint32_t cap) {
    static const int8_t d[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
        52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
        15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
        41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
    };
    size_t len = strlen(in);
    while (len > 0 && in[len - 1] == '=') --len;
    uint32_t w = 0;
    size_t i = 0;
    while (i + 4 <= len && w + 3 <= cap) {
        int a = d[(uint8_t)in[i]], b = d[(uint8_t)in[i + 1]], c = d[(uint8_t)in[i + 2]], e = d[(uint8_t)in[i + 3]];
        if (a < 0 || b < 0 || c < 0 || e < 0) return 0;
        out[w++] = (uint8_t)((a << 2) | (b >> 4));
        out[w++] = (uint8_t)((b << 4) | (c >> 2));
        out[w++] = (uint8_t)((c << 6) | e);
        i += 4;
    }
    size_t left = len - i;
    if (left == 2 && w + 1 <= cap) {
        int a = d[(uint8_t)in[i]], b = d[(uint8_t)in[i + 1]];
        if (a >= 0 && b >= 0) out[w++] = (uint8_t)((a << 2) | (b >> 4));
    } else if (left == 3 && w + 2 <= cap) {
        int a = d[(uint8_t)in[i]], b = d[(uint8_t)in[i + 1]], c = d[(uint8_t)in[i + 2]];
        if (a >= 0 && b >= 0 && c >= 0) {
            out[w++] = (uint8_t)((a << 2) | (b >> 4));
            out[w++] = (uint8_t)((b << 4) | (c >> 2));
        }
    }
    return w;
}

static size_t decode_rif(const char* zrif, uint8_t* inflated, size_t capacity) {
    uint8_t raw[1024];
    uint32_t rawLen = b64_decode(zrif, raw, sizeof(raw));
    if (rawLen < 6) return 0;

    z_stream strm;
    sceClibMemset(&strm, 0, sizeof(strm));
    if (inflateInit(&strm) != Z_OK) return 0;
    strm.next_in = raw;
    strm.avail_in = rawLen;
    strm.next_out = inflated;
    strm.avail_out = (uInt)capacity;

    int ret = inflate(&strm, Z_NO_FLUSH);
    if (ret == Z_NEED_DICT) {
        if (inflateSetDictionary(&strm, kZrifDict, sizeof(kZrifDict)) != Z_OK) {
            inflateEnd(&strm);
            return 0;
        }
        ret = inflate(&strm, Z_FINISH);
    } else if (ret == Z_OK) {
        ret = inflate(&strm, Z_FINISH);
    }
    size_t produced = (size_t)strm.total_out;
    inflateEnd(&strm);
    if ((ret != Z_STREAM_END && ret != Z_OK) || (produced != 512 && produced != 1024)) return 0;

    return produced;
}

static int write_nonpdrm_license(const DaemonRecord* rec) {
    if (strlen(rec->titleId) < 9 || !rec->zrif[0]) return 0;
    uint8_t inflated[1024];
    size_t produced = decode_rif(rec->zrif, inflated, sizeof(inflated));
    if (!produced) return 0;
    char tid[10], dest[160];
    sceClibMemcpy(tid, rec->titleId, 9);
    tid[9] = '\0';
    sceClibSnprintf(dest, sizeof(dest), "ux0:nonpdrm/license/app/%s/%s", tid, NONPDRM_RIF_NAME);
    return write_file_bytes(dest, inflated, produced);
}

static int replace_extracted_file(const char* staged, const char* dest) {
    if (sceIoRename(staged, dest) >= 0) return 1;
    char backup[512];
    int n = sceClibSnprintf(backup, sizeof(backup), "%s.psvh-previous", dest);
    if (n < 0 || (size_t)n >= sizeof(backup) || path_exists(backup)) return 0;
    if (sceIoRename(dest, backup) < 0) return 0;
    if (sceIoRename(staged, dest) >= 0) {
        sceIoRemove(backup);
        return 1;
    }
    sceIoRename(backup, dest);
    return 0;
}

static int extract_zip_minizip(const char* zipPath, const char* destDir) {
    unzFile uf = vita_unzOpen64(zipPath);
    if (!uf) {
        audit_log("extract_zip_minizip64: vita_unzOpen64 FAILED for '%s'", zipPath);
        return 0;
    }
    make_dirs(destDir);
    size_t dlen = strlen(destDir);
    int needSlash = (dlen > 0 && destDir[dlen - 1] != '/' && destDir[dlen - 1] != ':');

    VitaZipFile* stagedFiles = NULL;
    int extracted = 0;
    int hadError = 0;
    int entryResult = unzGoToFirstFile(uf);
    if (entryResult == UNZ_OK) {
        do {
            char nameBuf[320];
            unz_file_info64 fi;
            if (unzGetCurrentFileInfo64(uf, &fi, nameBuf, sizeof(nameBuf) - 1, NULL, 0, NULL, 0) != UNZ_OK) {
                hadError = 1;
                break;
            }
            nameBuf[sizeof(nameBuf) - 1] = '\0';
            /* Normalize Windows backslashes and strip leading "./" or "/" */
            for (char* p = nameBuf; *p; ++p) {
                if (*p == '\\') *p = '/';
            }
            const char* cleanName = nameBuf;
            while (cleanName[0] == '.' && cleanName[1] == '/') cleanName += 2;
            while (cleanName[0] == '/') ++cleanName;
            if (fi.size_filename >= sizeof(nameBuf) - 1 || cleanName[0] == '\0' ||
                strstr(cleanName, "..") || strchr(cleanName, ':')) {
                hadError = 1;
                break;
            }

            char full[448];
            int fullLen = sceClibSnprintf(full, sizeof(full), needSlash ? "%s/%s" : "%s%s", destDir, cleanName);
            if (fullLen < 0 || (size_t)fullLen >= sizeof(full)) {
                hadError = 1;
                break;
            }
            size_t flen = (size_t)fullLen;
            if (flen > 0 && full[flen - 1] == '/') {
                make_dirs(full);
            } else {
                const char* slash = strrchr(full, '/');
                if (slash) {
                    char parent[448];
                    size_t plen = (size_t)(slash - full);
                    if (plen < sizeof(parent)) {
                        sceClibMemcpy(parent, full, plen);
                        parent[plen] = '\0';
                        make_dirs(parent);
                    }
                }
                int openResult = unzOpenCurrentFile(uf);
                if (openResult == UNZ_OK) {
                    SceUID fd = vita_zip_stage(&stagedFiles, full);
                    if (fd >= 0) {
                        int n;
                        while ((n = unzReadCurrentFile(uf, gIoBuf, sizeof(gIoBuf))) > 0) {
                            int w = sceIoWrite(fd, gIoBuf, (SceSize)n);
                            if (w != n) {
                                hadError = 2;
                                break;
                            }
                        }
                        if (n < 0) hadError = 3;
                        if (sceIoClose(fd) < 0 && !hadError) hadError = 4;
                    } else {
                        hadError = 4;
                    }
                    int closeResult = unzCloseCurrentFile(uf);
                    if (!hadError && closeResult != UNZ_OK) hadError = closeResult;
                    if (hadError) break;
                } else {
                    hadError = openResult;
                    break;
                }
            }
            ++extracted;
        } while ((entryResult = unzGoToNextFile(uf)) == UNZ_OK);
    }
    if (!hadError && entryResult != UNZ_END_OF_LIST_OF_FILE) hadError = entryResult;
    unzClose(uf);
    const int installed = vita_zip_finish(stagedFiles, extracted > 0 && hadError == 0);
    if (!installed && !hadError) hadError = 5;
    audit_log("extract_zip_minizip64: '%s' -> '%s' extracted=%d err=%d",
              zipPath, destDir, extracted, hadError);
    return installed;
}

static int build_head_bin(const char* stageDir) {
    char path[256];
    sceClibSnprintf(path, sizeof(path), "%s/sce_sys/package/head.bin", stageDir);
    if (path_exists(path)) return 1;

    sceClibSnprintf(path, sizeof(path), "%s/sce_sys/param.sfo", stageDir);
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return 0;
    int sfoLen = sceIoRead(fd, gIoBuf, sizeof(gIoBuf));
    sceIoClose(fd);
    if (sfoLen < 0x14 || sceClibMemcmp(gIoBuf, "\0PSF", 4) != 0) return 0;

    uint32_t keyOff = rd_le32(&gIoBuf[8]);
    uint32_t dataOff = rd_le32(&gIoBuf[12]);
    uint32_t count = rd_le32(&gIoBuf[16]);
    char titleId[16] = {0}, contentId[48] = {0};
    for (uint32_t i = 0; i < count && (0x14u + i * 16u + 16u) <= (uint32_t)sfoLen; ++i) {
        size_t e = 0x14u + i * 16u;
        uint16_t k = rd_le16(&gIoBuf[e]);
        uint32_t dlen = rd_le32(&gIoBuf[e + 4]);
        uint32_t doff = rd_le32(&gIoBuf[e + 12]);
        if (keyOff + k >= (uint32_t)sfoLen || dataOff + doff >= (uint32_t)sfoLen) continue;
        const char* kn = (const char*)&gIoBuf[keyOff + k];
        if (strcmp(kn, "TITLE_ID") == 0 && dlen < sizeof(titleId)) {
            sceClibMemcpy(titleId, &gIoBuf[dataOff + doff], dlen);
        } else if (strcmp(kn, "CONTENT_ID") == 0 && dlen < sizeof(contentId)) {
            sceClibMemcpy(contentId, &gIoBuf[dataOff + doff], dlen);
        }
    }
    if (strlen(titleId) != 9) return 0;
    if (contentId[0] == '\0') {
        sceClibSnprintf(contentId, sizeof(contentId), "EP9000-%s_00-0000000000000000", titleId);
    }

    uint8_t head[1072];
    sceClibMemcpy(head, kHeadTemplate, sizeof(head));
    sceClibMemset(&head[0x30], 0, 48);
    sceClibMemcpy(&head[0x30], contentId, strlen(contentId));

    uint8_t hmac[16];
    uint32_t headerLen = rd_be32(&head[0xD0]);
    fpkg_hmac(head, headerLen, hmac);
    sceClibMemcpy(&head[headerLen], hmac, 16);

    uint32_t infoOff = rd_be32(&head[0x08]);
    uint32_t infoLen = rd_be32(&head[0x10]);
    uint32_t infoHmacOff = rd_be32(&head[0xD4]);
    fpkg_hmac(&head[infoOff], infoLen - 64, hmac);
    sceClibMemcpy(&head[infoHmacOff], hmac, 16);

    uint32_t wholeLen = rd_be32(&head[0xE8]);
    fpkg_hmac(head, wholeLen, hmac);
    sceClibMemcpy(&head[wholeLen], hmac, 16);

    sceClibSnprintf(path, sizeof(path), "%s/sce_sys/package/head.bin", stageDir);
    return write_file_bytes(path, head, sizeof(head));
}

static int delete_pkg_via_promoter(const char* titleId) {
    if (!titleId || strlen(titleId) < 9) return 0;
    int pafLoaded = 0, promLoaded = 0;
    if (sceSysmoduleIsLoadedInternal(SCE_SYSMODULE_INTERNAL_PAF) < 0) {
        int pafRes = 0;
        SceSysmoduleOpt opt;
        sceClibMemset(&opt, 0, sizeof(opt));
        opt.result = &pafRes;
        uint32_t argp[6] = {0x00100000u, 0xEA60u, 0x00040000u, 0u, 1u, 1u};
        if (sceSysmoduleLoadModuleInternalWithArg(
                SCE_SYSMODULE_INTERNAL_PAF, sizeof(argp), argp, &opt) >= 0) {
            pafLoaded = 1;
        }
    }
    if (sceSysmoduleIsLoadedInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL) < 0) {
        if (sceSysmoduleLoadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL) >= 0) {
            promLoaded = 1;
        }
    }

    int ok = 0;
    int rInit = scePromoterUtilityInit();
    log_debug("DAEMON", "delete_pkg_via_promoter('%s'): init=0x%08X", titleId, (unsigned)rInit);
    if (rInit >= 0) {
        int res = scePromoterUtilityDeletePkg(titleId);
        log_debug("DAEMON", "scePromoterUtilityDeletePkg('%s') -> 0x%08X", titleId, (unsigned)res);
        if (res >= 0) {
            int state = 1, polls = 0;
            while (polls < 3000) {
                state = 0;
                if (scePromoterUtilityGetState(&state) < 0 || state == 0) break;
                sceKernelDelayThread(15 * 1000);
                ++polls;
            }
            int opRes = 0;
            int rGet = scePromoterUtilityGetResult(&opRes);
            ok = (rGet >= 0 && opRes == 0);
            log_debug("DAEMON", "delete_pkg result('%s'): polls=%d getRes=0x%08X opRes=0x%08X ok=%d",
                      titleId, polls, (unsigned)rGet, (unsigned)opRes, ok);
        }
        scePromoterUtilityExit();
    }

    if (promLoaded) sceSysmoduleUnloadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL);
    if (pafLoaded) {
        SceSysmoduleOpt opt;
        sceClibMemset(&opt, 0, sizeof(opt));
        sceSysmoduleUnloadModuleInternalWithArg(SCE_SYSMODULE_INTERNAL_PAF, 0, NULL, &opt);
    }

    /* Only clean residual files after the native operation succeeds. */
    char p[160];
    sceClibSnprintf(p, sizeof(p), "ux0:app/%s", titleId);
    if (!ok) return 0;
    if (path_exists(p)) remove_tree_depth(p, 0);
    if (path_exists(p)) return 0;
    sceClibSnprintf(p, sizeof(p), "ux0:patch/%s", titleId);
    if (path_exists(p)) remove_tree_depth(p, 0);
    sceClibSnprintf(p, sizeof(p), "ux0:addcont/%s", titleId);
    if (path_exists(p)) remove_tree_depth(p, 0);
    sceClibSnprintf(p, sizeof(p), "ux0:nonpdrm/license/app/%s", titleId);
    if (path_exists(p)) remove_tree_depth(p, 0);
    audit_log("Daemon uninstall '%s' completed (ok=%d)", titleId, ok);
    return ok;
}

static int promote_vpk_dir(const char* stageDir) {
    int pafLoaded = 0, promLoaded = 0;
    if (sceSysmoduleIsLoadedInternal(SCE_SYSMODULE_INTERNAL_PAF) < 0) {
        uint32_t ptr[0x100];
        sceClibMemset(ptr, 0, sizeof(ptr));
        ptr[1] = (uint32_t)(uintptr_t)&ptr[0];
        uint32_t argp[5] = {0x400000u, 0xEA60u, 0x40000u, 0u, 0u};
        if (sceSysmoduleLoadModuleInternalWithArg(
                SCE_SYSMODULE_INTERNAL_PAF, sizeof(argp), argp,
                (SceSysmoduleOpt*)ptr) >= 0) {
            pafLoaded = 1;
        }
    }
    if (sceSysmoduleIsLoadedInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL) < 0) {
        if (sceSysmoduleLoadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL) >= 0) {
            promLoaded = 1;
        }
    }

    int ok = 0;
    int rInit = scePromoterUtilityInit();
    log_debug("DAEMON", "promote_vpk_dir('%s'): scePromoterUtilityInit=0x%08X", stageDir, (unsigned)rInit);
    if (rInit >= 0) {
        int res = scePromoterUtilityPromotePkgWithRif(stageDir, 1);
        log_debug("DAEMON", "scePromoterUtilityPromotePkgWithRif=0x%08X", (unsigned)res);
        if (res < 0) {
            res = scePromoterUtilityPromotePkg(stageDir, 0);
            log_debug("DAEMON", "fallback scePromoterUtilityPromotePkg=0x%08X", (unsigned)res);
        }
        if (res >= 0) {
            int state = 1, polls = 0;
            while (polls < 6000) {
                state = 0;
                if (scePromoterUtilityGetState(&state) < 0 || state == 0) break;
                sceKernelDelayThread(15 * 1000);
                ++polls;
            }
            int opRes = 0;
            int rGetRes = scePromoterUtilityGetResult(&opRes);
            ok = (rGetRes >= 0 && opRes == 0);
            log_debug("DAEMON", "promote result: polls=%d getRes=0x%08X opRes=0x%08X ok=%d",
                      polls, (unsigned)rGetRes, (unsigned)opRes, ok);
        }
        scePromoterUtilityExit();
    }

    if (promLoaded) sceSysmoduleUnloadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL);
    if (pafLoaded) {
        SceSysmoduleOpt opt;
        sceClibMemset(&opt, 0, sizeof(opt));
        sceSysmoduleUnloadModuleInternalWithArg(SCE_SYSMODULE_INTERNAL_PAF, 0, NULL, &opt);
    }
    return ok;
}

static void wr_le32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* Thread-safe TLV string reader for Sony ux0:bgdl/t/<id>/d0.pdb */
static int read_pdb_string_key(const char* pdbPath, uint32_t wantKey, char* out, size_t outCap) {
    if (!out || outCap == 0) return 0;
    out[0] = '\0';
    SceUID fd = sceIoOpen(pdbPath, SCE_O_RDONLY, 0);
    if (fd < 0) return 0;
    uint8_t* buf = (uint8_t*)malloc(8192);
    if (!buf) { sceIoClose(fd); return 0; }
    int n = sceIoRead(fd, buf, 8192);
    sceIoClose(fd);
    if (n < 16) { free(buf); return 0; }

    int found = 0;
    size_t pos = 4;
    while (pos + 12 <= (size_t)n) {
        uint32_t key = rd_le32(&buf[pos]);
        uint32_t sz = rd_le32(&buf[pos + 4]);
        uint32_t cap = rd_le32(&buf[pos + 8]);
        pos += 12;
        if (cap > (size_t)n - pos || sz > cap) break;
        if (key == wantKey && sz > 0) {
            size_t len = (size_t)sz;
            while (len > 0 && buf[pos + len - 1] == 0) --len;
            if (len >= outCap) len = outCap - 1;
            sceClibMemcpy(out, &buf[pos], len);
            out[len] = '\0';
            found = (len > 0);
            break;
        }
        pos += cap;
    }
    free(buf);
    return found;
}

static size_t pdb_upsert_key(uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstCap,
                             uint32_t targetKey, const void* val, uint32_t valSz) {
    if (srcLen < 4 || dstCap < 4 || !val || valSz == 0) return 0;
    sceClibMemcpy(dst, src, 4);
    size_t outPos = 4;
    size_t pos = 4;
    int replaced = 0;

    while (pos + 12 <= srcLen) {
        uint32_t key = rd_le32(&src[pos]);
        uint32_t sz = rd_le32(&src[pos + 4]);
        uint32_t cap = rd_le32(&src[pos + 8]);
        pos += 12;
        if (cap > srcLen - pos || sz > cap) return 0;
        if (key == targetKey) {
            uint32_t newCap = (cap >= valSz) ? cap : valSz;
            if (outPos + 12 + newCap > dstCap) return 0;
            wr_le32(&dst[outPos], targetKey);
            wr_le32(&dst[outPos + 4], valSz);
            wr_le32(&dst[outPos + 8], newCap);
            outPos += 12;
            sceClibMemcpy(&dst[outPos], val, valSz);
            if (newCap > valSz) sceClibMemset(&dst[outPos + valSz], 0, newCap - valSz);
            outPos += newCap;
            replaced = 1;
        } else {
            if (outPos + 12 + cap > dstCap) return 0;
            wr_le32(&dst[outPos], key);
            wr_le32(&dst[outPos + 4], sz);
            wr_le32(&dst[outPos + 8], cap);
            outPos += 12;
            sceClibMemcpy(&dst[outPos], &src[pos], cap);
            outPos += cap;
        }
        pos += cap;
    }

    if (!replaced) {
        if (outPos + 12 + valSz > dstCap) return 0;
        wr_le32(&dst[outPos], targetKey);
        wr_le32(&dst[outPos + 4], valSz);
        wr_le32(&dst[outPos + 8], valSz);
        outPos += 12;
        sceClibMemcpy(&dst[outPos], val, valSz);
        outPos += valSz;
    }
    return outPos;
}

/*
 * Patch ux0:bgdl/t/<folder>/d0.pdb and d1.pdb after installation/extraction:
 * - Writes real TITLE_ID (0x00CC), CONTENT_ID (0x00D9), and launch URI (0x00D5 = psgm:play?titleid=...).
 * - For installed apps/ports (or Data Files linked to an installed port): switches 0x6B/0x6C to 0x16 (App),
 *   clears error 0x68 = 0, marks phase 0x6D = 3, and copies param.sfo into the bgdl folder.
 * - For informational-only tasks (no installed bubble): switches 0x6B/0x6C to 0x00 so it never points to Photos.
 */
static void patch_pdb_completed(const char* folder, const char* titleId, const char* contentId,
                                int isInstalledApp, int isInformational) {
    if (!folder || folder[0] == '\0') return;
    char dir[96];
    sceClibSnprintf(dir, sizeof(dir), "ux0:bgdl/t/%s", folder);
    if (!path_exists(dir)) return;

    int hasTid = is_valid_title_id(titleId);
    char effCid[64];
    char playUri[64];
    effCid[0] = '\0';
    playUri[0] = '\0';
    if (hasTid) {
        if (contentId && contentId[0]) {
            sceClibSnprintf(effCid, sizeof(effCid), "%s", contentId);
        } else {
            sceClibSnprintf(effCid, sizeof(effCid), "EP9000-%s_00-0000000000000000", titleId);
        }
        sceClibSnprintf(playUri, sizeof(playUri), "psgm:play?titleid=%s", titleId);
    }

    uint8_t* a = (uint8_t*)malloc(8192);
    uint8_t* b = (uint8_t*)malloc(8192);
    if (!a || !b) {
        if (a) free(a);
        if (b) free(b);
        return;
    }

    const char* files[2] = { "d0.pdb", "d1.pdb" };
    for (int f = 0; f < 2; ++f) {
        char p[128], tmp[140];
        sceClibSnprintf(p, sizeof(p), "%s/%s", dir, files[f]);
        SceUID fd = sceIoOpen(p, SCE_O_RDONLY, 0);
        if (fd < 0) continue;
        int n = sceIoRead(fd, a, 7680);
        sceIoClose(fd);
        if (n < 16) continue;

        size_t len = (size_t)n;
        uint8_t* cur = a;
        uint8_t* nxt = b;
        #define APPLY_KEY(k, ptr, sz) do { \
            size_t nl = pdb_upsert_key(cur, len, nxt, 8192, (k), (ptr), (sz)); \
            if (nl > 0) { uint8_t* sw = cur; cur = nxt; nxt = sw; len = nl; } \
        } while (0)

        if (hasTid) {
            APPLY_KEY(0x00CCu, titleId, (uint32_t)(strlen(titleId) + 1));
            APPLY_KEY(0x00D9u, effCid, (uint32_t)(strlen(effCid) + 1));
            APPLY_KEY(0x00D5u, playUri, (uint32_t)(strlen(playUri) + 1));
        }
        if (isInstalledApp && hasTid) {
            uint32_t zero = 0u, appType = 0x16u, donePhase = 3u;
            APPLY_KEY(0x0068u, &zero, 4);
            APPLY_KEY(0x006Bu, &appType, 4);
            APPLY_KEY(0x006Cu, &appType, 4);
            APPLY_KEY(0x006Du, &donePhase, 4);
        } else if (isInformational) {
            uint32_t zero = 0u, donePhase = 3u;
            APPLY_KEY(0x0068u, &zero, 4);
            APPLY_KEY(0x006Bu, &zero, 4);
            APPLY_KEY(0x006Cu, &zero, 4);
            APPLY_KEY(0x006Du, &donePhase, 4);
        }
        #undef APPLY_KEY

        sceClibSnprintf(tmp, sizeof(tmp), "%s.tmp", p);
        if (write_file_bytes(tmp, cur, len)) {
            sceIoRemove(p);
            sceIoRename(tmp, p);
        }
    }

    if (isInstalledApp && hasTid) {
        char srcSfo[96], dstSfo[128];
        sceClibSnprintf(srcSfo, sizeof(srcSfo), "ux0:app/%s/sce_sys/param.sfo", titleId);
        sceClibSnprintf(dstSfo, sizeof(dstSfo), "%s/param.sfo", dir);
        SceUID sfd = sceIoOpen(srcSfo, SCE_O_RDONLY, 0);
        if (sfd >= 0) {
            int sn = sceIoRead(sfd, a, 8192);
            sceIoClose(sfd);
            if (sn >= 0x14) {
                write_file_bytes(dstSfo, a, (size_t)sn);
            }
        }
    }

    free(a);
    free(b);
    audit_log("Patched BGDL PDB '%s' (tid='%s' app=%d info=%d)",
              folder, hasTid ? titleId : "", isInstalledApp, isInformational);
}

static int read_pdb_progress(const char* folder, uint64_t* outDl, uint64_t* outTot, uint32_t* outStatus) {
    char pdb[128];
    *outDl = 0;
    *outTot = 0;
    if (outStatus) *outStatus = 0;
    sceClibSnprintf(pdb, sizeof(pdb), "ux0:bgdl/t/%s/d0.pdb", folder);
    SceUID fd = sceIoOpen(pdb, SCE_O_RDONLY, 0);
    if (fd < 0) return 0;
    int n = sceIoRead(fd, gIoBuf, sizeof(gIoBuf));
    sceIoClose(fd);
    if (n < 16) return 0;

    uint64_t totalSz = 0;
    uint64_t actualDl = 0;
    uint32_t status = 0;
    uint32_t phase = 0;
    size_t pos = 4;
    while (pos + 12 <= (size_t)n) {
        uint32_t key = rd_le32(&gIoBuf[pos]);
        uint32_t sz = rd_le32(&gIoBuf[pos + 4]);
        uint32_t cap = rd_le32(&gIoBuf[pos + 8]);
        pos += 12;
        if (cap > (size_t)n - pos || sz > cap) break;
        if (key == 0x68 && sz >= 4) status = rd_le32(&gIoBuf[pos]);
        else if (key == 0x6D && sz >= 4) phase = rd_le32(&gIoBuf[pos]);
        else if (key == 0xCE && sz >= 8) sceClibMemcpy(&totalSz, &gIoBuf[pos], 8);
        else if (key == 0xD0 && sz >= 8) sceClibMemcpy(&actualDl, &gIoBuf[pos], 8);
        pos += cap;
    }
    *outTot = totalSz;
    *outDl = ((phase == 3 || status == 3) && *outTot > 0) ? *outTot : actualDl;
    if (outStatus) *outStatus = (phase == 3) ? 3u : status;
    return 1;
}

static int can_open_zip(const char* path) {
    unzFile zip = vita_unzOpen64(path);
    if (!zip) return 0;
    unzClose(zip);
    return 1;
}

static int find_bgdl_payload(const char* folder, char* outPath, size_t outCap) {
    char dir[96];
    outPath[0] = '\0';
    sceClibSnprintf(dir, sizeof(dir), "ux0:bgdl/t/%s", folder);
    SceUID dfd = sceIoDopen(dir);
    if (dfd < 0) return 0;
    SceOff bestSz = 0;
    SceIoDirent ent;
    while (sceIoDread(dfd, &ent) > 0) {
        if (ent.d_name[0] == '.' || SCE_S_ISDIR(ent.d_stat.st_mode)) continue;
        if (strcmp(ent.d_name, "d0.pdb") == 0 || strcmp(ent.d_name, "d1.pdb") == 0 ||
            (strcmp(ent.d_name, "ICON0.PNG") == 0 || strcmp(ent.d_name, "icon0.png") == 0) || strcmp(ent.d_name, "param.sfo") == 0) continue;
        if (ent.d_stat.st_size > bestSz) {
            bestSz = ent.d_stat.st_size;
            sceClibSnprintf(outPath, outCap, "%s/%s", dir, ent.d_name);
        }
    }
    sceIoDclose(dfd);
    return outPath[0] != '\0';
}

static void notify_completed_native_update(const char* path, DaemonRecord* rec) {
    if (!rec->previousVersion[0] || !is_bubble_installed(rec->titleId) ||
        (strcmp(rec->kind, "pkg") != 0 && strcmp(rec->kind, "auto_pkg") != 0)) return;

    char sfo[128], current[24];
    sceClibSnprintf(sfo, sizeof(sfo), "ux0:patch/%s/sce_sys/param.sfo", rec->titleId);
    if (!read_sfo_ids(sfo, NULL, 0, NULL, 0, current, sizeof(current))) {
        sceClibSnprintf(sfo, sizeof(sfo), "ux0:app/%s/sce_sys/param.sfo", rec->titleId);
        if (!read_sfo_ids(sfo, NULL, 0, NULL, 0, current, sizeof(current))) return;
    }
    if (strcmp(current, rec->previousVersion) == 0) return;
    if (send_native_game_notification(rec->titleId, rec->title,
                                      "Actualización instalada. Pulsa para jugar.", 1)) {
        rec->previousVersion[0] = '\0';
        sceClibSnprintf(rec->statusText, sizeof(rec->statusText), "Actualización instalada");
        write_queue_record_atomic(path, rec);
    }
}

static void finalize_completed_record(const char* recPath, DaemonRecord* rec, const char* payloadPath) {
    gLastExportInterceptUs = sceKernelGetProcessTimeWide();
    if (strcmp(rec->kind, "pkg") == 0 || strcmp(rec->kind, "auto_pkg") == 0) {
        write_nonpdrm_license(rec);
        int hasBubble = is_bubble_installed(rec->titleId);
        patch_pdb_completed(rec->bgdlFolder, rec->titleId, rec->contentId, 1, 0);
        record_completed_note(rec->bgdlId, rec->taskId, rec->titleId, hasBubble || is_valid_title_id(rec->titleId));
        sceClibSnprintf(rec->status, sizeof(rec->status), "completed");
        rec->progressPct = 100;
        sceClibSnprintf(rec->statusText, sizeof(rec->statusText), "Listo en LiveArea (licencia NoNpDrm)");
        write_queue_record_atomic(recPath, rec);
        if (strcmp(rec->kind, "auto_pkg") == 0) {
            char cached[192];
            sceClibSnprintf(cached, sizeof(cached), "%s/%s.auto.done", READY_DIR, rec->taskId);
            sceIoRemove(cached);
            sceClibSnprintf(cached, sizeof(cached), "%s/%s.auto.meta", READY_DIR, rec->taskId);
            sceIoRemove(cached);
            sceClibSnprintf(cached, sizeof(cached), "%s/%s.auto.rif", READY_DIR, rec->taskId);
            sceIoRemove(cached);
        }
        return;
    }

    const int isRom = strcmp(rec->kind, "rom") == 0;
    if (isRom || strcmp(rec->kind, "data_zip") == 0 || strcmp(rec->kind, "auto_data_zip") == 0) {
        const char* dest = rec->extractPath[0] ? rec->extractPath : "ux0:data/";
        sceClibSnprintf(rec->status, sizeof(rec->status), "extracting");
        sceClibSnprintf(rec->statusText, sizeof(rec->statusText), "%s",
                        isRom ? "Preparando juego del emulador..." : "Extrayendo Data Files...");
        write_queue_record_atomic(recPath, rec);

        int extractedOk = 0;
        if (payloadPath[0]) {
            if (can_open_zip(payloadPath)) {
                extractedOk = extract_zip_minizip(payloadPath, dest);
            } else if (isRom || strcmp(rec->kind, "auto_data_zip") != 0 || !rec->extractPath[0]) {
                /* Direct ROM / single-file payload (e.g., .gba, .bin, .sfc, .nes, .iso) */
                make_dirs(dest);
                const char* fname = rec->url;
                const char* end = fname;
                for (; *end && *end != '?' && *end != '#'; ++end) {
                    if (*end == '/') fname = end + 1;
                }
                char cleanName[128];
                const size_t len = (size_t)(end - fname);
                if (len && len < sizeof(cleanName)) {
                    sceClibMemcpy(cleanName, fname, len);
                    cleanName[len] = '\0';
                } else {
                    sceClibSnprintf(cleanName, sizeof(cleanName), "%s.rom", rec->taskId);
                }
                const char* ext = strrchr(cleanName, '.');
                const int expectsZip = ext && (strcmp(ext, ".zip") == 0 || strcmp(ext, ".ZIP") == 0);
                if ((!isRom || !expectsZip) && strcmp(cleanName, ".") != 0 &&
                    strcmp(cleanName, "..") != 0 && !strchr(cleanName, ':') && !strchr(cleanName, '\\')) {
                    char dstFile[320];
                    size_t dlen = strlen(dest);
                    sceClibSnprintf(dstFile, sizeof(dstFile), dlen && dest[dlen - 1] == '/' ? "%s%s" : "%s/%s",
                                    dest, cleanName);
                    extractedOk = replace_extracted_file(payloadPath, dstFile);
                }
            }
        }
        if (extractedOk) {
            if (path_exists(payloadPath)) sceIoRemove(payloadPath);
            int parentInstalled = is_bubble_installed(rec->titleId);
            /* Delete temporary ux0:bgdl/t/<folder>/ immediately so residual "Abrir Fotos" (NPXS10004) card disappears */
            if (rec->bgdlFolder[0]) {
                char bgdlDir[160];
                sceClibSnprintf(bgdlDir, sizeof(bgdlDir), "ux0:bgdl/t/%s", rec->bgdlFolder);
                remove_tree_depth(bgdlDir, 0);
                rec->bgdlFolder[0] = '\0';
            }
            record_completed_note(rec->bgdlId, rec->taskId, rec->titleId, parentInstalled);
            if (parentInstalled) {
                char doneMsg[160];
                sceClibSnprintf(doneMsg, sizeof(doneMsg), "Datos instalados: %s listo para jugar", rec->title);
                send_native_game_notification(rec->titleId, rec->title, doneMsg, 1);
            } else {
                send_native_game_notification("", rec->title, isRom ? dest : "Datos instalados en ux0:data/.", 0);
            }
            gLastExportInterceptUs = sceKernelGetProcessTimeWide();
            sceClibSnprintf(rec->status, sizeof(rec->status), "completed");
            rec->progressPct = 100;
            sceClibSnprintf(rec->statusText, sizeof(rec->statusText), "%s", isRom ? "ROM guardada" : "Datos instalados");
        } else {
            sceClibSnprintf(rec->status, sizeof(rec->status), "failed");
            sceClibSnprintf(rec->statusText, sizeof(rec->statusText), "%s", isRom ? "Error preparando ROM" : "Error extrayendo Data Files");
        }
        write_queue_record_atomic(recPath, rec);
        return;
    }

    if (strcmp(rec->kind, "vpk") == 0 || strcmp(rec->kind, "auto_vpk") == 0) {
        sceClibSnprintf(rec->status, sizeof(rec->status), "extracting");
        sceClibSnprintf(rec->statusText, sizeof(rec->statusText), "Extrayendo VPK...");
        write_queue_record_atomic(recPath, rec);

        remove_tree_depth(VPK_STAGE_DIR, 0);
        if (!payloadPath[0] || !extract_zip_minizip(payloadPath, VPK_STAGE_DIR) || !build_head_bin(VPK_STAGE_DIR)) {
            remove_tree_depth(VPK_STAGE_DIR, 0);
            sceClibSnprintf(rec->status, sizeof(rec->status), "failed");
            sceClibSnprintf(rec->statusText, sizeof(rec->statusText), "Error preparando VPK");
            write_queue_record_atomic(recPath, rec);
            return;
        }

        /* Extract definitive TITLE_ID & CONTENT_ID from the staged VPK's param.sfo before Promoter moves it */
        char sfoPath[128], sfoTid[16], sfoCid[64];
        sceClibSnprintf(sfoPath, sizeof(sfoPath), "%s/sce_sys/param.sfo", VPK_STAGE_DIR);
        if (read_sfo_ids(sfoPath, sfoTid, sizeof(sfoTid), sfoCid, sizeof(sfoCid), NULL, 0)) {
            sceClibSnprintf(rec->titleId, sizeof(rec->titleId), "%s", sfoTid);
            if (sfoCid[0]) {
                sceClibSnprintf(rec->contentId, sizeof(rec->contentId), "%s", sfoCid);
            }
        }

        sceClibSnprintf(rec->status, sizeof(rec->status), "installing");
        sceClibSnprintf(rec->statusText, sizeof(rec->statusText), "Instalando burbuja en LiveArea...");
        write_queue_record_atomic(recPath, rec);

        if (promote_vpk_dir(VPK_STAGE_DIR)) {
            sceIoRemove(payloadPath);
            remove_tree_depth(VPK_STAGE_DIR, 0);
            patch_pdb_completed(rec->bgdlFolder, rec->titleId, rec->contentId, 1, 0);
            record_completed_note(rec->bgdlId, rec->taskId, rec->titleId, is_valid_title_id(rec->titleId));
            send_native_game_notification(rec->titleId, rec->title,
                rec->previousVersion[0] ? "Actualización instalada. Pulsa para jugar."
                                        : "Instalado. Pulsa para jugar.", 1);
            gLastExportInterceptUs = sceKernelGetProcessTimeWide();
            sceClibSnprintf(rec->status, sizeof(rec->status), "completed");
            rec->progressPct = 100;
            sceClibSnprintf(rec->statusText, sizeof(rec->statusText), "Instalado en LiveArea");
        } else {
            remove_tree_depth(VPK_STAGE_DIR, 0);
            sceClibSnprintf(rec->status, sizeof(rec->status), "failed");
            sceClibSnprintf(rec->statusText, sizeof(rec->statusText), "Error ScePromoterUtil");
        }
        write_queue_record_atomic(recPath, rec);
    }
}

static void write_daemon_heartbeat(uint32_t tick) {
    char buf[192];
    int n = sceClibSnprintf(buf, sizeof(buf),
                            "alive=1\nproxy=%d\ndaemon_ver=%d\nshell_pid=%08X\ntick=%u\n",
                            gProxyAlive ? 1 : 0,
                            (int)DAEMON_VERSION_INT,
                            (unsigned)sceKernelGetProcessId(),
                            (unsigned)tick);
    if (n > 0) {
        write_file_bytes(HEARTBEAT_PATH, (const uint8_t*)buf, (size_t)n);
    }
}

/* ==================== Permanent SceShell HTTP/HTTPS Range Proxy (127.0.0.1:19850) ==================== */

static int daemon_send_all(int sock, const void* data, size_t len, int* outNetErr) {
    const uint8_t* p = (const uint8_t*)data;
    size_t sent = 0;
    if (outNetErr) *outNetErr = 0;
    while (sent < len && gRunning) {
        int n = sceNetSend(sock, p + sent, (unsigned int)(len - sent), 0);
        if (n <= 0) {
            if (outNetErr) *outNetErr = *sceNetErrnoLoc();
            return 0;
        }
        sent += (size_t)n;
    }
    return sent == len;
}

static char to_lower_ch(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static const char* find_substr_ci(const char* hay, const char* needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) return hay;
    for (const char* p = hay; *p; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] && to_lower_ch(p[i]) == to_lower_ch(needle[i])) ++i;
        if (i == nlen) return p;
    }
    return NULL;
}

static uint64_t parse_u64_str(const char* s) {
    uint64_t v = 0;
    while (*s == ' ' || *s == '\t') ++s;
    while (*s >= '0' && *s <= '9') {
        v = v * 10ULL + (uint64_t)(*s - '0');
        ++s;
    }
    return v;
}

static uint64_t daemon_http_probe_length(const char* url) {
    int err = 0, status = 0;
    uint64_t cl = 0, tot = 0;
    DaemonHttpStream* s = daemon_http_open(url, "HEAD", NULL, &err, &status, &cl, &tot);
    if (s) daemon_http_close(s);
    if (status >= 200 && status < 400) {
        return (tot > 0) ? tot : cl;
    }
    return 0;
}

/* ==================== Internet Archive 4x Parallel Range Accelerator ==================== */
#define IA_WORKERS     4
#define IA_CHUNK_SIZE  (128 * 1024)

static volatile int gIaParallelBusy = 0;

typedef struct {
    const char* finalUrl;
    uint64_t start;
    uint64_t len;
    uint64_t totalLen;
    uint8_t* buf;
    size_t got;
    int ok;
    int httpStatus;
    volatile int* abortFlag;
} IaWorkerJob;

static void ia_fetch_chunk(IaWorkerJob* job) {
    char rhdr[96];
    sceClibSnprintf(rhdr, sizeof(rhdr), "bytes=%llu-%llu",
                    (unsigned long long)job->start,
                    (unsigned long long)(job->start + job->len - 1));

    static const uint32_t kBackoffMs[] = { 300, 800 };
    for (int attempt = 0; attempt < 3 && gRunning && (!job->abortFlag || !(*job->abortFlag)); ++attempt) {
        int err = 0, status = 0;
        uint64_t cl = 0, tot = 0;
        DaemonHttpStream* s = daemon_http_open(job->finalUrl, "GET", rhdr, &err, &status, &cl, &tot);
        job->httpStatus = status;
        if (s && status == 206 && tot == job->totalLen && cl == job->len) {
            size_t got = 0;
            while (got < (size_t)job->len && gRunning && (!job->abortFlag || !(*job->abortFlag))) {
                int r = daemon_http_read(s, job->buf + got, (size_t)job->len - got);
                if (r <= 0) break;
                got += (size_t)r;
            }
            daemon_http_close(s);
            if (got == (size_t)job->len) {
                job->got = got;
                job->ok = 1;
                return;
            }
        } else if (s) {
            daemon_http_close(s);
        }

        if (attempt < 2 && gRunning && (!job->abortFlag || !(*job->abortFlag))) {
            sceKernelDelayThread(kBackoffMs[attempt] * 1000u);
        }
    }

    job->ok = 0;
}

static int ia_worker_thread_entry(SceSize args, void* argp) {
    (void)args;
    IaWorkerJob* job = argp ? *(IaWorkerJob**)argp : NULL;
    if (job) ia_fetch_chunk(job);
    sceKernelExitThread(0);
    return 0;
}

/*
 * Accelerates archive.org downloads (which throttle per TCP socket to ~15-25 KB/s) by:
 * 1) Resolving the 302 redirect ONCE to the final dn*.ca.archive.org node (internetarchive style).
 * 2) Streaming 4 x 128 KB Range blocks in parallel and forwarding them in strict order to SceBgdl.
 * 3) Automatically falling back to single-connection streaming from the exact byte offset if any
 *    block fails after 3 retries (zero data loss, zero SceBgdl error).
 * Returns 1 if the full HTTP response was handled (socket closed), 0 to use normal 1-conn path.
 */
static int archive_parallel_stream(int clientSock,
                                   const char* qPath,
                                   DaemonRecord* rec,
                                   const char* taskId,
                                   const char* reqExt,
                                   const char* mimeType,
                                   int hasRange,
                                   uint64_t rangeStart,
                                   int hasRangeEnd,
                                   uint64_t rangeEnd,
                                   uint64_t knownTotalLen) {
    if (gIaParallelBusy) {
        audit_log("PROXY IA-4x skip id='%s': busy", taskId);
        return 0;
    }
    gIaParallelBusy = 1;

    char finalUrl[768];
    finalUrl[0] = '\0';
    uint64_t totalLen = knownTotalLen;

    /* If URL is already a resolved IA storage node (ia*.archive.org / dn*.archive.org) and size is known,
       skip redundant HEAD so 4 workers start immediately! */
    int alreadyResolvedNode =
        (find_substr_ci(rec->url, "://dn") != NULL || find_substr_ci(rec->url, "://ia") != NULL);
    if (alreadyResolvedNode && totalLen > 0) {
        sceClibSnprintf(finalUrl, sizeof(finalUrl), "%s", rec->url);
    } else {
        int err = 0, status = 0;
        uint64_t cl = 0, tot = 0;
        DaemonHttpStream* probe = daemon_http_open_ex(rec->url, "HEAD", NULL, &err, &status, &cl, &tot,
                                                      finalUrl, sizeof(finalUrl));
        if (probe) daemon_http_close(probe);
        if (tot > 0) totalLen = tot;
        else if (cl > 0 && totalLen == 0) totalLen = cl;
        if (finalUrl[0] == '\0' && totalLen > 0) {
            sceClibSnprintf(finalUrl, sizeof(finalUrl), "%s", rec->url);
        }
        if (totalLen == 0 || finalUrl[0] == '\0') {
            audit_log("PROXY IA-4x skip id='%s': probe err=%d status=%d len=%llu",
                      taskId, err, status, (unsigned long long)totalLen);
            gIaParallelBusy = 0;
            return 0;
        }
    }

    uint64_t effEnd = (hasRange && hasRangeEnd && rangeEnd < totalLen) ? rangeEnd : (totalLen - 1);
    if (rangeStart > effEnd) {
        gIaParallelBusy = 0;
        return 0;
    }
    uint64_t wantBytes = effEnd - rangeStart + 1;
    if (wantBytes < 512ULL * 1024ULL) {
        audit_log("PROXY IA-4x skip id='%s': small (%llu B)", taskId, (unsigned long long)wantBytes);
        gIaParallelBusy = 0;
        return 0;
    }

    /* Allocate 4 x 128 KB ordered buffers (512 KB total) */
    uint8_t* bufs[IA_WORKERS];
    sceClibMemset(bufs, 0, sizeof(bufs));
    // Allocate IA-4x buffers from kernel USER_RW memblock (avoids SceShell's tiny fragmented libc heap!)
    SceUID iaMemUid = sceKernelAllocMemBlock("PSVH_IaBuf", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,
                                             (SceSize)(IA_WORKERS * IA_CHUNK_SIZE), NULL);
    void* iaMemBase = NULL;
    if (iaMemUid < 0 || sceKernelGetMemBlockBase(iaMemUid, &iaMemBase) < 0 || !iaMemBase) {
        if (iaMemUid >= 0) sceKernelFreeMemBlock(iaMemUid);
        audit_log("PROXY IA-4x skip id='%s': memblock 4x128KB failed (0x%08X)", taskId, (unsigned)iaMemUid);
        gIaParallelBusy = 0;
        return 0;
    }
    for (int i = 0; i < IA_WORKERS; ++i) {
        bufs[i] = (uint8_t*)iaMemBase + (size_t)i * IA_CHUNK_SIZE;
    }

    int sndBuf = 256 * 1024;
    int noDelay = 1;
    sceNetSetsockopt(clientSock, SCE_NET_SOL_SOCKET, SCE_NET_SO_SNDBUF, &sndBuf, sizeof(sndBuf));
    sceNetSetsockopt(clientSock, SCE_NET_IPPROTO_TCP, SCE_NET_TCP_NODELAY, &noDelay, sizeof(noDelay));

    char hdr[640];
    if (hasRange) {
        sceClibSnprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 206 Partial Content\r\n"
                        "Content-Range: bytes %llu-%llu/%llu\r\n"
                        "Content-Length: %llu\r\n"
                        "Accept-Ranges: bytes\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Disposition: attachment; filename=\"%s.%s\"\r\n"
                        "Connection: close\r\n\r\n",
                        (unsigned long long)rangeStart, (unsigned long long)effEnd,
                        (unsigned long long)totalLen, (unsigned long long)wantBytes,
                        mimeType, taskId, reqExt);
    } else {
        sceClibSnprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 200 OK\r\n"
                        "Content-Length: %llu\r\n"
                        "Accept-Ranges: bytes\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Disposition: attachment; filename=\"%s.%s\"\r\n"
                        "Connection: close\r\n\r\n",
                        (unsigned long long)wantBytes, mimeType, taskId, reqExt);
    }

    audit_log("PROXY IA-4x START id='%s' range=%llu..%llu (%llu B) node='%s'",
              taskId, (unsigned long long)rangeStart, (unsigned long long)effEnd,
              (unsigned long long)wantBytes, finalUrl);

    uint64_t tStartUs = sceKernelGetProcessTimeWide();
    uint64_t curPos = rangeStart;
    uint64_t streamed = 0;
    uint64_t nextLogMark = 1024ULL * 1024ULL;
    int sendErr = 0;
    int readErr = 0;
    int fallbackSingle = 0;

    if (daemon_send_all(clientSock, hdr, strlen(hdr), &sendErr)) {
        while (curPos <= effEnd && gRunning && !sendErr && !fallbackSingle) {
            IaWorkerJob jobs[IA_WORKERS];
            SceUID tids[IA_WORKERS];
            volatile int abortRound = 0;
            int active = 0;

            uint64_t launchPos = curPos;
            for (int i = 0; i < IA_WORKERS && launchPos <= effEnd; ++i) {
                uint64_t rem = effEnd - launchPos + 1;
                uint64_t chunk = (rem > IA_CHUNK_SIZE) ? IA_CHUNK_SIZE : rem;
                sceClibMemset(&jobs[i], 0, sizeof(jobs[i]));
                jobs[i].finalUrl = finalUrl;
                jobs[i].start = launchPos;
                jobs[i].len = chunk;
                jobs[i].totalLen = totalLen;
                jobs[i].buf = bufs[i];
                jobs[i].abortFlag = &abortRound;
                tids[i] = -1;

                char tname[20];
                sceClibSnprintf(tname, sizeof(tname), "VitaHubIaW%d", i);
                SceUID th = sceKernelCreateThread(tname, ia_worker_thread_entry, 0x80, 0x6000, 0, 0, NULL);
                if (th >= 0) {
                    IaWorkerJob* jp = &jobs[i];
                    if (sceKernelStartThread(th, sizeof(jp), &jp) >= 0) {
                        tids[i] = th;
                        launchPos += chunk;
                        ++active;
                    } else {
                        sceKernelDeleteThread(th);
                        break;
                    }
                } else {
                    break;
                }
            }

            if (active == 0) {
                fallbackSingle = 1;
                break;
            }

            /* Wait & forward slots in strict order so SceBgdl receives continuous data */
            for (int i = 0; i < active; ++i) {
                if (tids[i] >= 0) {
                    sceKernelWaitThreadEnd(tids[i], NULL, NULL);
                    sceKernelDeleteThread(tids[i]);
                    tids[i] = -1;
                }
                if (!abortRound && !sendErr && !fallbackSingle) {
                    if (jobs[i].ok && jobs[i].got == (size_t)jobs[i].len) {
                        if (!daemon_send_all(clientSock, jobs[i].buf, jobs[i].got, &sendErr)) {
                            abortRound = 1;
                        } else {
                            curPos += jobs[i].len;
                            streamed += jobs[i].len;
                            if (streamed >= nextLogMark) {
                                uint64_t dtMs = (sceKernelGetProcessTimeWide() - tStartUs) / 1000ULL;
                                unsigned kbps = (dtMs > 0) ? (unsigned)((streamed * 1000ULL) / (dtMs * 1024ULL)) : 0u;
                                audit_log("PROXY IA-4x progress id='%s' sent=%llu/%llu (%u KB/s)",
                                          taskId, (unsigned long long)streamed,
                                          (unsigned long long)wantBytes, kbps);
                                nextLogMark += 2ULL * 1024ULL * 1024ULL;
                            }
                        }
                    } else {
                        audit_log("PROXY IA-4x slot %d failed (http=%d) at %llu -> fallback 1-conn",
                                  i, jobs[i].httpStatus, (unsigned long long)jobs[i].start);
                        abortRound = 1;
                        fallbackSingle = 1;
                    }
                }
            }
        }

        /* Retry complete, validated blocks from the first unsent offset. */
        while (fallbackSingle && curPos <= effEnd && gRunning && !sendErr) {
            uint64_t remaining = effEnd - curPos + 1;
            IaWorkerJob job = {
                .finalUrl = finalUrl,
                .start = curPos,
                .len = remaining < IA_CHUNK_SIZE ? remaining : IA_CHUNK_SIZE,
                .totalLen = totalLen,
                .buf = bufs[0],
            };
            ia_fetch_chunk(&job);
            if (!job.ok) {
                readErr = -50;
                break;
            }
            if (!daemon_send_all(clientSock, job.buf, job.got, &sendErr)) break;
            curPos += job.got;
            streamed += job.got;
        }
    }

    sceKernelFreeMemBlock(iaMemUid);
    gIaParallelBusy = 0;

    uint64_t dtMs = (sceKernelGetProcessTimeWide() - tStartUs) / 1000ULL;
    unsigned kbps = (dtMs > 0) ? (unsigned)((streamed * 1000ULL) / (dtMs * 1024ULL)) : 0u;
    audit_log("PROXY IA-4x finished id='%s' streamed=%llu/%llu (%u KB/s) fb=%d readErr=%d sendErr=%d",
              taskId, (unsigned long long)streamed, (unsigned long long)wantBytes,
              kbps, fallbackSingle, readErr, sendErr);

    if (readErr == 0 && sendErr == 0 && totalLen > 0 && (rangeStart + streamed) >= totalLen && !hasRangeEnd) {
        gLastExportInterceptUs = sceKernelGetProcessTimeWide();
        rec->downloadedBytes = totalLen;
        rec->totalBytes = totalLen;
        rec->progressPct = 100;
        sceClibSnprintf(rec->status, sizeof(rec->status), "downloading");
        sceClibSnprintf(rec->statusText, sizeof(rec->statusText), "Descarga completada, instalando...");
        write_queue_record_atomic(qPath, rec);
    }

    sceNetSocketClose(clientSock);
    return 1;
}

static void serve_cached_pkg(int clientSock, const DaemonRecord* rec, int head,
                             int hasRange, uint64_t start, int hasEnd, uint64_t end) {
    char path[192];
    sceClibSnprintf(path, sizeof(path), "%s/%s.auto.done", READY_DIR, rec->taskId);
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    SceIoStat st;
    if (fd < 0 || sceIoGetstatByFd(fd, &st) < 0 || st.st_size <= 0 ||
        (uint64_t)st.st_size != rec->totalBytes) {
        const char* response = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        daemon_send_all(clientSock, response, strlen(response), NULL);
        if (fd >= 0) sceIoClose(fd);
        return;
    }
    const uint64_t total = (uint64_t)st.st_size;
    if (!hasEnd || end >= total) end = total - 1;
    char header[320];
    if (start > end) {
        sceClibSnprintf(header, sizeof(header),
                        "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */%llu\r\n"
                        "Content-Length: 0\r\nConnection: close\r\n\r\n", (unsigned long long)total);
        daemon_send_all(clientSock, header, strlen(header), NULL);
        sceIoClose(fd);
        return;
    }

    uint64_t remaining = end - start + 1;
    if (hasRange) {
        sceClibSnprintf(header, sizeof(header),
                        "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes %llu-%llu/%llu\r\n"
                        "Content-Length: %llu\r\nAccept-Ranges: bytes\r\n"
                        "Content-Type: application/octet-stream\r\nConnection: close\r\n\r\n",
                        (unsigned long long)start, (unsigned long long)end, (unsigned long long)total,
                        (unsigned long long)remaining);
    } else {
        sceClibSnprintf(header, sizeof(header),
                        "HTTP/1.1 200 OK\r\nContent-Length: %llu\r\nAccept-Ranges: bytes\r\n"
                        "Content-Type: application/octet-stream\r\nConnection: close\r\n\r\n",
                        (unsigned long long)remaining);
    }

    if (sceIoLseek(fd, (SceOff)start, SCE_SEEK_SET) == (SceOff)start &&
        daemon_send_all(clientSock, header, strlen(header), NULL) && !head) {
        uint8_t bytes[4096];
        while (gRunning && remaining) {
            SceSize size = remaining < sizeof(bytes) ? (SceSize)remaining : sizeof(bytes);
            int n = sceIoRead(fd, bytes, size);
            if (n <= 0 || !daemon_send_all(clientSock, bytes, (size_t)n, NULL)) break;
            remaining -= (uint64_t)n;
        }
    }
    sceIoClose(fd);
}

static void handle_daemon_proxy_client(int clientSock) {
    if (clientSock < 0) return;

    char req[2048];
    size_t reqLen = 0;
    sceClibMemset(req, 0, sizeof(req));
    for (int t = 0; t < 8 && reqLen + 1 < sizeof(req); ++t) {
        int n = sceNetRecv(clientSock, req + reqLen, (unsigned int)(sizeof(req) - 1 - reqLen), 0);
        if (n <= 0) break;
        reqLen += (size_t)n;
        req[reqLen] = '\0';
        if (strstr(req, "\r\n\r\n") != NULL) break;
    }

    if (reqLen == 0) {
        sceNetSocketClose(clientSock);
        return;
    }

    /* Fast startup handshake for PSVitaHub.self */
    if (strncmp(req, "GET /ping", 9) == 0 || strncmp(req, "HEAD /ping", 10) == 0) {
        char pong[256];
        sceClibSnprintf(pong, sizeof(pong),
                        "HTTP/1.1 200 OK\r\n"
                        "X-PSVitaHub-Daemon: 1\r\n"
                        "X-PSVitaHub-Daemon-Ver: %d\r\n"
                        "Content-Type: text/plain\r\n"
                        "Content-Length: 2\r\n"
                        "Connection: close\r\n\r\nOK",
                        (int)DAEMON_VERSION_INT);
        daemon_send_all(clientSock, pong, strlen(pong), NULL);
        sceNetSocketClose(clientSock);
        return;
    }

    int isHead = (strncmp(req, "HEAD ", 5) == 0);
    int isGet = (strncmp(req, "GET ", 4) == 0);
    if (!isHead && !isGet) {
        const char* r405 = "HTTP/1.1 405 Method Not Allowed\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        daemon_send_all(clientSock, r405, strlen(r405), NULL);
        sceNetSocketClose(clientSock);
        return;
    }

    /* Parse /dl/<taskId>.<ext> or /fetch?id=<taskId> */
    char taskId[64];
    char reqExt[16];
    sceClibMemset(taskId, 0, sizeof(taskId));
    sceClibSnprintf(reqExt, sizeof(reqExt), "pkg");

    const char* dlPos = strstr(req, "/dl/");
    if (dlPos) {
        dlPos += 4;
        char seg[96];
        size_t w = 0;
        while (*dlPos && *dlPos != ' ' && *dlPos != '?' && *dlPos != '&' &&
               *dlPos != '\r' && *dlPos != '\n' && w + 1 < sizeof(seg)) {
            seg[w++] = *dlPos++;
        }
        seg[w] = '\0';
        const char* dot = strrchr(seg, '.');
        if (dot && dot > seg) {
            size_t tlen = (size_t)(dot - seg);
            if (tlen >= sizeof(taskId)) tlen = sizeof(taskId) - 1;
            sceClibMemcpy(taskId, seg, tlen);
            taskId[tlen] = '\0';
            size_t elen = strlen(dot + 1);
            if (elen >= sizeof(reqExt)) elen = sizeof(reqExt) - 1;
            for (size_t i = 0; i < elen; ++i) reqExt[i] = to_lower_ch(dot[1 + i]);
            reqExt[elen] = '\0';
        } else {
            sceClibSnprintf(taskId, sizeof(taskId), "%s", seg);
        }
    } else {
        const char* idPos = strstr(req, "/fetch?id=");
        if (idPos) {
            idPos += 10;
            size_t w = 0;
            while (*idPos && *idPos != ' ' && *idPos != '&' &&
                   *idPos != '\r' && *idPos != '\n' && w + 1 < sizeof(taskId)) {
                taskId[w++] = *idPos++;
            }
            taskId[w] = '\0';
        }
    }

    const char* mimeType = "application/octet-stream";
    if (strcmp(reqExt, "jpg") == 0 || strcmp(reqExt, "jpeg") == 0) mimeType = "image/jpeg";
    else if (strcmp(reqExt, "mp4") == 0) mimeType = "video/mp4";
    else if (strcmp(reqExt, "mp3") == 0) mimeType = "audio/mpeg";

    char qPath[160];
    char localJson[4096];
    DaemonRecord rec;
    sceClibSnprintf(qPath, sizeof(qPath), "%s/%s.json", QUEUE_DIR, taskId);
    if (taskId[0] == '\0' || !read_queue_record_buf(qPath, &rec, localJson, sizeof(localJson)) || rec.url[0] == '\0') {
        const char* r404 = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        daemon_send_all(clientSock, r404, strlen(r404), NULL);
        sceNetSocketClose(clientSock);
        return;
    }

    /* Parse optional Range: bytes=start-end */
    int hasRange = 0, hasRangeEnd = 0;
    uint64_t rangeStart = 0, rangeEnd = 0;
    const char* rPos = find_substr_ci(req, "range: bytes=");
    if (rPos) {
        rPos += 13;
        const char* dash = strchr(rPos, '-');
        const char* eol = strchr(rPos, '\n');
        if (dash && (!eol || dash < eol)) {
            hasRange = 1;
            rangeStart = parse_u64_str(rPos);
            if (dash[1] >= '0' && dash[1] <= '9') {
                hasRangeEnd = 1;
                rangeEnd = parse_u64_str(dash + 1);
            }
        }
    }

    if (strcmp(rec.kind, "auto_pkg") == 0) {
        if (strcmp(taskId, rec.taskId) == 0) {
            serve_cached_pkg(clientSock, &rec, isHead, hasRange, rangeStart, hasRangeEnd, rangeEnd);
        }
        sceNetSocketClose(clientSock);
        return;
    }

    uint64_t totalLen = rec.totalBytes;
    if (totalLen == 0 || (hasRange && rangeStart >= totalLen)) {
        uint64_t probed = daemon_http_probe_length(rec.url);
        if (probed > 0) totalLen = probed;
    }

    audit_log("PROXY %s id='%s' ext='%s' range=%d(%llu..%llu) len=%llu url='%s'",
              isHead ? "HEAD" : "GET", taskId, reqExt, hasRange,
              (unsigned long long)rangeStart, (unsigned long long)(hasRangeEnd ? rangeEnd : 0),
              (unsigned long long)totalLen, rec.url);

    if (isHead) {
        if (totalLen == 0) {
            const char* r502 = "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            daemon_send_all(clientSock, r502, strlen(r502), NULL);
            sceNetSocketClose(clientSock);
            return;
        }
        char hdr[640];
        if (hasRange) {
            uint64_t endB = (hasRangeEnd && rangeEnd < totalLen) ? rangeEnd : (totalLen - 1);
            uint64_t partL = (endB >= rangeStart) ? (endB - rangeStart + 1) : 0;
            sceClibSnprintf(hdr, sizeof(hdr),
                            "HTTP/1.1 206 Partial Content\r\n"
                            "Content-Range: bytes %llu-%llu/%llu\r\n"
                            "Content-Length: %llu\r\n"
                            "Accept-Ranges: bytes\r\n"
                            "Content-Type: %s\r\n"
                            "Content-Disposition: attachment; filename=\"%s.%s\"\r\n"
                            "Connection: close\r\n\r\n",
                            (unsigned long long)rangeStart, (unsigned long long)endB,
                            (unsigned long long)totalLen, (unsigned long long)partL,
                            mimeType, taskId, reqExt);
        } else {
            sceClibSnprintf(hdr, sizeof(hdr),
                            "HTTP/1.1 200 OK\r\n"
                            "Content-Length: %llu\r\n"
                            "Accept-Ranges: bytes\r\n"
                            "Content-Type: %s\r\n"
                            "Content-Disposition: attachment; filename=\"%s.%s\"\r\n"
                            "Connection: close\r\n\r\n",
                            (unsigned long long)totalLen, mimeType, taskId, reqExt);
        }
        daemon_send_all(clientSock, hdr, strlen(hdr), NULL);
        sceNetSocketClose(clientSock);
        return;
    }

    /* Accelerate archive.org downloads (>= 512 KB) using 4x parallel Range connections */
    if (find_substr_ci(rec.url, "archive.org") != NULL) {
        if (archive_parallel_stream(clientSock, qPath, &rec, taskId, reqExt, mimeType,
                                    hasRange, rangeStart, hasRangeEnd, rangeEnd, totalLen)) {
            return;
        }
    }

    /* Stream GET via BearSSL TLS 1.2 (ECDSA + RSA + ChaCha20/AES-GCM + SNI) directly over SceNet */
    char rhdr[96];
    rhdr[0] = '\0';
    if (hasRange) {
        if (hasRangeEnd) {
            uint64_t capped = (totalLen > 0 && rangeEnd >= totalLen) ? (totalLen - 1) : rangeEnd;
            sceClibSnprintf(rhdr, sizeof(rhdr), "bytes=%llu-%llu",
                            (unsigned long long)rangeStart, (unsigned long long)capped);
        } else {
            sceClibSnprintf(rhdr, sizeof(rhdr), "bytes=%llu-", (unsigned long long)rangeStart);
        }
    }

    int openErr = 0, statusCode = 0;
    uint64_t upCl = 0, upTot = 0;
    DaemonHttpStream* upStream = daemon_http_open(rec.url, "GET", hasRange ? rhdr : NULL,
                                                  &openErr, &statusCode, &upCl, &upTot);
    if (!upStream || statusCode < 200 || statusCode >= 400) {
        audit_log("PROXY BearSSL GET FAILED id='%s' err=%d status=%d", taskId, openErr, statusCode);
        if (upStream) daemon_http_close(upStream);
        const char* r502 = "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        daemon_send_all(clientSock, r502, strlen(r502), NULL);
        sceNetSocketClose(clientSock);
        return;
    }

    if (hasRange && totalLen > 0 && upTot != totalLen) {
        audit_log("PROXY rejected changed total id='%s' expected=%llu actual=%llu",
                  taskId, (unsigned long long)totalLen, (unsigned long long)upTot);
        daemon_http_close(upStream);
        const char* r502 = "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        daemon_send_all(clientSock, r502, strlen(r502), NULL);
        sceNetSocketClose(clientSock);
        return;
    }
    if (upTot > 0) totalLen = upTot;
    else if (totalLen == 0 && statusCode == 200 && upCl > 0) totalLen = upCl;
    uint64_t respLen = (upCl > 0) ? upCl : totalLen;

    char hdr[640];
    if (hasRange && totalLen > 0 && statusCode == 206) {
        uint64_t endB = (hasRangeEnd && rangeEnd < totalLen)
            ? rangeEnd
            : ((respLen > 0 && rangeStart + respLen - 1 < totalLen) ? (rangeStart + respLen - 1) : (totalLen - 1));
        uint64_t partL = (endB >= rangeStart) ? (endB - rangeStart + 1) : respLen;
        sceClibSnprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 206 Partial Content\r\n"
                        "Content-Range: bytes %llu-%llu/%llu\r\n"
                        "Content-Length: %llu\r\n"
                        "Accept-Ranges: bytes\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Disposition: attachment; filename=\"%s.%s\"\r\n"
                        "Connection: close\r\n\r\n",
                        (unsigned long long)rangeStart, (unsigned long long)endB,
                        (unsigned long long)totalLen, (unsigned long long)partL,
                        mimeType, taskId, reqExt);
    } else if (respLen > 0) {
        sceClibSnprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 200 OK\r\n"
                        "Content-Length: %llu\r\n"
                        "Accept-Ranges: bytes\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Disposition: attachment; filename=\"%s.%s\"\r\n"
                        "Connection: close\r\n\r\n",
                        (unsigned long long)respLen, mimeType, taskId, reqExt);
    } else {
        sceClibSnprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 200 OK\r\n"
                        "Accept-Ranges: bytes\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Disposition: attachment; filename=\"%s.%s\"\r\n"
                        "Connection: close\r\n\r\n",
                        mimeType, taskId, reqExt);
    }

    int sndBuf = 256 * 1024;
    int noDelay = 1;
    sceNetSetsockopt(clientSock, SCE_NET_SOL_SOCKET, SCE_NET_SO_SNDBUF, &sndBuf, sizeof(sndBuf));
    sceNetSetsockopt(clientSock, SCE_NET_IPPROTO_TCP, SCE_NET_TCP_NODELAY, &noDelay, sizeof(noDelay));

    uint64_t streamed = 0;
    uint64_t nextLogMark = 1024ULL * 1024ULL;
    int sendErr = 0;
    int readErr = 0;
    if (daemon_send_all(clientSock, hdr, strlen(hdr), &sendErr)) {
        // Allocate 64 KB I/O buffer from kernel USER_RW memblock (with 4 KB stack fallback so readErr=-99 is impossible!)
        uint8_t stackFallbackBuf[4096];
        SceUID ioUid = sceKernelAllocMemBlock("PSVH_IoBuf", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, 65536, NULL);
        void* ioBase = NULL;
        uint8_t* ioBuf = stackFallbackBuf;
        size_t ioChunk = sizeof(stackFallbackBuf);
        if (ioUid >= 0 && sceKernelGetMemBlockBase(ioUid, &ioBase) >= 0 && ioBase) {
            ioBuf = (uint8_t*)ioBase;
            ioChunk = 65536;
        } else {
            if (ioUid >= 0) { sceKernelFreeMemBlock(ioUid); ioUid = -1; }
        }
        while (gRunning) {
            int r = daemon_http_read(upStream, ioBuf, ioChunk);
            if (r < 0) { readErr = r; break; }
            if (r == 0) break;
            if (!daemon_send_all(clientSock, ioBuf, (size_t)r, &sendErr)) break;
            streamed += (uint64_t)r;
            if (streamed >= nextLogMark) {
                audit_log("PROXY BearSSL progress id='%s' sent=%llu/%llu",
                          taskId, (unsigned long long)streamed, (unsigned long long)totalLen);
                nextLogMark += 4ULL * 1024ULL * 1024ULL;
            }
        }
        if (ioUid >= 0) sceKernelFreeMemBlock(ioUid);
    }

    if (readErr == 0 && sendErr == 0 && respLen > 0 && streamed != respLen) readErr = -51;

    audit_log("PROXY BearSSL GET finished id='%s' http=%d streamed=%llu/%llu readErr=%d sendErr=%d",
              taskId, statusCode, (unsigned long long)streamed, (unsigned long long)totalLen,
              readErr, sendErr);

    if (readErr == 0 && sendErr == 0 && totalLen > 0 && (rangeStart + streamed) >= totalLen && !hasRangeEnd) {
        gLastExportInterceptUs = sceKernelGetProcessTimeWide();
        rec.downloadedBytes = totalLen;
        rec.totalBytes = totalLen;
        rec.progressPct = 100;
        sceClibSnprintf(rec.status, sizeof(rec.status), "downloading");
        sceClibSnprintf(rec.statusText, sizeof(rec.statusText), "Descarga completada, instalando...");
        write_queue_record_atomic(qPath, &rec);
    }

    daemon_http_close(upStream);
    sceNetSocketClose(clientSock);
}

static int daemon_proxy_client_thread(SceSize args, void* argp) {
    (void)args;
    int clientSock = argp ? *(int*)argp : -1;
    handle_daemon_proxy_client(clientSock);
    sceKernelExitDeleteThread(0);
    return 0;
}

static int daemon_proxy_thread_entry(SceSize args, void* argp) {
    (void)args;
    (void)argp;

    /* Ensure SceNet is loaded in SceShell; BearSSL provides modern TLS 1.2 without SceHttp/SceSsl */
    int rNetM = (sceSysmoduleIsLoaded(SCE_SYSMODULE_NET) == SCE_SYSMODULE_LOADED)
                    ? 0 : sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
    audit_log("Proxy thread BearSSL TLS 1.2 ready (SceNet=0x%08X)", (unsigned)rNetM);

    while (gRunning) {
        int sock = sceNetSocket("VitaHubDPrx", SCE_NET_AF_INET, SCE_NET_SOCK_STREAM, 0);
        if (sock < 0) {
            int ne = *sceNetErrnoLoc();
            audit_log("sceNetSocket failed: ret=0x%08X sceNetErrno=%d -> lazy sceNetInit", (unsigned)sock, ne);
            if (!gDaemonNetMem) gDaemonNetMem = malloc(64 * 1024);
            SceNetInitParam np;
            sceClibMemset(&np, 0, sizeof(np));
            np.memory = gDaemonNetMem;
            np.size = gDaemonNetMem ? (64 * 1024) : 0;
            np.flags = 0;
            int rInit = gDaemonNetMem ? sceNetInit(&np) : -1;
            audit_log("lazy sceNetInit -> 0x%08X", (unsigned)rInit);
            /* If SCE_NET_ERROR_EEXIST (already initialized by SceShell), immediately retry socket creation */
            if (rInit == 0 || rInit == (int)SCE_NET_ERROR_EEXIST) {
                sock = sceNetSocket("VitaHubDPrx", SCE_NET_AF_INET, SCE_NET_SOCK_STREAM, 0);
            }
            if (sock < 0) {
                sceKernelDelayThread(2 * 1000 * 1000);
                continue;
            }
        }
        int reuse = 1;
        sceNetSetsockopt(sock, SCE_NET_SOL_SOCKET, SCE_NET_SO_REUSEADDR, &reuse, sizeof(reuse));

        SceNetSockaddrIn addr;
        sceClibMemset(&addr, 0, sizeof(addr));
        addr.sin_len = sizeof(addr);
        addr.sin_family = SCE_NET_AF_INET;
        addr.sin_port = sceNetHtons(PROXY_PORT);
        addr.sin_addr.s_addr = sceNetHtonl(0x7F000001u);

        int rBind = sceNetBind(sock, (SceNetSockaddr*)&addr, sizeof(addr));
        int rListen = (rBind >= 0) ? sceNetListen(sock, 8) : -1;
        if (rBind < 0 || rListen < 0) {
            int ne = *sceNetErrnoLoc();
            audit_log("bind/listen 127.0.0.1:%u failed: bind=0x%08X listen=0x%08X sceNetErrno=%d",
                      (unsigned)PROXY_PORT, (unsigned)rBind, (unsigned)rListen, ne);
            sceNetSocketClose(sock);
            sceKernelDelayThread(2 * 1000 * 1000);
            continue;
        }

        gProxyListenSock = sock;
        gProxyAlive = 1;
        audit_log("PERMANENT PROXY BOUND & LISTENING on 127.0.0.1:%u (sock=%d)", (unsigned)PROXY_PORT, sock);

        while (gRunning) {
            SceNetSockaddrIn caddr;
            unsigned int clen = sizeof(caddr);
            int client = sceNetAccept(sock, (SceNetSockaddr*)&caddr, &clen);
            if (client < 0) {
                if (!gRunning) break;
                int ne = *sceNetErrnoLoc();
                audit_log("sceNetAccept returned 0x%08X sceNetErrno=%d -> rebinding socket after sleep/reset",
                          (unsigned)client, ne);
                sceKernelDelayThread(1500 * 1000);
                break; /* Cleanly close & re-bind 127.0.0.1:19850 after suspend/resume */
            }
            SceUID cth = sceKernelCreateThread(
                "VitaHubDPrxCl",
                daemon_proxy_client_thread,
                0x80,
                0x8000, /* 32 KB stack (BearSSL + large buffers on USER_RW heap) */
                0,
                0,
                NULL
            );
            if (cth >= 0) {
                int rStart = sceKernelStartThread(cth, sizeof(client), &client);
                if (rStart < 0) {
                    audit_log("VitaHubDPrxCl start failed: 0x%08X", (unsigned)rStart);
                    sceKernelDeleteThread(cth);
                    sceNetSocketClose(client);
                }
            } else {
                audit_log("VitaHubDPrxCl create failed: 0x%08X", (unsigned)cth);
                sceNetSocketClose(client);
            }
        }

        gProxyAlive = 0;
        if (gProxyListenSock >= 0) {
            sceNetSocketClose(gProxyListenSock);
            gProxyListenSock = -1;
        }
    }
    return 0;
}

/*
 * Intercept SceShell ExportFile when a PSVitaHub BGDL photo/media task (.vpk / .zip)
 * reaches 100% in ux0:bgdl/t/%08x/. Parses d0.pdb via proper TLV keys (0x00CB filename /
 * 0x00CA URL), atomically moves the payload to ux0:data/PSVitaHub/ready/<taskId>.bin,
 * records the task's Title ID for notification tap redirection, patches d0.pdb/d1.pdb,
 * and returns 0 so LiveArea shows a clean completed notification with zero C2 error!
 */
static int ExportFilePatched(uint32_t* data) {
    int res = TAI_CONTINUE(int, gExportFileRef, data);
    if (res < 0 && data && data[0]) {
        uint32_t num = *(uint32_t*)data[0];
        char folder[16], pdbPath[128];
        sceClibSnprintf(folder, sizeof(folder), "%08x", (unsigned)num);
        sceClibSnprintf(pdbPath, sizeof(pdbPath), "ux0:bgdl/t/%s/d0.pdb", folder);

        char fileName[128];
        char taskId[64];
        sceClibMemset(fileName, 0, sizeof(fileName));
        sceClibMemset(taskId, 0, sizeof(taskId));

        if (!read_pdb_string_key(pdbPath, 0x00CBu, fileName, sizeof(fileName))) {
            char urlBuf[256];
            if (read_pdb_string_key(pdbPath, 0x00CAu, urlBuf, sizeof(urlBuf))) {
                const char* slash = strrchr(urlBuf, '/');
                if (slash && slash[1]) {
                    sceClibSnprintf(fileName, sizeof(fileName), "%s", slash + 1);
                }
            }
        }

        if (fileName[0] != '\0') {
            const char* dot = strrchr(fileName, '.');
            size_t copyLen = (dot && dot > fileName) ? (size_t)(dot - fileName) : strlen(fileName);
            if (copyLen >= sizeof(taskId)) copyLen = sizeof(taskId) - 1;
            sceClibMemcpy(taskId, fileName, copyLen);
            taskId[copyLen] = '\0';

            char qPath[160];
            sceClibSnprintf(qPath, sizeof(qPath), "%s/%s.json", QUEUE_DIR, taskId);
            if (taskId[0] != '\0' && path_exists(qPath)) {
                char* tmpJson = (char*)malloc(4096);
                DaemonRecord qrec;
                int hasRec = 0;
                if (tmpJson) {
                    hasRec = read_queue_record_buf(qPath, &qrec, tmpJson, 4096);
                    free(tmpJson);
                }

                if (hasRec) {
                    int hasBubble = (strcmp(qrec.kind, "vpk") == 0)
                        ? is_valid_title_id(qrec.titleId)
                        : is_bubble_installed(qrec.titleId);
                    record_completed_note(num, taskId, qrec.titleId, hasBubble);
                    patch_pdb_completed(folder, qrec.titleId, qrec.contentId, hasBubble, !hasBubble);
                }

                gLastExportInterceptUs = sceKernelGetProcessTimeWide();

                char bgdlFile[256], readyFile[256];
                sceClibSnprintf(bgdlFile, sizeof(bgdlFile), "ux0:bgdl/t/%s/%s", folder, fileName);
                sceClibSnprintf(readyFile, sizeof(readyFile), "%s/%s.bin", READY_DIR, taskId);
                if (path_exists(bgdlFile)) {
                    make_dirs(READY_DIR);
                    sceIoRemove(readyFile);
                    int rMove = sceIoRename(bgdlFile, readyFile);
                    audit_log("ExportFile intercepted (orig=0x%08X) '%s' -> '%s' ret=0x%08X",
                              (unsigned)res, bgdlFile, readyFile, (unsigned)rMove);
                    if (rMove >= 0) return 0;
                } else {
                    audit_log("ExportFile suppressed (orig=0x%08X) for already-extracted task '%s'",
                              (unsigned)res, taskId);
                    return 0;
                }
            }
        }
    }
    return res;
}

/*
 * Intercept SceShell notification tap launches that would open the Photos app (photo: / NPXS10004)
 * for a completed PSVitaHub BGDL notification, and redirect them directly to psgm:play?titleid=<TITLE_ID>
 * (or suppress Photos cleanly for informational-only Data Files / plugins with no bubble).
 * Normal taps on the LiveArea Photos bubble (NPXS10004 with NULL/empty param) pass through untouched!
 */
static int uri_is_photo_related(const char* uri) {
    if (!uri || uri[0] == '\0') return 0;
    return (find_substr_ci(uri, "photo:") != NULL ||
            find_substr_ci(uri, "psphoto:") != NULL ||
            find_substr_ci(uri, "camera:") != NULL ||
            find_substr_ci(uri, "NPXS10004") != NULL);
}

static int LaunchAppByUriPatched(int flags, const char* uri) {
    if (uri && uri_is_photo_related(uri)) {
        audit_log("SceShell LaunchAppByUri flags=0x%08X uri='%s'", (unsigned)flags, uri);
        char targetTid[16];
        int hasBubble = 0;
        if (lookup_completed_note_for_launch(uri, targetTid, sizeof(targetTid), &hasBubble)) {
            if (hasBubble && is_valid_title_id(targetTid)) {
                char playUri[64];
                sceClibSnprintf(playUri, sizeof(playUri), "psgm:play?titleid=%s", targetTid);
                audit_log("Notification tap redirected '%s' -> '%s' (flags=0x20000)", uri, playUri);
                return TAI_CONTINUE(int, gLaunchByUriRef, 0x20000, playUri);
            }
            audit_log("Notification tap suppressed Photos URI '%s' (informational task)", uri);
            return 0;
        }
    }
    return TAI_CONTINUE(int, gLaunchByUriRef, flags, uri);
}

static SceUID LaunchAppByName2ForShellPatched(const char* name, const char* param, void* optParam) {
    if (name && strcmp(name, "NPXS10004") == 0) {
        audit_log("SceShell LaunchAppByName2ForShell name='NPXS10004' param='%s'",
                  param ? param : "(null)");
        /* Only intercept parameterized launches (notification/photo URI), NEVER plain LiveArea Photos bubble taps */
        if (param && param[0] != '\0') {
            char targetTid[16];
            int hasBubble = 0;
            if (lookup_completed_note_for_launch(param, targetTid, sizeof(targetTid), &hasBubble)) {
                if (hasBubble && is_valid_title_id(targetTid)) {
                    audit_log("Notification tap NPXS10004(param='%s') redirected -> '%s'", param, targetTid);
                    return TAI_CONTINUE(SceUID, gLaunchByName2Ref, targetTid, NULL, optParam);
                }
                audit_log("Notification tap NPXS10004 suppressed (informational task)");
                return 0;
            }
        }
    }
    return TAI_CONTINUE(SceUID, gLaunchByName2Ref, name, param, optParam);
}

static int LaunchAppByNameForShellPatched(int flags, const char* name, const char* param) {
    if (name && strcmp(name, "NPXS10004") == 0) {
        audit_log("SceShell LaunchAppByNameForShell flags=0x%08X name='NPXS10004' param='%s'",
                  (unsigned)flags, param ? param : "(null)");
        if (param && param[0] != '\0') {
            char targetTid[16];
            int hasBubble = 0;
            if (lookup_completed_note_for_launch(param, targetTid, sizeof(targetTid), &hasBubble)) {
                if (hasBubble && is_valid_title_id(targetTid)) {
                    audit_log("Notification tap (NameForShell) NPXS10004 redirected -> '%s'", targetTid);
                    return TAI_CONTINUE(int, gLaunchByNameRef, flags, targetTid, NULL);
                }
                audit_log("Notification tap (NameForShell) NPXS10004 suppressed");
                return 0;
            }
        }
    }
    return TAI_CONTINUE(int, gLaunchByNameRef, flags, name, param);
}

static void seed_completed_notes_from_queue(void) {
    SceUID dfd = sceIoDopen(QUEUE_DIR);
    if (dfd < 0) return;
    SceIoDirent ent;
    while (sceIoDread(dfd, &ent) > 0) {
        if (ent.d_name[0] == '.' || SCE_S_ISDIR(ent.d_stat.st_mode)) continue;
        size_t nlen = strlen(ent.d_name);
        if (nlen < 6 || strcmp(ent.d_name + nlen - 5, ".json") != 0) continue;
        char fullPath[256];
        sceClibSnprintf(fullPath, sizeof(fullPath), "%s/%s", QUEUE_DIR, ent.d_name);
        DaemonRecord rec;
        if (read_queue_record(fullPath, &rec) && strcmp(rec.status, "completed") == 0) {
            int hasBubble = is_bubble_installed(rec.titleId);
            record_completed_note(rec.bgdlId, rec.taskId, rec.titleId, hasBubble);
        }
    }
    sceIoDclose(dfd);
}

static int is_valid_user_ptr(const void* p) {
    uintptr_t a = (uintptr_t)p;
    return (a >= 0x81000000u && a < 0xE0000000u);
}

static const char* safe_paf_cstr(const void* base, size_t off) {
    const char* p = *(const char* const*)((const uint8_t*)base + off);
    return is_valid_user_ptr(p) ? p : "";
}

/*
 * Safe SceShell import hook on SceLsdb (0x315B9FD6):
 * If SceShell posts the redundant "El contenido se ha agregado a [Foto]" (NPXS10004)
 * notice after any PSVitaHub VPK / Data Files download or export, suppress that Photos
 * card completely so ONLY our clean native game notification appears!
 */
static int SceLsdbSendNoticePatched(void* data, int a2) {
    if (!gSendingOwnNotice && data != NULL) {
        const uint64_t lastExportUs = gLastExportInterceptUs;
        const uint64_t nowUs = sceKernelGetProcessTimeWide();
        const int hasExportAge = lastExportUs > 0 && nowUs >= lastExportUs;
        const uint64_t ageUs = hasExportAge ? nowUs - lastExportUs : 0;
        if (!hasExportAge || ageUs >= 60000000ULL) {
            if (hasExportAge && ageUs < 180000000ULL) {
                audit_log("SceLsdb notice outside filter window: exportAgeMs=%llu",
                          (unsigned long long)(ageUs / 1000ULL));
            }
            return TAI_CONTINUE(int, gLsdbSendHookRef, data, a2);
        }

        const char* sender = safe_paf_cstr(data, 0x00);
        const char* icon   = safe_paf_cstr(data, 0x30);
        const char* msg    = safe_paf_cstr(data, 0xBC);
        const char* target = safe_paf_cstr(data, 0xCC);
        const char* param  = safe_paf_cstr(data, 0xD8);
        const int isPhoto =
            strncmp(sender, "NPXS10004", 9) == 0 ||
            strncmp(target, "NPXS10004", 9) == 0 ||
            find_substr_ci(param, "photo:") != NULL ||
            find_substr_ci(param, "NPXS10004") != NULL ||
            find_substr_ci(msg, "Foto") != NULL ||
            find_substr_ci(msg, "Photo") != NULL;
        const int isBgdl = find_substr_ci(icon, "ux0:bgdl/") != NULL;
        const int suppress = isPhoto || isBgdl;
        audit_log("SceLsdb notice intercept check: suppress=%d photo=%d bgdl=%d exportAgeMs=%llu",
                  suppress, isPhoto, isBgdl, (unsigned long long)(ageUs / 1000ULL));
        if (suppress) return 0;
    }
    return TAI_CONTINUE(int, gLsdbSendHookRef, data, a2);
}

static void install_export_hook_delayed(void) {
    if (gExportHookUid < 0) {
        tai_module_info_t info;
        sceClibMemset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        if (taiGetModuleInfo("SceShell", &info) >= 0) {
            uint32_t offset = 0;
            switch (info.module_nid) {
                case 0x0552F692: /* 3.60 retail */
                    offset = 0x1163F6;
                    daemon_module_get_offset(info.modid, 0, 0x42930Cu | 1u, &gSceShellNoticeInit);
                    daemon_module_get_offset(info.modid, 0, 0x408E14u | 1u, &gSceShellSetUtf8);
                    daemon_module_get_offset(info.modid, 0, 0x4163E8u | 1u, &gSceShellNoticeClean);
                    break;
                case 0x6CB01295: /* 3.60 PDEL */
                    offset = 0x111D5A;
                    daemon_module_get_offset(info.modid, 0, 0x41AA30u | 1u, &gSceShellNoticeInit);
                    daemon_module_get_offset(info.modid, 0, 0x3FAD88u | 1u, &gSceShellSetUtf8);
                    daemon_module_get_offset(info.modid, 0, 0x408298u | 1u, &gSceShellNoticeClean);
                    break;
                case 0xEAB89D5C: /* 3.60 PTEL */
                    offset = 0x112756;
                    break;
                case 0x5549BF1F: /* 3.65 retail */
                    offset = 0x11644E;
                    daemon_module_get_offset(info.modid, 0, 0x429754u | 1u, &gSceShellNoticeInit);
                    daemon_module_get_offset(info.modid, 0, 0x40925Cu | 1u, &gSceShellSetUtf8);
                    daemon_module_get_offset(info.modid, 0, 0x416830u | 1u, &gSceShellNoticeClean);
                    break;
                case 0x34B4D82E: /* 3.67 retail */
                case 0x12DAC0F3: /* 3.68 retail */
                case 0x0703C828: /* 3.69 retail */
                case 0x2053B5A5: /* 3.70 retail */
                case 0xF476E785: /* 3.71 retail */
                case 0x939FFBE9: /* 3.72 retail */
                case 0x734D476A: /* 3.73 retail */
                    offset = 0x11644E;
                    break;
                case 0xE6A02F2B: /* 3.65 PDEL */
                    offset = 0x111DB2;
                    break;
                case 0x587F9CED: /* 3.65 PTEL */
                    offset = 0x1127AE;
                    break;
                default:
                    break;
            }
            if (offset != 0) {
                gExportHookUid = taiHookFunctionOffset(&gExportFileRef, info.modid, 0, offset, 1, ExportFilePatched);
                log_debug("DAEMON", "ExportFile hook installed (SceShell nid=0x%08X off=0x%X uid=0x%08X)",
                          (unsigned)info.module_nid, (unsigned)offset, (unsigned)gExportHookUid);
            }
        }
    }

    /* Resolve native SceLsdb notification export (0x315B9FD6) */
    if (!gSceLsdbSendNotice) {
        int rLsdb = taiGetModuleExportFunc("SceLsdb", 0xFFFFFFFFu, 0x315B9FD6u, (uintptr_t*)&gSceLsdbSendNotice);
        log_debug("DAEMON", "SceLsdb(0x315B9FD6) resolve ret=0x%08X ptr=0x%08X noticeInit=0x%08X",
                  (unsigned)rLsdb, (unsigned)(uintptr_t)gSceLsdbSendNotice,
                  (unsigned)(uintptr_t)gSceShellNoticeInit);
    }

    /* Safe import-only hook on SceShell's SceLsdb call to suppress redundant [Foto] cards */
    if (gLsdbSendHookUid < 0) {
        gLsdbSendHookUid = taiHookFunctionImport(
            &gLsdbSendHookRef, TAI_MAIN_MODULE, TAI_ANY_LIBRARY, 0x315B9FD6u, SceLsdbSendNoticePatched);
        log_debug("DAEMON", "SceLsdb import hook uid=0x%08X", (unsigned)gLsdbSendHookUid);
    }

    /* SAFE import-only hooks on SceShell (NEVER taiHookFunctionExport on SceDriverUser syscall thunks!) */
    if (gLaunchByUriHookUid < 0) {
        gLaunchByUriHookUid = taiHookFunctionImport(
            &gLaunchByUriRef, TAI_MAIN_MODULE, TAI_ANY_LIBRARY, 0x003C634F, LaunchAppByUriPatched);
        log_debug("DAEMON", "LaunchAppByUri import hook uid=0x%08X", (unsigned)gLaunchByUriHookUid);
    }
    if (gLaunchByName2HookUid < 0) {
        gLaunchByName2HookUid = taiHookFunctionImport(
            &gLaunchByName2Ref, TAI_MAIN_MODULE, TAI_ANY_LIBRARY, 0x6412F2D4, LaunchAppByName2ForShellPatched);
        log_debug("DAEMON", "LaunchAppByName2ForShell import hook uid=0x%08X", (unsigned)gLaunchByName2HookUid);
    }
    if (gLaunchByNameHookUid < 0) {
        gLaunchByNameHookUid = taiHookFunctionImport(
            &gLaunchByNameRef, TAI_MAIN_MODULE, TAI_ANY_LIBRARY, 0xA1D43805, LaunchAppByNameForShellPatched);
        log_debug("DAEMON", "LaunchAppByNameForShell import hook uid=0x%08X", (unsigned)gLaunchByNameHookUid);
    }
}

#define AUTO_DOWNLOAD_BLOCK (1024ULL * 1024ULL)

typedef struct {
    uint64_t total;
    char validator[160];
} AutoDownloadIdentity;

static uint64_t auto_download_offset(uint64_t fileSize, uint64_t total) {
    if (total == 0 || fileSize > total) return 0;
    /* Only the .done rename commits the final block. */
    if (fileSize == total) --fileSize;
    return fileSize - fileSize % AUTO_DOWNLOAD_BLOCK;
}

static void auto_download_fail(const char* recordPath, DaemonRecord* rec, const char* message) {
    if (!path_exists(recordPath)) return;
    sceClibSnprintf(rec->status, sizeof(rec->status), "failed");
    sceClibSnprintf(rec->statusText, sizeof(rec->statusText), "%s", message);
    write_queue_record_atomic(recordPath, rec);
}

static const char* prepare_cached_pkg_rif(const DaemonRecord* rec, int pspOrPs1,
                                          char* path, size_t pathCap) {
    uint8_t bytes[1024];
    size_t size = rec->zrif[0] ? decode_rif(rec->zrif, bytes, sizeof(bytes)) : 0;
    if (!size && pspOrPs1) {
        char cid[64];
        if (rec->contentId[0]) {
            sceClibSnprintf(cid, sizeof(cid), "%s", rec->contentId);
        } else {
            const char* tid = strlen(rec->titleId) == 9 ? rec->titleId : "PSVITAHUB";
            sceClibSnprintf(cid, sizeof(cid), "EP9000-%s_00-0000000000000000", tid);
        }
        size = 0x200;
        sceClibMemset(bytes, 0, size);
        const uint64_t account = UINT64_C(0x0123456789ABCDEF);
        sceClibMemcpy(bytes + 0x08, &account, sizeof(account));
        size_t cidLength = strlen(cid);
        if (cidLength > 0x2F) cidLength = 0x2F;
        sceClibMemcpy(bytes + 0x10, cid, cidLength);
        sceClibMemset(bytes + 0x70, 0xFF, 0x28);
    }
    if (!size) return NULL;
    sceClibSnprintf(path, pathCap, "%s/%s.auto.rif", READY_DIR, rec->taskId);
    return write_file_bytes(path, bytes, size) ? path : NULL;
}

static int find_cached_pkg_bgdl_task(const char* url, uint32_t* id) {
    SceUID dir = sceIoDopen("ux0:bgdl/t");
    if (dir < 0) return 0;
    int found = 0;
    SceIoDirent entry;
    while (sceIoDread(dir, &entry) > 0) {
        if (!SCE_S_ISDIR(entry.d_stat.st_mode) || strlen(entry.d_name) != 8) continue;
        uint32_t parsed = 0;
        const char* digit = entry.d_name;
        for (; *digit; ++digit) {
            char c = to_lower_ch(*digit);
            if (c >= '0' && c <= '9') parsed = (parsed << 4) | (uint32_t)(c - '0');
            else if (c >= 'a' && c <= 'f') parsed = (parsed << 4) | (uint32_t)(c - 'a' + 10);
            else break;
        }
        if (*digit) continue;
        char pdb[128], actualUrl[192];
        sceClibSnprintf(pdb, sizeof(pdb), "ux0:bgdl/t/%s/d0.pdb", entry.d_name);
        if (read_pdb_string_key(pdb, 0xCAu, actualUrl, sizeof(actualUrl)) && strcmp(url, actualUrl) == 0) {
            *id = parsed;
            found = 1;
            break;
        }
    }
    sceIoDclose(dir);
    return found;
}

static void handoff_cached_pkg(const char* recordPath, DaemonRecord* rec) {
    char url[192];
    sceClibSnprintf(url, sizeof(url), "http://127.0.0.1:%u/dl/%s.pkg",
                    (unsigned)PROXY_PORT, rec->taskId);
    uint32_t id = 0;
    if (!find_cached_pkg_bgdl_task(url, &id)) {
        SceIoDevInfo disk;
        if (sceIoDevctl("ux0:", 0x3001, NULL, 0, &disk, sizeof(disk)) >= 0 &&
            disk.free_size < rec->totalBytes) {
            const char* message = "PKG descargado. Falta espacio para instalarlo";
            if (strcmp(rec->statusText, message) != 0) {
                sceClibSnprintf(rec->statusText, sizeof(rec->statusText), "%s", message);
                write_queue_record_atomic(recordPath, rec);
            }
            return;
        }

        /* Open the client lazily, after normal shell startup and only for a complete PKG. */
        static NativeBgdlClient* client;
        static uint64_t retryAfter;
        uint64_t now = sceKernelGetProcessTimeWide();
        if (now < retryAfter) return;
        if (!client) client = native_bgdl_open(1);
        if (!client) {
            retryAfter = now + 30ULL * 1000 * 1000;
            audit_log("AUTO PKG handoff deferred: SceDownload unavailable");
            return;
        }
        int pspOrPs1 = strcmp(rec->platform, "PSP") == 0 || strcmp(rec->platform, "PS1") == 0;
        char rifPath[192];
        const char* rif = prepare_cached_pkg_rif(rec, pspOrPs1, rifPath, sizeof(rifPath));
        if (!rif && (rec->zrif[0] || pspOrPs1)) {
            auto_download_fail(recordPath, rec, "No se pudo preparar la licencia del PKG");
            return;
        }

        int serviceResult = 0;
        int rc = native_bgdl_enqueue(client, rec->title, url, rif, "ux0:bgdl/icon0.png",
                                     pspOrPs1 ? 0x00 : 0x16, &id, &serviceResult);
        audit_log("AUTO PKG handoff id='%s' native=%u rc=0x%08X result=0x%08X",
                  rec->taskId, (unsigned)id, (unsigned)rc, (unsigned)serviceResult);
        if (rc < 0) {
            retryAfter = now + 30ULL * 1000 * 1000;
            return;
        }
    }
    if (!path_exists(recordPath)) return;

    rec->bgdlId = id;
    sceClibSnprintf(rec->bgdlFolder, sizeof(rec->bgdlFolder), "%08x", (unsigned)id);
    rec->downloadedBytes = 0;
    rec->progressPct = 0;
    sceClibSnprintf(rec->status, sizeof(rec->status), "installing");
    sceClibSnprintf(rec->statusText, sizeof(rec->statusText), "PKG entregado al instalador de LiveArea");
    write_queue_record_atomic(recordPath, rec);
}

static void auto_download_step(const char* recordPath, DaemonRecord* rec) {
    for (const char* p = rec->taskId; *p; ++p) {
        char c = *p;
        if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') &&
            !(c >= '0' && c <= '9') && c != '_' && c != '-') return;
    }
    char partial[192], meta[192], done[192];
    sceClibSnprintf(partial, sizeof(partial), "%s/%s.auto.part", READY_DIR, rec->taskId);
    sceClibSnprintf(meta, sizeof(meta), "%s/%s.auto.meta", READY_DIR, rec->taskId);
    sceClibSnprintf(done, sizeof(done), "%s/%s.auto.done", READY_DIR, rec->taskId);

    if (path_exists(done)) {
        if (strcmp(rec->kind, "auto_pkg") == 0) {
            if (strcmp(rec->status, "pkg_ready") == 0) {
                handoff_cached_pkg(recordPath, rec);
                return;
            }
            uint8_t magic[4];
            SceUID pkg = sceIoOpen(done, SCE_O_RDONLY, 0);
            int n = (pkg >= 0) ? sceIoRead(pkg, magic, sizeof(magic)) : -1;
            if (pkg >= 0) sceIoClose(pkg);
            const uint8_t expected[] = { 0x7f, 'P', 'K', 'G' };
            if (n != sizeof(magic) || memcmp(magic, expected, sizeof(magic)) != 0) {
                auto_download_fail(recordPath, rec, "El archivo descargado no es un PKG válido");
                return;
            }
            SceIoStat st;
            if (sceIoGetstat(done, &st) < 0 || st.st_size <= 0) return;
            rec->totalBytes = (uint64_t)st.st_size;
            rec->downloadedBytes = rec->totalBytes;
            rec->progressPct = 100;
            sceClibSnprintf(rec->status, sizeof(rec->status), "pkg_ready");
            sceClibSnprintf(rec->statusText, sizeof(rec->statusText),
                            "PKG descargado. Esperando al instalador de LiveArea");
            write_queue_record_atomic(recordPath, rec);
            return;
        }
        finalize_completed_record(recordPath, rec, done);
        if (!path_exists(done)) sceIoRemove(meta);
        return;
    }

    AutoDownloadIdentity identity;
    sceClibMemset(&identity, 0, sizeof(identity));
    SceUID metaFd = sceIoOpen(meta, SCE_O_RDONLY, 0);
    if (metaFd >= 0) {
        int n = sceIoRead(metaFd, &identity, sizeof(identity));
        sceIoClose(metaFd);
        if (n != sizeof(identity) || identity.validator[sizeof(identity.validator) - 1] != '\0') {
            sceClibMemset(&identity, 0, sizeof(identity));
        }
    }

    SceIoStat st;
    uint64_t offset = 0;
    if (identity.validator[0] && sceIoGetstat(partial, &st) >= 0 && st.st_size > 0) {
        offset = auto_download_offset((uint64_t)st.st_size, identity.total);
    }
    char range[80];
    uint64_t end = offset + AUTO_DOWNLOAD_BLOCK - 1;
    sceClibSnprintf(range, sizeof(range), "bytes=%llu-%llu",
                    (unsigned long long)offset, (unsigned long long)end);
    uint64_t length = 0, total = 0;
    int err = 0, status = 0;
    DaemonHttpStream* stream = daemon_http_open(rec->url, "GET", range, &err, &status, &length, &total);
    if (!stream || status != 206) {
        if (stream) daemon_http_close(stream);
        if (status == 404 || status == 410 || err == -20 || status == 416) {
            auto_download_fail(recordPath, rec, "El servidor no permite continuar esta descarga");
        } else if (strcmp(rec->statusText, "Esperando conexión para continuar") != 0 && path_exists(recordPath)) {
            sceClibSnprintf(rec->statusText, sizeof(rec->statusText), "Esperando conexión para continuar");
            write_queue_record_atomic(recordPath, rec);
        }
        return;
    }

    const char* validator = daemon_http_validator(stream);
    if (!validator[0] || (offset && (identity.total != total || strcmp(identity.validator, validator) != 0))) {
        daemon_http_close(stream);
        auto_download_fail(recordPath, rec, "No se puede verificar la versión del archivo");
        return;
    }

    if (!offset) {
        identity.total = total;
        sceClibSnprintf(identity.validator, sizeof(identity.validator), "%s", validator);
        make_dirs(READY_DIR);
        if (!write_file_bytes(meta, (const uint8_t*)&identity, sizeof(identity))) {
            daemon_http_close(stream);
            auto_download_fail(recordPath, rec, "No se pudo guardar la reanudación");
            return;
        }
    }

    SceUID fd = sceIoOpen(partial, SCE_O_WRONLY | SCE_O_CREAT | (offset ? 0 : SCE_O_TRUNC), 0666);
    if (fd < 0 || sceIoLseek(fd, (SceOff)offset, SCE_SEEK_SET) != (SceOff)offset) {
        if (fd >= 0) sceIoClose(fd);
        daemon_http_close(stream);
        auto_download_fail(recordPath, rec, "No se pudo escribir el archivo parcial");
        return;
    }

    uint64_t received = 0;
    uint8_t buf[4096];
    int writeError = 0;
    while (received < length && gRunning && path_exists(recordPath)) {
        uint64_t remaining = length - received;
        size_t want = remaining < sizeof(buf) ? (size_t)remaining : sizeof(buf);
        int n = daemon_http_read(stream, buf, want);
        if (n <= 0) break;
        if (sceIoWrite(fd, buf, (SceSize)n) != n) {
            writeError = 1;
            break;
        }
        received += (uint64_t)n;
    }
    daemon_http_close(stream);
    int synced = 0;
    if (received == length && !writeError) {
        synced = sceIoSyncByFd(fd, 0) >= 0;
        writeError = !synced;
    }
    if (!synced) {
        SceIoStat limit;
        sceClibMemset(&limit, 0, sizeof(limit));
        limit.st_size = (SceOff)offset;
        sceIoChstatByFd(fd, &limit, SCE_CST_SIZE);
    }
    sceIoClose(fd);

    if (!path_exists(recordPath)) {
        sceIoRemove(partial);
        sceIoRemove(meta);
        return;
    }
    if (writeError) {
        auto_download_fail(recordPath, rec, "Error guardando descarga en ux0:");
        return;
    }
    if (!synced) return;

    rec->downloadedBytes = offset + received;
    rec->totalBytes = total;
    rec->progressPct = (int)(rec->downloadedBytes * 100ULL / total);
    sceClibSnprintf(rec->status, sizeof(rec->status), "downloading");
    sceClibSnprintf(rec->statusText, sizeof(rec->statusText), "Descarga automática en curso");
    if (rec->downloadedBytes == total && sceIoRename(partial, done) < 0) {
        auto_download_fail(recordPath, rec, "No se pudo finalizar el archivo descargado");
        return;
    }
    audit_log("AUTO download id='%s' range=%llu..%llu total=%llu", rec->taskId,
              (unsigned long long)offset, (unsigned long long)(rec->downloadedBytes - 1),
              (unsigned long long)total);
    write_queue_record_atomic(recordPath, rec);
}

static int watcher_thread_entry(SceSize args, void* argp) {
    (void)args;
    (void)argp;

    /* Delay storage scans and shell hooks until SceShell and SD2Vita are ready. */
    for (int i = 0; i < 150 && gRunning; ++i) {
        sceKernelDelayThread(100 * 1000);
    }

    if (!gRunning) return 0;

    gQueueWriteReady = sceKernelCreateLwMutex(&gQueueWriteMutex, "VitaHubQueue", 0, 0, NULL) >= 0;
    audit_log("psvitahub_daemon ACTIVE in host PID=0x%08X (SceShell)", (unsigned)sceKernelGetProcessId());
    seed_completed_notes_from_queue();
    install_export_hook_delayed();

    /* Start the loopback proxy after SceShell and storage have initialized. */
    gProxyThread = sceKernelCreateThread(
        "VitaHubDaemonPrx",
        daemon_proxy_thread_entry,
        0x10000100,
        0x4000, /* 16 KB stack (accept loop only; workers use 32 KB + USER_RW heap) */
        0,
        0,
        NULL
    );
    if (gProxyThread >= 0) {
        int rStart = sceKernelStartThread(gProxyThread, 0, NULL);
        audit_log("VitaHubDaemonPrx created uid=0x%08X start=0x%08X",
                  (unsigned)gProxyThread, (unsigned)rStart);
    } else {
        audit_log("VitaHubDaemonPrx create FAILED: 0x%08X", (unsigned)gProxyThread);
    }

    log_debug("DAEMON", "psvitahub_daemon watcher thread ACTIVE (queue=%s ready=%s)", QUEUE_DIR, READY_DIR);

    uint32_t heartbeatTick = 0;
    while (gRunning) {
        /* Update daemon heartbeat every ~3 seconds so PSVitaHub can confirm daemon is loaded */
        ++heartbeatTick;
        write_daemon_heartbeat(heartbeatTick);

        SceUID dfd = sceIoDopen(QUEUE_DIR);
        if (dfd >= 0) {
            SceIoDirent ent;
            while (gRunning && sceIoDread(dfd, &ent) > 0) {
                if (ent.d_name[0] == '.' || SCE_S_ISDIR(ent.d_stat.st_mode)) continue;
                size_t nlen = strlen(ent.d_name);
                const char* previousSuffix = ".json.previous";
                size_t previousLen = strlen(previousSuffix);
                if (nlen > previousLen && strcmp(ent.d_name + nlen - previousLen, previousSuffix) == 0) {
                    char previous[320], canonical[320];
                    sceClibSnprintf(previous, sizeof(previous), "%s/%s", QUEUE_DIR, ent.d_name);
                    sceClibSnprintf(canonical, sizeof(canonical), "%s/%.*s",
                                    QUEUE_DIR, (int)(nlen - strlen(".previous")), ent.d_name);
                    if (!path_exists(canonical)) sceIoRename(previous, canonical);
                    else sceIoRemove(previous);
                    continue;
                }
                if (nlen < 6 || strcmp(ent.d_name + nlen - 5, ".json") != 0) continue;

                char fullPath[256];
                sceClibSnprintf(fullPath, sizeof(fullPath), "%s/%s", QUEUE_DIR, ent.d_name);

                DaemonRecord rec;
                if (!read_queue_record(fullPath, &rec)) continue;
                if (strcmp(rec.kind, "uninstall") == 0 && rec.titleId[0] != '\0' && strcmp(rec.status, "failed") != 0) {
                    if (delete_pkg_via_promoter(rec.titleId)) sceIoRemove(fullPath);
                    else {
                        sceClibSnprintf(rec.status, sizeof(rec.status), "failed");
                        sceClibSnprintf(rec.statusText, sizeof(rec.statusText), "No se pudo desinstalar");
                        write_queue_record_atomic(fullPath, &rec);
                    }
                    continue;
                }
                if (strcmp(rec.kind, "install_notice") == 0) {
                    if (send_native_game_notification(rec.titleId, rec.title, rec.statusText,
                                                      is_bubble_installed(rec.titleId))) sceIoRemove(fullPath);
                    continue;
                }
                if (strcmp(rec.status, "completed") == 0) {
                    notify_completed_native_update(fullPath, &rec);
                    continue;
                }
                if (strcmp(rec.status, "failed") == 0) continue;

                const int isCachedPkg = strcmp(rec.kind, "auto_pkg") == 0;
                if (strcmp(rec.kind, "auto_vpk") == 0 || strcmp(rec.kind, "auto_data_zip") == 0 ||
                    (isCachedPkg && strcmp(rec.status, "installing") != 0)) {
                    if (gProxyAlive) auto_download_step(fullPath, &rec);
                    continue;
                }

                /* 1) Check if ExportFile hook already handed off ux0:data/PSVitaHub/ready/<taskId>.bin */
                char readyPayload[256];
                sceClibSnprintf(readyPayload, sizeof(readyPayload), "%s/%s.bin", READY_DIR, rec.taskId);
                if (path_exists(readyPayload)) {
                    log_debug("DAEMON", "Ready payload detected for '%s' ('%s') -> finalizing",
                              rec.taskId, readyPayload);
                    finalize_completed_record(fullPath, &rec, readyPayload);
                    continue;
                }

                if (rec.bgdlFolder[0] == '\0' && rec.bgdlId > 0) {
                    sceClibSnprintf(rec.bgdlFolder, sizeof(rec.bgdlFolder), "%08x", (unsigned)rec.bgdlId);
                }
                if (rec.bgdlFolder[0] == '\0') continue;

                uint64_t dlB = 0, totB = 0;
                uint32_t pdbStatus = 0;
                int hasPdb = read_pdb_progress(rec.bgdlFolder, &dlB, &totB, &pdbStatus);
                if (heartbeatTick % 3 == 1) {
                    log_debug("DAEMON", "Watch task='%s' kind='%s' folder='%s' status='%s' hasPdb=%d pdbSt=%u dl=%llu tot=%llu pct=%d",
                              rec.taskId, rec.kind, rec.bgdlFolder, rec.status, hasPdb,
                              (unsigned)pdbStatus, (unsigned long long)dlB, (unsigned long long)totB, rec.progressPct);
                }
                if (hasPdb) {
                    if (rec.totalBytes > 0 && totB > 0 && totB != rec.totalBytes) continue;
                    uint64_t effectiveTot = (rec.totalBytes > 0) ? rec.totalBytes : totB;
                    if (effectiveTot > 0 && dlB > rec.downloadedBytes) {
                        rec.downloadedBytes = dlB;
                        rec.totalBytes = effectiveTot;
                        uint64_t pct = (dlB * 100ULL) / effectiveTot;
                        rec.progressPct = (int)(pct > 100ULL ? 100ULL : pct);
                        write_queue_record_atomic(fullPath, &rec);
                    }
                    if (isCachedPkg) {
                        if (pdbStatus == 3) finalize_completed_record(fullPath, &rec, "");
                        continue;
                    }
                    if ((pdbStatus == 3 || rec.progressPct >= 100) && rec.totalBytes > 0) {
                        char payload[256];
                        if (find_bgdl_payload(rec.bgdlFolder, payload, sizeof(payload)) &&
                            (strcmp(rec.kind, "pkg") == 0 ||
                             (strcmp(rec.kind, "rom") == 0 && pdbStatus == 3) ||
                             can_open_zip(payload))) {
                            audit_log("Task '%s' completed in bgdl! payload='%s' -> finalizing",
                                      rec.taskId, payload);
                            finalize_completed_record(fullPath, &rec, payload);
                        }
                    }
                } else if (rec.progressPct >= 100 && strcmp(rec.kind, "pkg") == 0) {
                    finalize_completed_record(fullPath, &rec, "");
                }
            }
            sceIoDclose(dfd);
        }

        /* Poll every 3 seconds */
        for (int i = 0; i < 30 && gRunning; ++i) {
            sceKernelDelayThread(100 * 1000);
        }
    }
    return 0;
}

int _start(SceSize argc, const void* args) __attribute__((weak, alias("module_start")));

int module_start(SceSize argc, const void* args) {
    (void)argc;
    (void)args;
    if (gRunning) return SCE_KERNEL_START_SUCCESS;
    gRunning = 1;

    /* Spawn ONE low-priority 32 KB stack thread and return immediately to SceShell */
    gWatcherThread = sceKernelCreateThread(
        "VitaHubDaemon",
        watcher_thread_entry,
        0x10000100,
        0x8000, /* 32 KB stack for minizip + ScePromoterUtil */
        0,
        0,
        NULL
    );
    if (gWatcherThread >= 0) {
        sceKernelStartThread(gWatcherThread, 0, NULL);
    }
    return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize argc, const void* args) {
    (void)argc;
    (void)args;
    gRunning = 0;
    gProxyAlive = 0;
    if (gProxyListenSock >= 0) {
        sceNetSocketClose(gProxyListenSock);
        gProxyListenSock = -1;
    }
    if (gExportHookUid >= 0) {
        taiHookRelease(gExportHookUid, gExportFileRef);
        gExportHookUid = -1;
    }
    if (gLsdbSendHookUid >= 0) {
        taiHookRelease(gLsdbSendHookUid, gLsdbSendHookRef);
        gLsdbSendHookUid = -1;
    }
    if (gLaunchByUriHookUid >= 0) {
        taiHookRelease(gLaunchByUriHookUid, gLaunchByUriRef);
        gLaunchByUriHookUid = -1;
    }
    if (gLaunchByName2HookUid >= 0) {
        taiHookRelease(gLaunchByName2HookUid, gLaunchByName2Ref);
        gLaunchByName2HookUid = -1;
    }
    if (gLaunchByNameHookUid >= 0) {
        taiHookRelease(gLaunchByNameHookUid, gLaunchByNameRef);
        gLaunchByNameHookUid = -1;
    }
    if (gProxyThread >= 0) {
        SceUInt timeout = 1500000;
        sceKernelWaitThreadEnd(gProxyThread, NULL, &timeout);
        sceKernelDeleteThread(gProxyThread);
        gProxyThread = -1;
    }
    if (gWatcherThread >= 0) {
        SceUInt timeout = 1500000;
        sceKernelWaitThreadEnd(gWatcherThread, NULL, &timeout);
        sceKernelDeleteThread(gWatcherThread);
        gWatcherThread = -1;
    }
    return SCE_KERNEL_STOP_SUCCESS;
}
