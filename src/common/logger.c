#include "common/logger.hpp"

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/threadmgr/lw_mutex.h>

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static volatile int gLogMutexState = 0; /* 0=uninit, 1=initing, 2=ready */
static SceKernelLwMutexWork gLogMutex;
static volatile int gLogDirCreated = 0;

static void ensure_log_mutex(void) {
    if (gLogMutexState == 2) return;
    if (__sync_bool_compare_and_swap(&gLogMutexState, 0, 1)) {
        sceKernelCreateLwMutex(&gLogMutex, "VitaHubLogMtx", 0, 0, NULL);
        __sync_synchronize();
        gLogMutexState = 2;
    } else {
        while (gLogMutexState != 2) {
            sceKernelDelayThread(1000);
        }
    }
}

void log_debug(const char* tag, const char* fmt, ...) {
    char msg[512];
    char line[600];
    va_list ap;

    if (!tag) tag = "LOG";
    if (!fmt) fmt = "";

    va_start(ap, fmt);
    sceClibVsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    unsigned long long ms = (unsigned long long)(sceKernelGetProcessTimeWide() / 1000ULL);
    int len = sceClibSnprintf(line, sizeof(line), "[%10llu ms] [%s] %s\n", ms, tag, msg);
    if (len <= 0) return;
    if ((size_t)len >= sizeof(line)) len = (int)(sizeof(line) - 1);

    ensure_log_mutex();
    sceKernelLockLwMutex(&gLogMutex, 1, NULL);

    if (!gLogDirCreated) {
        sceIoMkdir("ux0:data", 0777);
        sceIoMkdir("ux0:data/PSVitaHub", 0777);
        gLogDirCreated = 1;
    }

    FILE* fp = fopen(PSVITAHUB_DEBUG_LOG_PATH, "a");
    if (fp) {
        fwrite(line, 1, (size_t)len, fp);
        fflush(fp);
        fclose(fp);
    } else {
        /* Fallback directly via SceIofilemgr if stdio is unavailable */
        SceUID fd = sceIoOpen(PSVITAHUB_DEBUG_LOG_PATH,
                              SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
        if (fd >= 0) {
            sceIoWrite(fd, line, (SceSize)len);
            sceIoClose(fd);
        }
    }

    sceKernelUnlockLwMutex(&gLogMutex, 1);
}
