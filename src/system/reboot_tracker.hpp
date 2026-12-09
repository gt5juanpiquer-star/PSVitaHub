#pragma once

#include "common/vita_file_replace.hpp"
#include "common/version.hpp"
#include "system/queue_protocol.hpp"

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/rtc.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace ps5 {

struct RebootStatus {
    bool rebootRequired = false;
    bool daemonOutdated = false;
    int runningDaemonVer = 0;
    int expectedDaemonVer = DAEMON_VERSION_INT;
    std::vector<std::string> pendingModules;

    std::string modulesCsv() const {
        std::string out;
        for (size_t i = 0; i < pendingModules.size(); ++i) {
            if (i > 0) out += ", ";
            out += pendingModules[i];
        }
        return out;
    }
};

class RebootTracker {
public:
    static constexpr const char* kPendingPath = "ux0:data/PSVitaHub/reboot_pending.flag";
    static constexpr const char* kLegacyPendingPath = "ux0:data/PSVitaHub/reboot_pending.txt";
    static constexpr const char* kBundledDaemonPath = "app0:plugins/psvitahub_daemon.suprx";
    static constexpr const char* kInstalledDaemonPath = "ur0:tai/psvitahub_daemon.suprx";

    static bool fileExists(const char* path) {
        SceIoStat st{};
        return sceIoGetstat(path, &st) >= 0 && !SCE_S_ISDIR(st.st_mode);
    }

    static bool readSmallText(const char* path, std::string& out) {
        out.clear();
        SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
        if (fd < 0) return false;
        char buf[2048];
        int n = sceIoRead(fd, buf, sizeof(buf) - 1);
        sceIoClose(fd);
        if (n <= 0) return false;
        buf[n] = '\0';
        out.assign(buf, static_cast<size_t>(n));
        return true;
    }

    static bool writeTextAtomic(const char* path, const std::string& content) {
        sceIoMkdir("ux0:data", 0777);
        sceIoMkdir("ux0:data/PSVitaHub", 0777);
        std::string tmp = std::string(path) + ".tmp";
        SceUID fd = sceIoOpen(tmp.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
        if (fd < 0) return false;
        int w = sceIoWrite(fd, content.data(), static_cast<SceSize>(content.size()));
        sceIoClose(fd);
        if (w != static_cast<int>(content.size())) {
            sceIoRemove(tmp.c_str());
            return false;
        }
        sceIoRemove(path);
        if (sceIoRename(tmp.c_str(), path) < 0) {
            sceIoRemove(tmp.c_str());
            return false;
        }
        return true;
    }

    static std::string extractKv(const std::string& text, const char* key) {
        std::string prefix = std::string(key) + "=";
        size_t pos = 0;
        while (pos < text.size()) {
            size_t nl = text.find('\n', pos);
            std::string ln = (nl == std::string::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
            while (!ln.empty() && (ln.back() == '\r' || ln.back() == ' ')) ln.pop_back();
            if (ln.rfind(prefix, 0) == 0) {
                return ln.substr(prefix.size());
            }
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
        return {};
    }

    static uint64_t computeBootEpochSec() {
        SceDateTime dt{};
        if (sceRtcGetCurrentClockUtc(&dt) < 0) return 0;
        SceRtcTick tick{};
        if (sceRtcGetTick(&dt, &tick) < 0) return 0;
        SceInt64 upUs = sceKernelGetSystemTimeWide();
        if (upUs < 0) upUs = 0;
        uint64_t nowUs = static_cast<uint64_t>(tick.tick);
        uint64_t u = static_cast<uint64_t>(upUs);
        if (nowUs <= u) return 0;
        return (nowUs - u) / 1000000ULL;
    }

    static void readDaemonInfo(int& outVer, uint32_t& outShellPid, bool& outAlive) {
        outVer = 0;
        outShellPid = 0;
        outAlive = false;
        std::string hb;
        if (!readSmallText(queue::kDaemonHeartbeatPath, hb)) return;
        std::string aliveStr = extractKv(hb, "alive");
        outAlive = (aliveStr == "1");
        std::string verStr = extractKv(hb, "daemon_ver");
        if (!verStr.empty()) outVer = std::atoi(verStr.c_str());
        std::string pidStr = extractKv(hb, "shell_pid");
        if (!pidStr.empty()) outShellPid = static_cast<uint32_t>(std::strtoul(pidStr.c_str(), nullptr, 16));
    }

    static void parseCsvModules(const std::string& csv, std::vector<std::string>& out) {
        size_t pos = 0;
        while (pos < csv.size()) {
            size_t comma = csv.find(',', pos);
            std::string item = (comma == std::string::npos) ? csv.substr(pos) : csv.substr(pos, comma - pos);
            while (!item.empty() && item.front() == ' ') item.erase(item.begin());
            while (!item.empty() && (item.back() == ' ' || item.back() == '\r')) item.pop_back();
            if (!item.empty() && std::find(out.begin(), out.end(), item) == out.end()) {
                out.push_back(item);
            }
            if (comma == std::string::npos) break;
            pos = comma + 1;
        }
    }

    static bool hasRebootedSince(uint32_t savedPid, uint64_t savedBootEpoch,
                                 uint32_t curPid, uint64_t curBootEpoch) {
        if (savedPid != 0 && curPid != 0 && savedPid != curPid) {
            return true;
        }
        if (savedBootEpoch > 0 && curBootEpoch > 0) {
            uint64_t diff = (curBootEpoch > savedBootEpoch)
                ? (curBootEpoch - savedBootEpoch)
                : (savedBootEpoch - curBootEpoch);
            if (diff > 15ULL) {
                return true;
            }
        }
        return false;
    }

    // Record that a kernel/shell module (.skprx / .suprx) was installed or updated during this boot session.
    static void markModuleUpdated(const std::string& moduleName) {
        if (moduleName.empty()) return;
        int curVer = 0;
        uint32_t curPid = 0;
        bool alive = false;
        readDaemonInfo(curVer, curPid, alive);
        uint64_t curEpoch = computeBootEpochSec();
        uint64_t curUptimeUs = static_cast<uint64_t>(sceKernelGetSystemTimeWide());

        std::vector<std::string> mods;
        std::string existing;
        if (readSmallText(kPendingPath, existing)) {
            uint32_t savedPid = static_cast<uint32_t>(std::strtoul(extractKv(existing, "shell_pid").c_str(), nullptr, 16));
            uint64_t savedEpoch = std::strtoull(extractKv(existing, "boot_epoch").c_str(), nullptr, 10);
            uint64_t savedUptime = std::strtoull(extractKv(existing, "uptime_us").c_str(), nullptr, 10);
            const bool uptimeReset = (savedUptime > 0 && curUptimeUs < savedUptime);
            if (!uptimeReset && !hasRebootedSince(savedPid, savedEpoch, curPid, curEpoch)) {
                parseCsvModules(extractKv(existing, "modules"), mods);
            }
        }
        if (std::find(mods.begin(), mods.end(), moduleName) == mods.end()) {
            mods.push_back(moduleName);
        }

        std::string csv;
        for (size_t i = 0; i < mods.size(); ++i) {
            if (i > 0) csv.push_back(',');
            csv += mods[i];
        }
        char hdr[192];
        sceClibSnprintf(hdr, sizeof(hdr), "shell_pid=%08X\nboot_epoch=%llu\nuptime_us=%llu\nmodules=",
                        static_cast<unsigned>(curPid),
                        static_cast<unsigned long long>(curEpoch),
                        static_cast<unsigned long long>(curUptimeUs));
        std::string payload = std::string(hdr) + csv + "\n";
        writeTextAtomic(kPendingPath, payload);
    }

    // Called once on app startup to remove legacy/stale reboot flags after a PS Vita reboot.
    static void clearStaleOnBoot() {
        sceIoRemove(kLegacyPendingPath);
        std::string pendingTxt;
        if (!readSmallText(kPendingPath, pendingTxt)) return;
        int curVer = 0;
        uint32_t curPid = 0;
        bool alive = false;
        readDaemonInfo(curVer, curPid, alive);
        uint64_t curEpoch = computeBootEpochSec();
        uint64_t curUptimeUs = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
        uint32_t savedPid = static_cast<uint32_t>(std::strtoul(extractKv(pendingTxt, "shell_pid").c_str(), nullptr, 16));
        uint64_t savedEpoch = std::strtoull(extractKv(pendingTxt, "boot_epoch").c_str(), nullptr, 10);
        uint64_t savedUptime = std::strtoull(extractKv(pendingTxt, "uptime_us").c_str(), nullptr, 10);
        if ((savedUptime > 0 && curUptimeUs < savedUptime) ||
            hasRebootedSince(savedPid, savedEpoch, curPid, curEpoch)) {
            sceIoRemove(kPendingPath);
        }
    }

    // If app0:plugins/psvitahub_daemon.suprx differs from ur0:tai/psvitahub_daemon.suprx, sync it automatically
    // and flag reboot_pending for this boot session.
    static bool syncBundledDaemonIfNewer() {
        SceIoStat srcSt{}, dstSt{};
        if (sceIoGetstat(kBundledDaemonPath, &srcSt) < 0 || srcSt.st_size <= 0) return false;
        if (sceIoGetstat(kInstalledDaemonPath, &dstSt) < 0) {
            const std::string backup = std::string(kInstalledDaemonPath) + ".previous";
            if (sceIoRename(backup.c_str(), kInstalledDaemonPath) < 0 ||
                sceIoGetstat(kInstalledDaemonPath, &dstSt) < 0) return false;
        }

        bool differs = (srcSt.st_size != dstSt.st_size);
        if (!differs) {
            SceUID sfd = sceIoOpen(kBundledDaemonPath, SCE_O_RDONLY, 0);
            SceUID dfd = sceIoOpen(kInstalledDaemonPath, SCE_O_RDONLY, 0);
            if (sfd >= 0 && dfd >= 0) {
                uint8_t b1[4096], b2[4096];
                while (true) {
                    int n1 = sceIoRead(sfd, b1, sizeof(b1));
                    int n2 = sceIoRead(dfd, b2, sizeof(b2));
                    if (n1 != n2) { differs = true; break; }
                    if (n1 <= 0) break;
                    if (std::memcmp(b1, b2, static_cast<size_t>(n1)) != 0) { differs = true; break; }
                }
            }
            if (sfd >= 0) sceIoClose(sfd);
            if (dfd >= 0) sceIoClose(dfd);
        }
        if (!differs) return false;

        // Atomic copy from app0:plugins/psvitahub_daemon.suprx -> ur0:tai/psvitahub_daemon.suprx
        SceUID in = sceIoOpen(kBundledDaemonPath, SCE_O_RDONLY, 0);
        if (in < 0) return false;
        const std::string tmp = std::string(kInstalledDaemonPath) + ".tmp";
        SceUID out = sceIoOpen(tmp.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
        if (out < 0) { sceIoClose(in); return false; }

        uint8_t buf[16 * 1024];
        bool ok = true;
        SceOff total = 0;
        while (true) {
            int n = sceIoRead(in, buf, sizeof(buf));
            if (n < 0) { ok = false; break; }
            if (n == 0) break;
            if (sceIoWrite(out, buf, static_cast<SceSize>(n)) != n) { ok = false; break; }
            total += n;
        }
        sceIoClose(in);
        sceIoClose(out);

        if (!ok || total != srcSt.st_size) {
            sceIoRemove(tmp.c_str());
            return false;
        }
        if (!replaceVitaFile(tmp, kInstalledDaemonPath)) {
            sceIoRemove(tmp.c_str());
            return false;
        }
        sceIoSync("ur0:", 0);
        markModuleUpdated("psvitahub_daemon.suprx");
        return true;
    }

    // Evaluate whether a PS Vita reboot is currently pending.
    // If the console has rebooted at least once since modules were updated, auto-clears reboot_pending.txt
    // and returns rebootRequired = false.
    static RebootStatus evaluate() {
        RebootStatus st;
        int curVer = 0;
        uint32_t curPid = 0;
        bool daemonAlive = false;
        readDaemonInfo(curVer, curPid, daemonAlive);
        st.runningDaemonVer = curVer;
        uint64_t curEpoch = computeBootEpochSec();
        uint64_t curUptimeUs = static_cast<uint64_t>(sceKernelGetSystemTimeWide());

        // Check module-update flag: auto-clears immediately once the PS Vita has rebooted
        // (detected via system uptime reset, boot_epoch change, or SceShell PID change).
        std::string pendingTxt;
        if (readSmallText(kPendingPath, pendingTxt)) {
            uint32_t savedPid = static_cast<uint32_t>(std::strtoul(extractKv(pendingTxt, "shell_pid").c_str(), nullptr, 16));
            uint64_t savedEpoch = std::strtoull(extractKv(pendingTxt, "boot_epoch").c_str(), nullptr, 10);
            uint64_t savedUptime = std::strtoull(extractKv(pendingTxt, "uptime_us").c_str(), nullptr, 10);
            if ((savedUptime > 0 && curUptimeUs < savedUptime) ||
                hasRebootedSince(savedPid, savedEpoch, curPid, curEpoch)) {
                sceIoRemove(kPendingPath);
            } else {
                parseCsvModules(extractKv(pendingTxt, "modules"), st.pendingModules);
                if (!st.pendingModules.empty()) {
                    st.rebootRequired = true;
                }
            }
        }

        return st;
    }
};

} // namespace ps5
