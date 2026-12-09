#pragma once

#include "common/vita_file_replace.hpp"

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

namespace ps5 {
namespace queue {

constexpr const char* kQueueDir = "ux0:data/PSVitaHub/queue";
constexpr const char* kReadyDir = "ux0:data/PSVitaHub/ready";
constexpr const char* kDaemonHeartbeatPath = "ux0:data/PSVitaHub/daemon_alive.txt";
constexpr const char* kDaemonProxyHost = "127.0.0.1";
constexpr uint16_t kDaemonProxyPort = 19850;

// Task payload kinds handled by psvitahub_daemon.suprx and eboot.bin
constexpr const char* kKindPkg = "pkg";
constexpr const char* kKindVpk = "vpk";
constexpr const char* kKindInstallNotice = "install_notice";
constexpr const char* kKindDataZip = "data_zip";
constexpr const char* kKindRom = "rom";
constexpr const char* kKindAutoVpk = "auto_vpk";
constexpr const char* kKindAutoData = "auto_data_zip";
constexpr const char* kKindAutoPkg = "auto_pkg";

inline bool isAutoDownload(const std::string& kind) {
    return kind == kKindAutoVpk || kind == kKindAutoData || kind == kKindAutoPkg;
}

struct QueueRecord {
    std::string taskId;       // Unique filesystem-safe identifier
    std::string gameId;       // Catalog item id
    std::string title;        // Display title
    std::string titleId;      // 9-char Title ID (e.g., PCSF00024)
    std::string contentId;    // Full PSN content ID (for zRIF/RIF)
    std::string platformTag;  // PS VITA / PORT / HOMEBREW / PSP / PS1
    std::string kind;         // "pkg" | "vpk" | "data_zip"
    std::string url;          // Real upstream HTTPS/HTTP URL (GitHub/Archive.org/CDN)
    std::string extractPath;  // Exact ux0:data/<folder>/ for Data Files
    std::string zrif;         // Optional zRIF string for PKG work.bin generation
    std::string bgdlFolder;   // Hex folder name inside ux0:bgdl/t/<folder>/ (e.g. "00000001")
    uint32_t bgdlId = 0;      // Native SceDownload task id
    std::string status;       // "queued" | "downloading" | "extracting" | "installing" | "completed" | "failed"
    std::string previousVersion;  // Installed APP_VER before an update
    std::string statusText;   // Human-readable Spanish status string for UI
    uint64_t downloadedBytes = 0;
    uint64_t totalBytes = 0;
    uint32_t speedBps = 0;
    int progressPct = 0;
};

inline void ensureQueueDir() {
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/PSVitaHub", 0777);
    sceIoMkdir(kQueueDir, 0777);
}

inline std::string sanitizeId(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
    }
    if (out.empty()) out = "task";
    if (out.size() > 48) out.resize(48);
    return out;
}

inline std::string recordPath(const std::string& taskId) {
    return std::string(kQueueDir) + "/" + sanitizeId(taskId) + ".json";
}

inline std::string localProxyUrl(const std::string& taskId, const std::string& ext = "pkg") {
    const char* safeExt = (!ext.empty()) ? ext.c_str() : "pkg";
    char buf[192];
    sceClibSnprintf(buf, sizeof(buf), "http://%s:%u/dl/%s.%s",
                    kDaemonProxyHost, static_cast<unsigned>(kDaemonProxyPort),
                    sanitizeId(taskId).c_str(), safeExt);
    return buf;
}

inline std::string jsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '\"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c >= 0x20) out.push_back(static_cast<char>(c));
                break;
        }
    }
    return out;
}

inline bool extractJsonString(const std::string& json, const char* key, std::string& out) {
    out.clear();
    std::string needle = std::string("\"") + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
    if (pos >= json.size() || json[pos] != '\"') return false;
    ++pos;
    while (pos < json.size()) {
        char c = json[pos++];
        if (c == '\\' && pos < json.size()) {
            char esc = json[pos++];
            if (esc == 'n') out.push_back('\n');
            else if (esc == 'r') out.push_back('\r');
            else if (esc == 't') out.push_back('\t');
            else out.push_back(esc);
        } else if (c == '\"') {
            return true;
        } else {
            out.push_back(c);
        }
    }
    return false;
}

inline bool extractJsonU64(const std::string& json, const char* key, uint64_t& out) {
    std::string needle = std::string("\"") + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
    if (pos >= json.size() || (json[pos] < '0' || json[pos] > '9')) return false;
    out = std::strtoull(json.c_str() + pos, nullptr, 10);
    return true;
}

