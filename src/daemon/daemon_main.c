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
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/net/net.h>
#include <psp2/promoterutil.h>
#include <psp2/sysmodule.h>
#include <taihen.h>
#include <zlib.h>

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
static SceKernelLwMutexWork gAuditMtx;
static int gAuditMtxReady = 0;
static void* gDaemonNetMem = NULL;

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
        if (*p == '\\' && p[1]) ++p;
        out[w++] = *p++;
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

static void write_queue_record_atomic(const char* finalPath, const DaemonRecord* rec) {
    char tmpPath[320];
    sceClibSnprintf(tmpPath, sizeof(tmpPath), "%s.tmp", finalPath);
    int len = sceClibSnprintf(
        gOutJsonBuf, sizeof(gOutJsonBuf),
        "{\n"
        "  \"task_id\": \"%s\",\n"
        "  \"game_id\": \"%s\",\n"
        "  \"title\": \"%s\",\n"
        "  \"title_id\": \"%s\",\n"
        "  \"content_id\": \"%s\",\n"
        "  \"platform\": \"%s\",\n"
        "  \"kind\": \"%s\",\n"
        "  \"url\": \"%s\",\n"
        "  \"extract_path\": \"%s\",\n"
        "  \"zrif\": \"%s\",\n"
        "  \"bgdl_folder\": \"%s\",\n"
        "  \"status\": \"%s\",\n"
        "  \"status_text\": \"%s\",\n"
        "  \"bgdl_id\": %u,\n"
        "  \"downloaded_bytes\": %llu,\n"
        "  \"total_bytes\": %llu,\n"
        "  \"speed_bps\": %u,\n"
        "  \"progress_pct\": %d\n"
        "}\n",
        rec->taskId, rec->gameId, rec->title, rec->titleId, rec->contentId,
        rec->platform, rec->kind, rec->url, rec->extractPath, rec->zrif,
        rec->bgdlFolder, rec->status, rec->statusText,
        (unsigned)rec->bgdlId,
        (unsigned long long)rec->downloadedBytes,
        (unsigned long long)rec->totalBytes,
        (unsigned)rec->speedBps,
        rec->progressPct
    );
    if (len <= 0 || (size_t)len >= sizeof(gOutJsonBuf)) return;
    if (write_file_bytes(tmpPath, (const uint8_t*)gOutJsonBuf, (size_t)len)) {
        sceIoRemove(finalPath);
        sceIoRename(tmpPath, finalPath);
    }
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

static int write_nonpdrm_license(const DaemonRecord* rec) {
    if (strlen(rec->titleId) < 9 || rec->zrif[0] == '\0') return 0;
    uint8_t raw[1024], inflated[1024];
    uint32_t rawLen = b64_decode(rec->zrif, raw, sizeof(raw));
    if (rawLen < 6) return 0;

    z_stream strm;
    sceClibMemset(&strm, 0, sizeof(strm));
    if (inflateInit(&strm) != Z_OK) return 0;
    strm.next_in = raw;
    strm.avail_in = rawLen;
    strm.next_out = inflated;
    strm.avail_out = sizeof(inflated);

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

    char tid[10], dest[160];
    sceClibMemcpy(tid, rec->titleId, 9);
    tid[9] = '\0';
    sceClibSnprintf(dest, sizeof(dest), "ux0:nonpdrm/license/app/%s/%s", tid, NONPDRM_RIF_NAME);
    return write_file_bytes(dest, inflated, produced);
}

static int extract_zip_minizip(const char* zipPath, const char* destDir) {
    unzFile uf = unzOpen(zipPath);
    if (!uf) return 0;
    make_dirs(destDir);
    size_t dlen = strlen(destDir);
    int needSlash = (dlen > 0 && destDir[dlen - 1] != '/' && destDir[dlen - 1] != ':');

    int extracted = 0;
    if (unzGoToFirstFile(uf) == UNZ_OK) {
        do {
            char nameBuf[256];
            unz_file_info fi;
            if (unzGetCurrentFileInfo(uf, &fi, nameBuf, sizeof(nameBuf) - 1, NULL, 0, NULL, 0) != UNZ_OK) break;
            nameBuf[sizeof(nameBuf) - 1] = '\0';
            if (strstr(nameBuf, "..") != NULL || nameBuf[0] == '/') continue;

            char full[384];
            sceClibSnprintf(full, sizeof(full), needSlash ? "%s/%s" : "%s%s", destDir, nameBuf);
            size_t flen = strlen(full);
            if (flen > 0 && full[flen - 1] == '/') {
                make_dirs(full);
            } else {
                const char* slash = strrchr(full, '/');
                if (slash) {
                    char parent[384];
                    size_t plen = (size_t)(slash - full);
                    if (plen < sizeof(parent)) {
                        sceClibMemcpy(parent, full, plen);
                        parent[plen] = '\0';
                        make_dirs(parent);
                    }
                }
                if (unzOpenCurrentFile(uf) == UNZ_OK) {
                    SceUID fd = sceIoOpen(full, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
                    if (fd >= 0) {
                        int n;
                        while ((n = unzReadCurrentFile(uf, gIoBuf, sizeof(gIoBuf))) > 0) {
                            sceIoWrite(fd, gIoBuf, (SceSize)n);
                        }
                        sceIoClose(fd);
                    }
                    unzCloseCurrentFile(uf);
                }
            }
            ++extracted;
        } while (unzGoToNextFile(uf) == UNZ_OK);
    }
    unzClose(uf);
    return extracted > 0;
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
            ok = (!path_exists(stageDir) || opRes == 0);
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

    uint64_t expectedSz = 0;
    uint64_t totalSz = 0;
    uint64_t actualDl = 0;
    uint32_t status = 0;
    size_t pos = 4;
    while (pos + 12 <= (size_t)n) {
        uint32_t key = rd_le32(&gIoBuf[pos]);
        uint32_t sz = rd_le32(&gIoBuf[pos + 4]);
        uint32_t cap = rd_le32(&gIoBuf[pos + 8]);
        pos += 12;
        if (cap > (size_t)n - pos || sz > cap) break;
        if (key == 0x68 && sz >= 4) status = rd_le32(&gIoBuf[pos]);
        else if (key == 0xCA && sz >= 8) sceClibMemcpy(&expectedSz, &gIoBuf[pos], 8);
        else if (key == 0xCE && sz >= 8) sceClibMemcpy(&totalSz, &gIoBuf[pos], 8);
        else if (key == 0xD0 && sz >= 8) sceClibMemcpy(&actualDl, &gIoBuf[pos], 8);
        pos += cap;
    }
    *outTot = (totalSz > 0) ? totalSz : expectedSz;
    *outDl = (status == 3 && *outTot > 0) ? *outTot : actualDl;
    if (outStatus) *outStatus = status;
    return 1;
}

static int file_has_zip_eocd(const char* path) {
    SceIoStat st;
    if (sceIoGetstat(path, &st) < 0 || st.st_size < 22) return 0;
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return 0;
    SceOff tailLen = (st.st_size > 4096) ? 4096 : st.st_size;
    sceIoLseek(fd, st.st_size - tailLen, SCE_SEEK_SET);
    uint8_t tail[4096];
    int n = sceIoRead(fd, tail, (SceSize)tailLen);
    sceIoClose(fd);
    if (n < 22) return 0;
    for (int i = n - 22; i >= 0; --i) {
        if (tail[i] == 0x50 && tail[i + 1] == 0x4B && tail[i + 2] == 0x05 && tail[i + 3] == 0x06) {
            return 1;
        }
    }
    return 0;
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
            strcmp(ent.d_name, "ICON0.PNG") == 0 || strcmp(ent.d_name, "param.sfo") == 0) continue;
        if (ent.d_stat.st_size > bestSz) {
            bestSz = ent.d_stat.st_size;
            sceClibSnprintf(outPath, outCap, "%s/%s", dir, ent.d_name);
        }
    }
    sceIoDclose(dfd);
    return outPath[0] != '\0';
}

