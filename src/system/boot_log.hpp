#pragma once

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace ps5 {

class BootLog {
public:
    static constexpr const char* kLogDir = "ux0:data/PSVitaHub";
    static constexpr const char* kLogPath = "ux0:data/PSVitaHub/boot.log";

    static void reset() {
        sceIoMkdir("ux0:data", 0777);
        sceIoMkdir(kLogDir, 0777);
        SceUID fd = sceIoOpen(kLogPath, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
        if (fd >= 0) {
            const char* hdr = "=== PS Vita Hub (PSVITAHUB) Boot Log ===\n";
            sceIoWrite(fd, hdr, static_cast<SceSize>(std::strlen(hdr)));
            sceIoClose(fd);
            sceIoSync("ux0:", 0);
        }
    }

    static void logf(const char* fmt, ...) {
        char msg[512];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);

        char line[600];
        const unsigned long long ms = static_cast<unsigned long long>(sceKernelGetProcessTimeWide() / 1000ULL);
        sceClibSnprintf(line, sizeof(line), "[%6llu ms] %s\n", ms, msg);

        sceClibPrintf("[PSVitaHub] %s\n", msg);

        SceUID fd = sceIoOpen(kLogPath, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
        if (fd >= 0) {
            sceIoWrite(fd, line, static_cast<SceSize>(std::strlen(line)));
            sceIoClose(fd);
            sceIoSync("ux0:", 0);
        }
    }
};

} // namespace ps5