inline bool readRecordFile(const std::string& path, QueueRecord& out) {
    SceUID fd = sceIoOpen(path.c_str(), SCE_O_RDONLY, 0);
    if (fd < 0) return false;
    SceIoStat st{};
    if (sceIoGetstat(path.c_str(), &st) < 0 || st.st_size <= 2 || st.st_size > 32 * 1024) {
        sceIoClose(fd);
        return false;
    }
    std::string raw(static_cast<size_t>(st.st_size), '\0');
    int n = sceIoRead(fd, &raw[0], static_cast<SceSize>(raw.size()));
    sceIoClose(fd);
    if (n <= 0) return false;
    raw.resize(static_cast<size_t>(n));

    out = QueueRecord{};
    extractJsonString(raw, "task_id", out.taskId);
    extractJsonString(raw, "game_id", out.gameId);
    extractJsonString(raw, "title", out.title);
    extractJsonString(raw, "title_id", out.titleId);
    extractJsonString(raw, "content_id", out.contentId);
    extractJsonString(raw, "platform", out.platformTag);
    if (!extractJsonString(raw, "kind", out.kind)) {
        extractJsonString(raw, "type", out.kind);
    }
    extractJsonString(raw, "url", out.url);
    extractJsonString(raw, "extract_path", out.extractPath);
    extractJsonString(raw, "zrif", out.zrif);
    extractJsonString(raw, "bgdl_folder", out.bgdlFolder);
    extractJsonString(raw, "status", out.status);
    extractJsonString(raw, "previous_version", out.previousVersion);
    extractJsonString(raw, "status_text", out.statusText);

    uint64_t tmp = 0;
    if (extractJsonU64(raw, "bgdl_id", tmp)) out.bgdlId = static_cast<uint32_t>(tmp);
    if (extractJsonU64(raw, "downloaded_bytes", tmp)) out.downloadedBytes = tmp;
    if (extractJsonU64(raw, "total_bytes", tmp)) out.totalBytes = tmp;
    if (extractJsonU64(raw, "speed_bps", tmp)) out.speedBps = static_cast<uint32_t>(tmp);
    if (extractJsonU64(raw, "progress_pct", tmp)) out.progressPct = static_cast<int>(tmp);

    return !out.taskId.empty();
}

// Atomic write: write to <id>.json.tmp, verify length, then rename to <id>.json
inline bool writeRecordAtomic(const QueueRecord& rec) {
    ensureQueueDir();
    const std::string finalPath = recordPath(rec.taskId);
    const std::string tmpPath = finalPath + ".app.tmp";

    char numBuf[256];
    sceClibSnprintf(
        numBuf, sizeof(numBuf),
        "  \"bgdl_id\": %u,\n"
        "  \"downloaded_bytes\": %llu,\n"
        "  \"total_bytes\": %llu,\n"
        "  \"speed_bps\": %u,\n"
        "  \"progress_pct\": %d\n",
        static_cast<unsigned>(rec.bgdlId),
        static_cast<unsigned long long>(rec.downloadedBytes),
        static_cast<unsigned long long>(rec.totalBytes),
        static_cast<unsigned>(rec.speedBps),
        rec.progressPct
    );

    std::string payload;
    payload.reserve(1024);
    payload += "{\n";
    payload += "  \"task_id\": \"" + jsonEscape(rec.taskId) + "\",\n";
    payload += "  \"game_id\": \"" + jsonEscape(rec.gameId) + "\",\n";
    payload += "  \"title\": \"" + jsonEscape(rec.title) + "\",\n";
    payload += "  \"title_id\": \"" + jsonEscape(rec.titleId) + "\",\n";
    payload += "  \"content_id\": \"" + jsonEscape(rec.contentId) + "\",\n";
    payload += "  \"platform\": \"" + jsonEscape(rec.platformTag) + "\",\n";
    payload += "  \"type\": \"" + jsonEscape(rec.kind) + "\",\n";
    payload += "  \"kind\": \"" + jsonEscape(rec.kind) + "\",\n";
    payload += "  \"url\": \"" + jsonEscape(rec.url) + "\",\n";
    payload += "  \"extract_path\": \"" + jsonEscape(rec.extractPath) + "\",\n";
    payload += "  \"zrif\": \"" + jsonEscape(rec.zrif) + "\",\n";
    payload += "  \"bgdl_folder\": \"" + jsonEscape(rec.bgdlFolder) + "\",\n";
    payload += "  \"status\": \"" + jsonEscape(rec.status) + "\",\n";
    payload += "  \"previous_version\": \"" + jsonEscape(rec.previousVersion) + "\",\n";
    payload += "  \"status_text\": \"" + jsonEscape(rec.statusText) + "\",\n";
    payload += numBuf;
    payload += "}\n";

    SceUID fd = sceIoOpen(tmpPath.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) return false;
    int wr = sceIoWrite(fd, payload.data(), static_cast<SceSize>(payload.size()));
    sceIoClose(fd);
    if (wr != static_cast<int>(payload.size())) {
        sceIoRemove(tmpPath.c_str());
        return false;
    }

    if (!replaceVitaFile(tmpPath, finalPath)) {
        sceIoRemove(tmpPath.c_str());
        return false;
    }
    return true;
}

} // namespace queue
} // namespace ps5