static void finalize_completed_record(const char* recPath, DaemonRecord* rec, const char* payloadPath) {
    if (strcmp(rec->kind, "pkg") == 0) {
        write_nonpdrm_license(rec);
        sceClibSnprintf(rec->status, sizeof(rec->status), "completed");
        rec->progressPct = 100;
        sceClibSnprintf(rec->statusText, sizeof(rec->statusText), "Listo en LiveArea (licencia NoNpDrm)");
        write_queue_record_atomic(recPath, rec);
        return;
    }

    if (strcmp(rec->kind, "data_zip") == 0) {
        const char* dest = rec->extractPath[0] ? rec->extractPath : "ux0:data/";
        sceClibSnprintf(rec->status, sizeof(rec->status), "extracting");
        sceClibSnprintf(rec->statusText, sizeof(rec->statusText), "Extrayendo Data Files...");
        write_queue_record_atomic(recPath, rec);

        if (payloadPath[0] && extract_zip_minizip(payloadPath, dest)) {
            sceIoRemove(payloadPath);
            sceClibSnprintf(rec->status, sizeof(rec->status), "completed");
            rec->progressPct = 100;
            sceClibSnprintf(rec->statusText, sizeof(rec->statusText), "Data Files extraidos");
        } else {
            sceClibSnprintf(rec->status, sizeof(rec->status), "failed");
            sceClibSnprintf(rec->statusText, sizeof(rec->statusText), "Error extrayendo Data Files");
        }
        write_queue_record_atomic(recPath, rec);
        return;
    }

    if (strcmp(rec->kind, "vpk") == 0) {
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

        sceClibSnprintf(rec->status, sizeof(rec->status), "installing");
        sceClibSnprintf(rec->statusText, sizeof(rec->statusText), "Instalando burbuja en LiveArea...");
        write_queue_record_atomic(recPath, rec);

        if (promote_vpk_dir(VPK_STAGE_DIR)) {
            sceIoRemove(payloadPath);
            remove_tree_depth(VPK_STAGE_DIR, 0);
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
    char buf[128];
    int n = sceClibSnprintf(buf, sizeof(buf), "alive=1\nproxy=%d\ntick=%u\n",
                            gProxyAlive ? 1 : 0, (unsigned)tick);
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
        const char* pong =
            "HTTP/1.1 200 OK\r\n"
            "X-PSVitaHub-Daemon: 1\r\n"
            "Content-Type: text/plain\r\n"
            "Content-Length: 2\r\n"
            "Connection: close\r\n\r\nOK";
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

    uint64_t totalLen = rec.totalBytes;
    if (totalLen == 0) {
        totalLen = daemon_http_probe_length(rec.url);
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

    uint64_t streamed = 0;
    uint64_t nextLogMark = 1024ULL * 1024ULL;
    int sendErr = 0;
    int readErr = 0;
    if (daemon_send_all(clientSock, hdr, strlen(hdr), &sendErr)) {
        uint8_t* ioBuf = (uint8_t*)malloc(16384);
        if (!ioBuf) {
            readErr = -99;
        } else {
            while (gRunning) {
                int r = daemon_http_read(upStream, ioBuf, 16384);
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
            free(ioBuf);
        }
    }

    audit_log("PROXY BearSSL GET finished id='%s' http=%d streamed=%llu/%llu readErr=%d sendErr=%d",
              taskId, statusCode, (unsigned long long)streamed, (unsigned long long)totalLen,
              readErr, sendErr);

    if (readErr == 0 && sendErr == 0 && totalLen > 0 && (rangeStart + streamed) >= totalLen && !hasRangeEnd) {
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
                0x10000100,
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
 * reaches 100% in ux0:bgdl/t/%08x/. Because the payload is ZIP/VPK (not JPEG), SceShell
 * returns 0x80101A09; we atomically move the file to ux0:data/PSVitaHub/ready/<taskId>.bin
 * and return 0 so LiveArea shows a clean completed notification with zero error!
 */
static int ExportFilePatched(uint32_t* data) {
    int res = TAI_CONTINUE(int, gExportFileRef, data);
    if (res == (int)0x80101A09 && data && data[0]) {
        uint32_t num = *(uint32_t*)data[0];
        char pdbPath[128];
        sceClibSnprintf(pdbPath, sizeof(pdbPath), "ux0:bgdl/t/%08x/d0.pdb", (unsigned)num);

        SceUID fd = sceIoOpen(pdbPath, SCE_O_RDONLY, 0);
        if (fd >= 0) {
            uint16_t urlLen = 0;
            char fileName[128];
            sceClibMemset(fileName, 0, sizeof(fileName));
            sceIoPread(fd, &urlLen, sizeof(uint16_t), 0xD6);
            sceIoPread(fd, fileName, sizeof(fileName) - 1, 0xF7 + urlLen);
            sceIoClose(fd);

            char taskId[64];
            sceClibMemset(taskId, 0, sizeof(taskId));
            size_t flen = strlen(fileName);
            const char* dot = strrchr(fileName, '.');
            size_t copyLen = (dot && dot > fileName) ? (size_t)(dot - fileName) : flen;
            if (copyLen >= sizeof(taskId)) copyLen = sizeof(taskId) - 1;
            sceClibMemcpy(taskId, fileName, copyLen);

            char qPath[160];
            sceClibSnprintf(qPath, sizeof(qPath), "%s/%s.json", QUEUE_DIR, taskId);
            if (taskId[0] != '\0' && path_exists(qPath)) {
                char bgdlFile[256], readyFile[256];
                sceClibSnprintf(bgdlFile, sizeof(bgdlFile), "ux0:bgdl/t/%08x/%s", (unsigned)num, fileName);
                sceClibSnprintf(readyFile, sizeof(readyFile), "%s/%s.bin", READY_DIR, taskId);
                make_dirs(READY_DIR);
                sceIoRemove(readyFile);
                int rMove = sceIoRename(bgdlFile, readyFile);
                audit_log("ExportFile intercepted '%s' (bgdl=%08x) -> '%s' ret=0x%08X",
                          bgdlFile, (unsigned)num, readyFile, (unsigned)rMove);
                log_debug("DAEMON", "ExportFile intercepted '%s' (bgdl=%08x) -> '%s' ret=0x%08X",
                          bgdlFile, (unsigned)num, readyFile, (unsigned)rMove);
                if (rMove >= 0) {
                    return 0;
                }
            }
        }
    }
    return res;
}

static void install_export_hook_delayed(void) {
    if (gExportHookUid >= 0) return;
    tai_module_info_t info;
    sceClibMemset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if (taiGetModuleInfo("SceShell", &info) < 0) return;

    uint32_t offset = 0;
    switch (info.module_nid) {
        case 0x0552F692: /* 3.60 retail */
            offset = 0x1163F6;
            break;
        case 0x6CB01295: /* 3.60 PDEL */
            offset = 0x111D5A;
            break;
        case 0xEAB89D5C: /* 3.60 PTEL */
            offset = 0x112756;
            break;
        case 0x5549BF1F: /* 3.65 retail */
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

static int watcher_thread_entry(SceSize args, void* argp) {
    (void)args;
    (void)argp;

    /* Wait 15 full seconds for SceShell, SD2Vita (ux0:), Wi-Fi, and LiveArea to boot cleanly */
    for (int i = 0; i < 150 && gRunning; ++i) {
        sceKernelDelayThread(100 * 1000);
    }

    audit_log("psvitahub_daemon ACTIVE in host PID=0x%08X (SceShell)", (unsigned)sceKernelGetProcessId());
    install_export_hook_delayed();

    /* Start permanent 127.0.0.1:19850 HTTP/HTTPS Range proxy inside SceShell (16 KB listener stack) */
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
                if (nlen < 6 || strcmp(ent.d_name + nlen - 5, ".json") != 0) continue;

                char fullPath[256];
                sceClibSnprintf(fullPath, sizeof(fullPath), "%s/%s", QUEUE_DIR, ent.d_name);

                DaemonRecord rec;
                if (!read_queue_record(fullPath, &rec)) continue;
                if (strcmp(rec.status, "completed") == 0 || strcmp(rec.status, "failed") == 0) continue;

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
                    uint64_t effectiveTot = (totB > 0) ? totB : rec.totalBytes;
                    if (effectiveTot > 0 && dlB > rec.downloadedBytes) {
                        rec.downloadedBytes = dlB;
                        rec.totalBytes = effectiveTot;
                        uint64_t pct = (dlB * 100ULL) / effectiveTot;
                        rec.progressPct = (int)(pct > 100ULL ? 100ULL : pct);
                        write_queue_record_atomic(fullPath, &rec);
                    }
                    if ((pdbStatus == 3 || rec.progressPct >= 100) && rec.totalBytes > 0) {
                        char payload[256];
                        if (find_bgdl_payload(rec.bgdlFolder, payload, sizeof(payload)) &&
                            (strcmp(rec.kind, "pkg") == 0 || file_has_zip_eocd(payload))) {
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
