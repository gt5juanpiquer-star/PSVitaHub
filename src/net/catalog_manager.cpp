#include "net/catalog_manager.hpp"
#include "common/logger.hpp"
#include "common/vita_file_replace.hpp"
#include "system/boot_log.hpp"
#include "system/i18n.hpp"

#include <curl/curl.h>
#include <openssl/sha.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>

#include "json.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <exception>
#include <unordered_map>

namespace ps5 {

namespace {

using Json = nlohmann::json;

void ensureDirectories(const std::string& path) {
    std::string cur;
    for (size_t i = 0; i < path.size(); ++i) {
        cur.push_back(path[i]);
        if (path[i] == '/' && cur.size() > 4) {
            sceIoMkdir(cur.c_str(), 0777);
        }
    }
    if (!cur.empty()) sceIoMkdir(cur.c_str(), 0777);
}

bool fileExistsNonEmpty(const std::string& path) {
    SceIoStat st{};
    return sceIoGetstat(path.c_str(), &st) >= 0 && st.st_size > 16;
}

std::string toLowerCopy(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) out.push_back(static_cast<char>(std::tolower(c)));
    return out;
}

struct CurlFileSink {
    SceUID fd = -1;
    bool ok = true;
    SHA256_CTX sha{};
    bool shaInit = false;
};

size_t curlWriteFileCb(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* sink = static_cast<CurlFileSink*>(userdata);
    const size_t total = size * nmemb;
    if (!sink || sink->fd < 0 || total == 0) return 0;
    const int written = sceIoWrite(sink->fd, ptr, static_cast<SceSize>(total));
    if (written != static_cast<int>(total)) {
        sink->ok = false;
        return 0;
    }
    if (sink->shaInit) {
        SHA256_Update(&sink->sha, ptr, total);
    }
    return total;
}

std::string sha256Hex(const uint8_t digest[SHA256_DIGEST_LENGTH]) {
    static const char kHex[] = "0123456789abcdef";
    std::string out(SHA256_DIGEST_LENGTH * 2, '0');
    for (int i = 0; i < SHA256_DIGEST_LENGTH; ++i) {
        out[i * 2 + 0] = kHex[(digest[i] >> 4) & 0x0F];
        out[i * 2 + 1] = kHex[digest[i] & 0x0F];
    }
    return out;
}

std::string computeFileSha256(const std::string& path) {
    SceUID fd = sceIoOpen(path.c_str(), SCE_O_RDONLY, 0);
    if (fd < 0) return {};
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    uint8_t buf[16 * 1024];
    while (true) {
        int n = sceIoRead(fd, buf, sizeof(buf));
        if (n <= 0) break;
        SHA256_Update(&ctx, buf, static_cast<size_t>(n));
    }
    sceIoClose(fd);
    uint8_t digest[SHA256_DIGEST_LENGTH];
    SHA256_Final(digest, &ctx);
    return sha256Hex(digest);
}

std::string trimHeaderVal(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == '\r' || s[b - 1] == '\n' || s[b - 1] == ' ' || s[b - 1] == '\t')) --b;
    return s.substr(a, b - a);
}

constexpr const char* kSyncMetaPath = "ux0:data/PSVitaHub/catalogs/sync_meta.json";

std::unordered_map<std::string, FeedSyncMeta> loadSyncMeta() {
    std::unordered_map<std::string, FeedSyncMeta> meta;
    SceUID fd = sceIoOpen(kSyncMetaPath, SCE_O_RDONLY, 0);
    if (fd < 0) return meta;
    std::string content;
    char buf[4096];
    while (true) {
        int n = sceIoRead(fd, buf, sizeof(buf));
        if (n <= 0) break;
        content.append(buf, static_cast<size_t>(n));
    }
    sceIoClose(fd);
    if (content.empty()) return meta;

    try {
        Json j = Json::parse(content);
        if (j.is_object()) {
            for (auto it = j.begin(); it != j.end(); ++it) {
                if (!it.value().is_object()) continue;
                FeedSyncMeta m;
                m.etag = it.value().value("etag", "");
                m.lastModified = it.value().value("last_modified", "");
                m.sha256 = it.value().value("sha256", "");
                meta[it.key()] = std::move(m);
            }
        }
    } catch (...) {}
    return meta;
}

void saveSyncMeta(const std::unordered_map<std::string, FeedSyncMeta>& meta) {
    try {
        Json j = Json::object();
        for (const auto& kv : meta) {
            j[kv.first] = {
                {"etag", kv.second.etag},
                {"last_modified", kv.second.lastModified},
                {"sha256", kv.second.sha256}
            };
        }
        const std::string serialized = j.dump(2);
        const std::string tmpPath = std::string(kSyncMetaPath) + ".tmp";
        SceUID fd = sceIoOpen(tmpPath.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
        if (fd >= 0) {
            sceIoWrite(fd, serialized.data(), static_cast<SceSize>(serialized.size()));
            sceIoClose(fd);
            sceIoRemove(kSyncMetaPath);
            sceIoRename(tmpPath.c_str(), kSyncMetaPath);
        }
    } catch (...) {}
}

std::string formatPs1DashId(const std::string& rawTid) {
    std::string clean;
    clean.reserve(rawTid.size());
    for (unsigned char c : rawTid) {
        if (std::isalnum(c)) clean.push_back(static_cast<char>(std::toupper(c)));
    }
    if (clean.size() == 9) {
        return clean.substr(0, 4) + "-" + clean.substr(4);
    }
    return clean;
}

std::string normalizePs1CoverUrl(const std::string& rawUrl, const std::string& titleId) {
    static const std::string kDeadLibretroPrefix =
        "https://thumbnails.libretro.com/Sony%20-%20PlayStation/";
    static const std::string kLiveLibretroPrefix =
        "https://raw.githubusercontent.com/libretro-thumbnails/Sony_-_PlayStation/master/";
    if (rawUrl.rfind(kDeadLibretroPrefix, 0) == 0) {
        return kLiveLibretroPrefix + rawUrl.substr(kDeadLibretroPrefix.size());
    }
    if (!rawUrl.empty()) {
        return rawUrl;
    }
    const std::string dashId = formatPs1DashId(titleId);
    if (dashId.size() >= 9) {
        return "https://raw.githubusercontent.com/xlenore/psx-covers/main/covers/default/" + dashId + ".jpg";
    }
    return {};
}

std::string buildFallbackCoverUrl(PlatformKind plat, const std::string& titleId) {
    if (titleId.size() < 9) return {};
    if (plat == PlatformKind::PSVita) {
        return "https://raw.githubusercontent.com/SvenGDK/PSMT-Covers/main/PSVita/" + titleId + ".png";
    }
    if (plat == PlatformKind::PSP) {
        return "https://raw.githubusercontent.com/Andiweli/HexFlow-Covers/main/Covers/PSP/" + titleId + ".png";
    }
    if (plat == PlatformKind::PS1) {
        return normalizePs1CoverUrl({}, titleId);
    }
    return {};
}

void detectRequiredPlugins(CatalogEntry& entry, const std::string& extraText) {
    if (entry.platform == PlatformKind::Plugin) return;
    std::string blob = toLowerCopy(entry.requirements);
    blob.push_back(' ');
    blob += toLowerCopy(entry.description);
    if (!extraText.empty()) {
        blob.push_back(' ');
        blob += toLowerCopy(extraText);
    }

    auto addUnique = [&](const char* canonicalName) {
        for (const auto& existing : entry.requiredPlugins) {
            if (existing == canonicalName) return;
        }
        entry.requiredPlugins.emplace_back(canonicalName);
    };

    if (blob.find("kubridge") != std::string::npos) {
        addUnique("kubridge.skprx");
    }
    if (blob.find("fd_fix") != std::string::npos || blob.find("fdfix") != std::string::npos) {
        addUnique("fd_fix.skprx");
    }
    if (blob.find("repatch") != std::string::npos) {
        addUnique("repatch.skprx");
    }
    if (blob.find("capunlocker") != std::string::npos) {
        addUnique("capunlocker.skprx");
    }
    if (blob.find("itls.suprx") != std::string::npos) {
        addUnique("itls.suprx");
    } else if (blob.find("itls.skprx") != std::string::npos || blob.find("itls-enso") != std::string::npos) {
        addUnique("itls.skprx");
    }
    if (blob.find("sharpscale") != std::string::npos) {
        addUnique("sharpscale.skprx");
    }
    if (blob.find("ioplus") != std::string::npos) {
        addUnique("ioplus.skprx");
    }
}

struct CustomSourceSpec {
    std::string name;
    std::string url;
    std::string category;
    std::string cacheFilename;
    PlatformKind defaultPlatform = PlatformKind::Homebrew;
};

PlatformKind categoryToPlatform(const std::string& catRaw) {
    const std::string c = toLowerCopy(catRaw);
    if (c == "ports" || c == "port") return PlatformKind::Port;
    if (c == "psvita" || c == "vita" || c == "games") return PlatformKind::PSVita;
    if (c == "psp") return PlatformKind::PSP;
    if (c == "ps1" || c == "psx") return PlatformKind::PS1;
    if (c == "utilities" || c == "utility" || c == "apps") return PlatformKind::Utility;
    if (c == "plugins" || c == "plugin") return PlatformKind::Plugin;
    return PlatformKind::Homebrew;
}

std::string sanitizeSlug(const std::string& s, size_t idx) {
    std::string out;
    for (unsigned char c : s) {
        if (std::isalnum(c)) out.push_back(static_cast<char>(std::tolower(c)));
        else if (c == '-' || c == '_' || c == ' ') out.push_back('_');
        if (out.size() >= 28) break;
    }
    if (out.empty()) out = "src" + std::to_string(idx);
    return "custom_" + std::to_string(idx) + "_" + out + ".json";
}

void ensureCustomSourcesTemplate() {
    SceIoStat st{};
    if (sceIoGetstat(CatalogManager::kCustomSourcesPath, &st) >= 0) return;
    static const char* kTemplate =
        "{\n"
        "  \"_example\": {\n"
        "    \"name\": \"Mi Lista\",\n"
        "    \"url\": \"https://example.com/catalog.json\",\n"
        "    \"category\": \"ports\"\n"
        "  },\n"
        "  \"sources\": []\n"
        "}\n";
    SceUID fd = sceIoOpen(CatalogManager::kCustomSourcesPath,
                          SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd >= 0) {
        sceIoWrite(fd, kTemplate, static_cast<SceSize>(std::strlen(kTemplate)));
        sceIoClose(fd);
    }
}

std::vector<CustomSourceSpec> loadCustomSources() {
    ensureCustomSourcesTemplate();
    std::vector<CustomSourceSpec> out;
    SceUID fd = sceIoOpen(CatalogManager::kCustomSourcesPath, SCE_O_RDONLY, 0);
    if (fd < 0) return out;
    std::string content;
    char buf[4096];
    while (true) {
        int n = sceIoRead(fd, buf, sizeof(buf));
        if (n <= 0) break;
        content.append(buf, static_cast<size_t>(n));
        if (content.size() > 512 * 1024) break;
    }
    sceIoClose(fd);
    if (content.empty()) return out;

    try {
        Json j = Json::parse(content);
        if (!j.is_object() || !j.contains("sources") || !j["sources"].is_array()) return out;
        size_t idx = 0;
        for (const auto& item : j["sources"]) {
            if (!item.is_object()) continue;
            std::string url = item.value("url", "");
            if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) continue;
            CustomSourceSpec spec;
            spec.name = item.value("name", "");
            if (spec.name.empty()) spec.name = "Custom #" + std::to_string(idx + 1);
            spec.url = std::move(url);
            spec.category = item.value("category", "ports");
            spec.defaultPlatform = categoryToPlatform(spec.category);
            spec.cacheFilename = sanitizeSlug(spec.name, idx);
            out.push_back(std::move(spec));
            ++idx;
            if (out.size() >= 16) break;
        }
    } catch (...) {
        BootLog::logf("custom_sources.json parse error (ignored)");
    }
    return out;
}

} // namespace

CatalogManager::~CatalogManager() {
    shutdown();
}

std::string CatalogManager::formatBytes(uint64_t bytes) {
    if (bytes == 0) return "—";
    char buf[48];
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        double gb = static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0);
        sceClibSnprintf(buf, sizeof(buf), "%.2f GB", gb);
    } else if (bytes >= 1024ULL * 1024ULL) {
        double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
        sceClibSnprintf(buf, sizeof(buf), "%.1f MB", mb);
    } else if (bytes >= 1024ULL) {
        sceClibSnprintf(buf, sizeof(buf), "%llu KB", static_cast<unsigned long long>(bytes / 1024ULL));
    } else {
        sceClibSnprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    }
    return buf;
}

void CatalogManager::startAsyncSync(bool forceRefresh) {
    ensureDirectories("ux0:data/PSVitaHub");
    ensureDirectories(kCacheDir);
    loadFavorites();

    if (syncRunning_.load()) return; // Already syncing

    // Clean up any previous finished thread handle so manual START sync can run repeatedly
    if (threadId_ >= 0) {
        SceUInt timeout = 500000;
        sceKernelWaitThreadEnd(threadId_, nullptr, &timeout);
        sceKernelDeleteThread(threadId_);
        threadId_ = -1;
    }

    {
        VitaLockGuard lock(mutex_);
        if (allItems_.empty()) {
            loadSeedFallback();
        }
        status_.loading = true;
        status_.isManualSync = forceRefresh;
        status_.updatedAnyFeed = false;
        status_.progressPct = forceRefresh ? 5 : 10;
        status_.statusText = forceRefresh
            ? I18n::tr("Comprobando actualizaciones...", "Checking for updates...")
            : I18n::tr("Cargando catálogos locales...", "Loading local catalogs...");
    }

    stopRequested_ = false;
    forceRefresh_ = forceRefresh;
    syncRunning_ = true;

    CatalogManager* self = this;
    threadId_ = sceKernelCreateThread(
        "VitaHubSync",
        syncThreadEntry,
        0xB6,
        0x20000, // 128 KB stack for JSON SAX + libcurl + SHA256
        0,
        SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2,
        nullptr
    );
    if (threadId_ >= 0) {
        sceKernelStartThread(threadId_, sizeof(self), &self);
    } else {
        syncRunning_ = false;
    }
}

void CatalogManager::shutdown() {
    stopRequested_ = true;
    if (threadId_ >= 0) {
        sceKernelWaitThreadEnd(threadId_, nullptr, nullptr);
        sceKernelDeleteThread(threadId_);
        threadId_ = -1;
    }
    syncRunning_ = false;
}

int CatalogManager::syncThreadEntry(SceSize args, void* argp) {
    (void)args;
    if (!argp) return 0;
    auto* self = *static_cast<CatalogManager**>(argp);
    if (self) self->runSync();
    return 0;
}

bool CatalogManager::downloadFileToDiskConditional(const std::string& url,
                                                   const std::string& destPath,
                                                   FeedSyncMeta& inOutMeta,
                                                   bool& outChanged) {
    outChanged = false;
    while (!stopRequested_.load()) {
        if (gameHubOpen_.load()) {
            sceKernelDelayThread(50 * 1000);
            continue;
        }
        bool yielded = false;
        const bool ok = downloadFileAttempt(url, destPath, inOutMeta, outChanged, yielded);
        if (!yielded) return ok;
    }
    return false;
}

bool CatalogManager::downloadFileAttempt(const std::string& url, const std::string& destPath,
                                        FeedSyncMeta& inOutMeta, bool& outChanged, bool& yielded) {
    const bool haveLocal = fileExistsNonEmpty(destPath);
    const std::string tmpPath = destPath + ".part";
    sceIoRemove(tmpPath.c_str());

    SceUID fd = sceIoOpen(tmpPath.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) return false;

    CurlFileSink sink{};
    sink.fd = fd;
    sink.ok = true;
    SHA256_Init(&sink.sha);
    sink.shaInit = true;

    CURL* curl = curl_easy_init();
    if (!curl) {
        sceIoClose(fd);
        sceIoRemove(tmpPath.c_str());
        return false;
    }

    struct RespHeaders {
        std::string etag;
        std::string lastModified;
    } hdrs;

    auto hdrCb = +[](char* b, size_t sz, size_t nitems, void* ud) -> size_t {
        const size_t tot = sz * nitems;
        auto* h = static_cast<RespHeaders*>(ud);
        std::string line(b, tot);
        std::string low = toLowerCopy(line);
        if (low.rfind("etag:", 0) == 0) {
            h->etag = trimHeaderVal(line.substr(5));
        } else if (low.rfind("last-modified:", 0) == 0) {
            h->lastModified = trimHeaderVal(line.substr(14));
        }
        return tot;
    };

    struct curl_slist* reqHeaders = nullptr;
    if (haveLocal) {
        if (!inOutMeta.etag.empty()) {
            std::string h = "If-None-Match: " + inOutMeta.etag;
            reqHeaders = curl_slist_append(reqHeaders, h.c_str());
        }
        if (!inOutMeta.lastModified.empty()) {
            std::string h = "If-Modified-Since: " + inOutMeta.lastModified;
            reqHeaders = curl_slist_append(reqHeaders, h.c_str());
        }
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "PSVitaHub/2.0");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 12L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 45L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, this);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
        +[](void* flag, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            const auto* self = static_cast<const CatalogManager*>(flag);
            return self->stopRequested_.load() || self->gameHubOpen_.load();
        });
    curl_easy_setopt(curl, CURLOPT_CAINFO, "app0:assets/certs/roots.pem");
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteFileCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, hdrCb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &hdrs);
    if (reqHeaders) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, reqHeaders);
    }

    CURLcode res = curl_easy_perform(curl);
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    if (reqHeaders) curl_slist_free_all(reqHeaders);
    curl_easy_cleanup(curl);
    const int closeResult = sceIoClose(fd);

    if (res == CURLE_ABORTED_BY_CALLBACK && !stopRequested_.load()) {
        sceIoRemove(tmpPath.c_str());
        yielded = true;
        return false;
    }

    if (res == CURLE_OK && httpCode == 304 && haveLocal) {
        sceIoRemove(tmpPath.c_str());
        if (!hdrs.etag.empty()) inOutMeta.etag = hdrs.etag;
        if (!hdrs.lastModified.empty()) inOutMeta.lastModified = hdrs.lastModified;
        outChanged = false;
        BootLog::logf("Catalog unchanged (HTTP 304): %s", url.c_str());
        return true;
    }

    if (res != CURLE_OK || !sink.ok || closeResult < 0 || httpCode != 200) {
        BootLog::logf("Catalog download failed (%s): curl=%d http=%ld", url.c_str(), static_cast<int>(res), httpCode);
        sceIoRemove(tmpPath.c_str());
        return false;
    }

    uint8_t digest[SHA256_DIGEST_LENGTH];
    SHA256_Final(digest, &sink.sha);
    const std::string newSha = sha256Hex(digest);
    outChanged = (!haveLocal || newSha != inOutMeta.sha256);

    if (!replaceVitaFile(tmpPath, destPath)) {
        outChanged = false;
        sceIoRemove(tmpPath.c_str());
        return false;
    }

    if (!hdrs.etag.empty()) inOutMeta.etag = hdrs.etag;
    if (!hdrs.lastModified.empty()) inOutMeta.lastModified = hdrs.lastModified;
    inOutMeta.sha256 = newSha;
    return true;
}

namespace {

// Zero-DOM streaming SAX parser for PSVitaAlive JSON catalogs.
// Streams directly from FILE* into CatalogEntry structs using < 16 KB working RAM (vs 30+ MB DOM).
struct CatalogSaxParser : public nlohmann::json_sax<nlohmann::json> {
    std::string sourceName;
    PlatformKind defaultPlatform;
    const std::atomic<bool>& stopRequested;
    std::vector<CatalogEntry>& out;

    enum class Ctx : int {
        Root = 0,
        RootArray,
        AppObj,
        TitleIdsObj,
        AuthorIdsArr,
        ScreenshotsArr,
        PluginsArr,
        LinksArr,
        LinkObj,
        Ignore
    };

    std::vector<Ctx> stack;
    std::string curKey;

    CatalogEntry curApp;
    CatalogLink curLink;
    std::string pluginHintsBuf;
    int bestRegionPrio = 99;

    CatalogSaxParser(const std::string& src, PlatformKind plat,
                     const std::atomic<bool>& stop, std::vector<CatalogEntry>& dst)
        : sourceName(src), defaultPlatform(plat), stopRequested(stop), out(dst) {
        stack.reserve(16);
        stack.push_back(Ctx::Root);
    }

    Ctx top() const { return stack.empty() ? Ctx::Ignore : stack.back(); }

    static int regionPriority(const std::string& r) {
        if (r == "EU") return 0;
        if (r == "US") return 1;
        if (r == "JP") return 2;
        if (r == "ASIA") return 3;
        if (r == "AS") return 4;
        if (r == "INT") return 5;
        return 50;
    }

    void resetApp() {
        curApp = CatalogEntry{};
        pluginHintsBuf.clear();
        bestRegionPrio = 99;
    }

    void finalizeLink() {
        if (curLink.url.empty()) return;

        const std::string typeLow = toLowerCopy(curLink.type);
        const std::string nameLow = toLowerCopy(curLink.name);
        const std::string urlLow = toLowerCopy(curLink.url);
        const bool isDataLink = (typeLow == "game files" || typeLow == "data files" ||
                                 typeLow.find("data") != std::string::npos ||
                                 nameLow.find("data") != std::string::npos);
        const bool isDownloadLink = (typeLow == "download" || typeLow == "downloads" ||
                                     typeLow == "vpk" || typeLow == "pkg" ||
                                     typeLow == "release" || typeLow == "game" ||
                                     urlLow.find(".vpk") != std::string::npos ||
                                     urlLow.find(".pkg") != std::string::npos);

        if (isDataLink) {
            if (curApp.dataFilesUrl.empty() || curLink.recommended) {
                curApp.dataFilesUrl = curLink.url;
                curApp.dataFilesSizeBytes = curLink.sizeBytes;
                curApp.dataExtractPath = curLink.extractPath;
                if (curApp.dataExtractPath.empty() && !curApp.id.empty()) {
                    curApp.dataExtractPath = "ux0:data/" + curApp.id + "/";
                }
                if (curApp.platform == PlatformKind::Homebrew) {
                    curApp.platform = PlatformKind::Port;
                }
            }
        } else if (isDownloadLink) {
            if (curLink.recommended || curApp.primaryUrl.empty()) {
                curApp.primaryUrl = curLink.url;
                if (!curLink.titleId.empty()) curApp.titleId = curLink.titleId;
                if (!curLink.contentId.empty()) curApp.contentId = curLink.contentId;
                if (!curLink.zrif.empty()) curApp.zrif = curLink.zrif;
                if (curApp.sizeBytes == 0 && curLink.sizeBytes > 0) curApp.sizeBytes = curLink.sizeBytes;
            }
        }
        if (curApp.zrif.empty() && !curLink.zrif.empty()) {
            curApp.zrif = curLink.zrif;
        }

        curApp.links.push_back(std::move(curLink));
    }

    void finalizeApp() {
        if (curApp.id.empty() || curApp.title.empty()) return;

        if (curApp.description.size() > 260) curApp.description.resize(260);
        if (curApp.publisher.empty()) {
            if (defaultPlatform == PlatformKind::PSVita) curApp.publisher = "PlayStation Vita";
            else if (defaultPlatform == PlatformKind::PSP) curApp.publisher = "PlayStation Portable";
            else if (defaultPlatform == PlatformKind::PS1) curApp.publisher = "PlayStation Classic";
            else curApp.publisher = "PSVitaAlive Community";
        }
        if (curApp.version.empty()) curApp.version = "1.00";
        if (curApp.requirements.empty()) curApp.requirements = "FW 3.60 / 3.65 HENkaku";
        curApp.sourceJson = sourceName;
        if (sourceName == "catalog.json" || sourceName == "catalog_psvita_games.json" ||
            sourceName == "catalog_psp_games.json" || sourceName == "catalog_ps1_games.json") {
            curApp.sourceName = "PSVitaAlive";
        } else {
            curApp.sourceName = sourceName.empty() ? "PSVitaAlive" : sourceName;
        }

        auto isKnownEmulator = [](const std::string& titleLow, const std::string& catLow) -> bool {
            if (catLow == "emulators" || catLow == "emulator") return true;
            static const char* const kEmuNames[] = {
                "retroarch", "adrenaline", "daedalusx64", "flycast", "mgba",
                "snes9x", "picodrive", "scummvm", "vitaquake", "chocolate doom",
                "emu4vita", "pfba", "realboy", "catsfc", "masterboy", "dosbox",
                "vba next", "gambatte", "genesis plus", "mame", "neopop",
                "handy", "mednafen", "prosystem", "stella", "vice vita", "uae4all"
            };
            for (const char* kw : kEmuNames) {
                if (titleLow.find(kw) != std::string::npos) return true;
            }
            return false;
        };

        if (defaultPlatform == PlatformKind::Homebrew) {
            const std::string catLow = toLowerCopy(curApp.category);
            const std::string titleLow = toLowerCopy(curApp.title);
            const std::string urlLow = toLowerCopy(curApp.primaryUrl);
            const bool isPluginUrl = (urlLow.find(".skprx") != std::string::npos ||
                                      urlLow.find(".suprx") != std::string::npos);
            if (catLow == "plugins" || catLow == "plugin" || isPluginUrl) {
                curApp.platform = PlatformKind::Plugin;
                size_t sl = curApp.primaryUrl.find_last_of('/');
                if (sl != std::string::npos && sl + 1 < curApp.primaryUrl.size()) {
                    std::string fn = curApp.primaryUrl.substr(sl + 1);
                    size_t q = fn.find('?');
                    if (q != std::string::npos) fn.resize(q);
                    curApp.pluginFilename = fn;
                }
                if (curApp.pluginFilename.empty()) curApp.pluginFilename = curApp.id + ".skprx";
                curApp.pluginSection = (toLowerCopy(curApp.pluginFilename).find(".suprx") != std::string::npos)
                    ? "*main" : "*KERNEL";
            } else if (isKnownEmulator(titleLow, catLow)) {
                curApp.platform = PlatformKind::Emulator;
            } else if (catLow == "ports" || catLow == "port" || !curApp.dataFilesUrl.empty()) {
                curApp.platform = PlatformKind::Port;
            } else if (catLow == "utilities" || catLow == "utility" ||
                       catLow == "media" || catLow == "networking" ||
                       catLow == "customization" || catLow == "tools" ||
                       catLow == "apps" || catLow == "app") {
                curApp.platform = PlatformKind::Utility;
            } else {
                curApp.platform = PlatformKind::Homebrew;
            }
        } else {
            curApp.platform = defaultPlatform;
        }

        if (!curApp.dataFilesUrl.empty() && curApp.dataExtractPath.empty()) {
            curApp.dataExtractPath = "ux0:data/" + curApp.id + "/";
        }

        // Fallback: if primaryUrl is still empty, pick first valid http(s) non-data link
        if (curApp.primaryUrl.empty()) {
            for (const auto& lk : curApp.links) {
                if ((lk.url.rfind("http://", 0) == 0 || lk.url.rfind("https://", 0) == 0) &&
                    lk.url != curApp.dataFilesUrl) {
                    curApp.primaryUrl = lk.url;
                    if (!lk.titleId.empty() && curApp.titleId.empty()) curApp.titleId = lk.titleId;
                    if (!lk.contentId.empty() && curApp.contentId.empty()) curApp.contentId = lk.contentId;
                    if (curApp.sizeBytes == 0 && lk.sizeBytes > 0) curApp.sizeBytes = lk.sizeBytes;
                    break;
                }
            }
        }

        if (curApp.coverUrl.empty()) curApp.coverUrl = curApp.iconUrl;
        if (curApp.iconUrl.empty()) curApp.iconUrl = curApp.coverUrl;
        if (curApp.platform == PlatformKind::PS1) {
            curApp.coverUrl = normalizePs1CoverUrl(curApp.coverUrl, curApp.titleId);
            curApp.iconUrl = curApp.coverUrl;
        } else if (curApp.coverUrl.empty() && !curApp.titleId.empty()) {
            curApp.coverUrl = buildFallbackCoverUrl(curApp.platform, curApp.titleId);
            curApp.iconUrl = curApp.coverUrl;
        }

        curApp.sizeLabel = CatalogManager::formatBytes(curApp.sizeBytes + curApp.dataFilesSizeBytes);
        detectRequiredPlugins(curApp, pluginHintsBuf);
        // Free per-item raw links vector after extracting primaryUrl/dataFilesUrl/zrif (~12-15 MB RAM saved across 5,261 items!)
        std::vector<CatalogLink>().swap(curApp.links);
        out.push_back(std::move(curApp));
    }

    bool null() override { return !stopRequested; }

    bool boolean(bool val) override {
        if (stopRequested) return false;
        if (top() == Ctx::LinkObj && (curKey == "recommended" || curKey == "rec")) {
            curLink.recommended = val;
        }
        return true;
    }

    bool number_integer(number_integer_t val) override {
        if (stopRequested) return false;
        if (val > 0) return number_unsigned(static_cast<number_unsigned_t>(val));
        return true;
    }

    bool number_unsigned(number_unsigned_t val) override {
        if (stopRequested) return false;
        const Ctx c = top();
        if (c == Ctx::AppObj && (curKey == "size" || curKey == "sz")) {
            curApp.sizeBytes = static_cast<uint64_t>(val);
        } else if (c == Ctx::LinkObj && (curKey == "size" || curKey == "sz")) {
            curLink.sizeBytes = static_cast<uint64_t>(val);
        }
        return true;
    }

    bool number_float(number_float_t val, const string_t&) override {
        if (stopRequested) return false;
        if (val > 0.0) return number_unsigned(static_cast<number_unsigned_t>(val));
        return true;
    }

    bool string(string_t& val) override {
        if (stopRequested) return false;
        const Ctx c = top();
        if (c == Ctx::AppObj) {
            if (curKey == "id") curApp.id = std::move(val);
            else if (curKey == "name" || curKey == "n") curApp.title = std::move(val);
            else if (curKey == "title_id" || curKey == "tid") curApp.titleId = std::move(val);
            else if (curKey == "description" || curKey == "d") {
                curApp.description = (val.size() > 260) ? val.substr(0, 260) : std::move(val);
            } else if (curKey == "author") {
                if (curApp.publisher.empty()) curApp.publisher = std::move(val);
            } else if (curKey == "version" || curKey == "v") curApp.version = std::move(val);
            else if (curKey == "version_date" || curKey == "vd") curApp.versionDate = std::move(val);
            else if (curKey == "requirements" || curKey == "req") curApp.requirements = std::move(val);
            else if (curKey == "notes" || curKey == "plugins" || curKey == "required_plugins") {
                if (!pluginHintsBuf.empty()) pluginHintsBuf.push_back(' ');
                pluginHintsBuf += val;
            }
            else if (curKey == "category_id" || curKey == "cid") curApp.category = std::move(val);
            else if (curKey == "cover" || curKey == "cv") curApp.coverUrl = std::move(val);
            else if (curKey == "icon" || curKey == "ic") curApp.iconUrl = std::move(val);
            else if (curKey == "pic0" || curKey == "banner" || curKey == "bg") {
                if (!val.empty()) {
                    curApp.backdropUrl = val;
                    if (curApp.screenshotUrls.size() < 6) {
                        curApp.screenshotUrls.insert(curApp.screenshotUrls.begin(), std::move(val));
                    }
                }
            }
        } else if (c == Ctx::TitleIdsObj) {
            if (!val.empty()) {
                const int prio = regionPriority(curKey);
                if (curApp.titleId.empty() || prio < bestRegionPrio) {
                    curApp.titleId = std::move(val);
                    bestRegionPrio = prio;
                }
            }
        } else if (c == Ctx::AuthorIdsArr) {
            if (curApp.publisher.empty() && !val.empty()) curApp.publisher = std::move(val);
        } else if (c == Ctx::ScreenshotsArr) {
            if (!val.empty()) {
                if (curApp.backdropUrl.empty()) curApp.backdropUrl = val;
                if (curApp.screenshotUrls.size() < 6) {
                    bool dup = false;
                    for (const auto& s : curApp.screenshotUrls) {
                        if (s == val) { dup = true; break; }
                    }
                    if (!dup) curApp.screenshotUrls.push_back(std::move(val));
                }
            }
        } else if (c == Ctx::PluginsArr) {
            if (!val.empty()) {
                if (!pluginHintsBuf.empty()) pluginHintsBuf.push_back(' ');
                pluginHintsBuf += val;
            }
        } else if (c == Ctx::LinkObj) {
            if (curKey == "type" || curKey == "t") curLink.type = std::move(val);
            else if (curKey == "name" || curKey == "n") curLink.name = std::move(val);
            else if (curKey == "url" || curKey == "u") curLink.url = std::move(val);
            else if (curKey == "region" || curKey == "rg") curLink.region = std::move(val);
            else if (curKey == "title_id" || curKey == "tid") curLink.titleId = std::move(val);
            else if (curKey == "content_id" || curKey == "coid") curLink.contentId = std::move(val);
            else if (curKey == "extract_path" || curKey == "xp") curLink.extractPath = std::move(val);
            else if (curKey == "zrif" || curKey == "zr") curLink.zrif = std::move(val);
        }
        return true;
    }

    bool binary(binary_t&) override { return !stopRequested; }

    bool start_object(std::size_t) override {
        if (stopRequested) return false;
        const Ctx c = top();
        if (c == Ctx::RootArray) {
            resetApp();
            stack.push_back(Ctx::AppObj);
        } else if (c == Ctx::AppObj && (curKey == "title_ids" || curKey == "tids")) {
            stack.push_back(Ctx::TitleIdsObj);
        } else if (c == Ctx::LinksArr) {
            curLink = CatalogLink{};
            stack.push_back(Ctx::LinkObj);
        } else {
            stack.push_back(Ctx::Ignore);
        }
        curKey.clear();
        return true;
    }

    bool end_object() override {
        if (stopRequested) return false;
        const Ctx c = top();
        if (c == Ctx::LinkObj) {
            finalizeLink();
        } else if (c == Ctx::AppObj) {
            finalizeApp();
        }
        if (!stack.empty()) stack.pop_back();
        curKey.clear();
        return true;
    }

    bool start_array(std::size_t) override {
        if (stopRequested) return false;
        const Ctx c = top();
        if (c == Ctx::Root) {
            stack.push_back(Ctx::RootArray);
        } else if (c == Ctx::AppObj) {
            if (curKey == "author_ids" || curKey == "aids") stack.push_back(Ctx::AuthorIdsArr);
            else if (curKey == "screenshots" || curKey == "ss") stack.push_back(Ctx::ScreenshotsArr);
            else if (curKey == "plugins" || curKey == "required_plugins") stack.push_back(Ctx::PluginsArr);
            else if (curKey == "links" || curKey == "l") stack.push_back(Ctx::LinksArr);
            else stack.push_back(Ctx::Ignore);
        } else {
            stack.push_back(Ctx::Ignore);
        }
        curKey.clear();
        return true;
    }

    bool end_array() override {
        if (stopRequested) return false;
        if (!stack.empty()) stack.pop_back();
        curKey.clear();
        return true;
    }

    bool key(string_t& val) override {
        if (stopRequested) return false;
        curKey = std::move(val);
        return true;
    }

    bool parse_error(std::size_t, const std::string&, const nlohmann::detail::exception&) override {
        return false;
    }
};

} // namespace

bool CatalogManager::parseCatalogJsonFile(const std::string& path,
                                          const std::string& sourceName,
                                          PlatformKind defaultPlatform,
                                          std::vector<CatalogEntry>& out) {
    SceIoStat st{};
    if (sceIoGetstat(path.c_str(), &st) < 0 || st.st_size <= 2 || st.st_size > 24 * 1024 * 1024) {
        return false;
    }

    std::FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;

    const size_t beforeCount = out.size();
    bool ok = false;
    try {
        CatalogSaxParser sax(sourceName, defaultPlatform, stopRequested_, out);
        ok = Json::sax_parse(fp, &sax, Json::input_format_t::json, false);
    } catch (const std::exception& ex) {
        BootLog::logf("Catalog SAX exception (%s): %s", sourceName.c_str(), ex.what());
        ok = false;
    } catch (...) {
        BootLog::logf("Catalog SAX unknown exception (%s)", sourceName.c_str());
        ok = false;
    }
    std::fclose(fp);

    BootLog::logf("Parsed %s (SAX streaming): +%u items (ok=%d)",
                  sourceName.c_str(),
                  static_cast<unsigned>(out.size() - beforeCount),
                  ok ? 1 : 0);

    size_t withPrimary = 0, withData = 0;
    for (size_t i = beforeCount; i < out.size(); ++i) {
        if (!out[i].primaryUrl.empty()) ++withPrimary;
        if (!out[i].dataFilesUrl.empty()) ++withData;
    }
    log_debug("APP", "Catalog parsed '%s': +%u items (withPrimary=%u, withDataFiles=%u, ok=%d)",
              sourceName.c_str(),
              static_cast<unsigned>(out.size() - beforeCount),
              static_cast<unsigned>(withPrimary),
              static_cast<unsigned>(withData),
              ok ? 1 : 0);
    return ok || (out.size() > beforeCount);
}

size_t CatalogManager::parseVitaDbJsonFile(const std::string& path,
                                           std::vector<CatalogEntry>& out) {
    SceIoStat st{};
    if (sceIoGetstat(path.c_str(), &st) < 0 || st.st_size <= 2 || st.st_size > 16 * 1024 * 1024) {
        return 0;
    }

    auto normKey = [](const std::string& s) {
        std::string r;
        r.reserve(s.size());
        for (unsigned char c : s) {
            if (std::isalnum(c)) r.push_back(static_cast<char>(std::tolower(c)));
        }
        return r;
    };

    std::unordered_set<std::string> seenTids;
    std::unordered_set<std::string> seenTitles;
    seenTids.reserve(out.size());
    seenTitles.reserve(out.size());
    for (const auto& e : out) {
        if (!e.titleId.empty()) seenTids.insert(toLowerCopy(e.titleId));
        if (!e.title.empty()) seenTitles.insert(normKey(e.title));
    }

    std::string raw;
    {
        SceUID fd = sceIoOpen(path.c_str(), SCE_O_RDONLY, 0);
        if (fd < 0) return 0;
        raw.resize(static_cast<size_t>(st.st_size));
        size_t done = 0;
        while (done < raw.size()) {
            int n = sceIoRead(fd, &raw[done], static_cast<SceSize>(raw.size() - done));
            if (n <= 0) break;
            done += static_cast<size_t>(n);
        }
        sceIoClose(fd);
        raw.resize(done);
    }

    size_t added = 0;
    try {
        Json arr = Json::parse(raw, nullptr, false);
        if (!arr.is_array()) return 0;

        auto strField = [](const Json& obj, const char* k) -> std::string {
            auto it = obj.find(k);
            if (it != obj.end() && it->is_string()) return it->get<std::string>();
            return {};
        };
        auto u64Field = [](const Json& obj, const char* k) -> uint64_t {
            auto it = obj.find(k);
            if (it == obj.end()) return 0;
            if (it->is_number_unsigned()) return it->get<uint64_t>();
            if (it->is_number_integer()) {
                int64_t v = it->get<int64_t>();
                return v > 0 ? static_cast<uint64_t>(v) : 0;
            }
            if (it->is_string()) {
                return static_cast<uint64_t>(std::strtoull(it->get<std::string>().c_str(), nullptr, 10));
            }
            return 0;
        };

        for (const auto& obj : arr) {
            if (stopRequested_) break;
            if (!obj.is_object()) continue;

            std::string name = strField(obj, "name");
            std::string url = strField(obj, "url");
            if (name.empty() || url.empty()) continue;
            if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
                if (url[0] == '/') url = "https://www.rinnegatamante.eu" + url;
                else url = "https://www.rinnegatamante.eu/vitadb/" + url;
            }

            std::string tid = strField(obj, "titleid");
            std::string nkey = normKey(name);

            CatalogEntry e;
            std::string vdbId = strField(obj, "id");
            e.id = "vitadb-" + (vdbId.empty() ? nkey : vdbId);
            e.titleId = tid;
            e.title = name;
            e.publisher = strField(obj, "author");
            if (e.publisher.empty()) e.publisher = "VitaDB Community";
            e.description = strField(obj, "long_description");
            if (e.description.empty()) e.description = strField(obj, "description");
            if (e.description.size() > 260) e.description.resize(260);
            e.version = strField(obj, "version");
            if (e.version.empty()) e.version = "1.0";
            e.versionDate = strField(obj, "date");
            e.sourceJson = "vitadb_hbs.json";
            e.sourceName = "VitaDB";
            e.primaryUrl = url;
            e.sizeBytes = u64Field(obj, "size");
            e.sizeLabel = formatBytes(e.sizeBytes);

            std::string dataUrl = strField(obj, "data");
            if (!dataUrl.empty() && (dataUrl.rfind("http://", 0) == 0 || dataUrl.rfind("https://", 0) == 0)) {
                e.dataFilesUrl = dataUrl;
                e.dataFilesSizeBytes = u64Field(obj, "data_size");
                e.dataExtractPath = "ux0:data/";
            }

            std::string icon = strField(obj, "icon");
            if (!icon.empty()) {
                if (icon.rfind("http://", 0) == 0 || icon.rfind("https://", 0) == 0) {
                    e.iconUrl = icon;
                } else {
                    e.iconUrl = "https://www.rinnegatamante.eu/vitadb/icons/" + icon;
                }
                e.coverUrl = e.iconUrl;
            }
            std::string ss = strField(obj, "screenshots");
            if (!ss.empty()) {
                size_t p = 0;
                while (p < ss.size() && e.screenshotUrls.size() < 4) {
                    size_t semi = ss.find(';', p);
                    std::string one = (semi == std::string::npos) ? ss.substr(p) : ss.substr(p, semi - p);
                    if (!one.empty()) {
                        if (one.rfind("http://", 0) != 0 && one.rfind("https://", 0) != 0) {
                            one = "https://www.rinnegatamante.eu/vitadb/" + one;
                        }
                        e.screenshotUrls.push_back(one);
                    }
                    if (semi == std::string::npos) break;
                    p = semi + 1;
                }
                if (!e.screenshotUrls.empty()) e.backdropUrl = e.screenshotUrls[0];
            }

            // Classify VitaDB type: 1=Original Game, 2=Game Port, 4=Utility, 5=Emulator
            std::string vtype = strField(obj, "type");
            std::string nameLow = toLowerCopy(name);
            if (vtype == "5" || nameLow.find("retroarch") != std::string::npos ||
                nameLow.find("adrenaline") != std::string::npos ||
                nameLow.find("daedalus") != std::string::npos ||
                nameLow.find("flycast") != std::string::npos ||
                nameLow.find("mgba") != std::string::npos ||
                nameLow.find("snes9x") != std::string::npos ||
                nameLow.find("picodrive") != std::string::npos ||
                nameLow.find("scummvm") != std::string::npos ||
                nameLow.find("emu") != std::string::npos) {
                e.platform = PlatformKind::Emulator;
                e.category = "emulators";
            } else if (vtype == "4") {
                e.platform = PlatformKind::Utility;
                e.category = "utilities";
            } else if (vtype == "2" || !e.dataFilesUrl.empty()) {
                e.platform = PlatformKind::Port;
                e.category = "ports";
            } else {
                e.platform = PlatformKind::Homebrew;
                e.category = "homebrew";
            }

            e.requirements = "FW 3.60 / 3.65 HENkaku • VitaDB";
            out.push_back(std::move(e));
            ++added;
        }
    } catch (...) {
        BootLog::logf("VitaDB JSON parse error");
    }

    BootLog::logf("Merged VitaDB API catalog: +%u items (before version deduplication)", static_cast<unsigned>(added));
    return added;
}

int CatalogManager::compareSemanticVersions(const std::string& a, const std::string& b) {
    auto parseParts = [](const std::string& s) {
        std::vector<int> parts;
        size_t i = 0;
        while (i < s.size()) {
            while (i < s.size() && !std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
            if (i >= s.size()) break;
            int val = 0;
            while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
                val = val * 10 + (s[i] - '0');
                ++i;
            }
            parts.push_back(val);
            if (parts.size() >= 4) break;
        }
        return parts;
    };
    const auto pa = parseParts(a);
    const auto pb = parseParts(b);
    const size_t n = std::max(pa.size(), pb.size());
    for (size_t i = 0; i < n; ++i) {
        int va = (i < pa.size()) ? pa[i] : 0;
        int vb = (i < pb.size()) ? pb[i] : 0;
        if (va != vb) return (va > vb) ? 1 : -1;
    }
    return 0;
}

size_t CatalogManager::parseVitaForgeJsonFile(const std::string& path,
                                              std::vector<CatalogEntry>& out) {
    SceIoStat st{};
    if (sceIoGetstat(path.c_str(), &st) < 0 || st.st_size <= 16 || st.st_size > 32 * 1024 * 1024) {
        return 0;
    }

    // Zero-DOM streaming SAX parser for VitaForge's ~15 MB / 11,500-item snapshot JSON
    // Supports {"count":N,"data":[...]}, {"apps":[...]}, {"items":[...]}, or top-level [...]
    struct VitaForgeSax : nlohmann::json_sax<Json> {
        std::vector<CatalogEntry>& out;
        std::atomic<bool>& stop;
        size_t added = 0;

        int depth = 0;
        bool inRootArray = false;
        int itemsArrayDepth = -1;
        bool inItem = false;
        std::string curKey;

        // Current item fields
        std::string idStr, titleId, contentId, name, author, desc, version, date, category;
        std::string dlUrl, dataUrl, dataExtractPath, zrif, coverUrl, iconUrl, bgUrl;
        uint64_t sizeBytes = 0;
        uint64_t dataSizeBytes = 0;

        VitaForgeSax(std::vector<CatalogEntry>& o, std::atomic<bool>& s) : out(o), stop(s) {}

        void resetItem() {
            idStr.clear(); titleId.clear(); contentId.clear(); name.clear();
            author.clear(); desc.clear(); version.clear(); date.clear(); category.clear();
            dlUrl.clear(); dataUrl.clear(); dataExtractPath.clear(); zrif.clear();
            coverUrl.clear(); iconUrl.clear(); bgUrl.clear();
            sizeBytes = 0; dataSizeBytes = 0;
        }

        static std::string absVitaForgeUrl(const std::string& u) {
            if (u.empty()) return {};
            if (u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0) return u;
            if (u[0] == '/') return std::string(kVitaForgeOrigin) + u;
            return std::string(kVitaForgeOrigin) + "/" + u;
        }

        void flushItem() {
            if (name.empty() || dlUrl.empty()) return;
            CatalogEntry e;
            e.titleId = titleId;
            e.contentId = contentId;
            e.id = "vitaforge-" + (!idStr.empty() ? idStr : (!titleId.empty() ? titleId : name));
            e.title = name;
            e.publisher = author.empty() ? std::string("VitaForge Community") : author;
            e.description = desc;
            if (e.description.size() > 260) e.description.resize(260);
            e.version = version.empty() ? std::string("1.0") : version;
            if (date.size() >= 10) e.versionDate = date.substr(0, 10);
            else e.versionDate = date;
            e.sourceJson = "vitaforge_catalog.json";
            e.sourceName = "VitaForge";
            e.primaryUrl = dlUrl;
            e.zrif = zrif;
            e.sizeBytes = sizeBytes;
            e.sizeLabel = formatBytes(sizeBytes);

            if (!dataUrl.empty()) {
                e.dataFilesUrl = dataUrl;
                e.dataFilesSizeBytes = dataSizeBytes;
                e.dataExtractPath = dataExtractPath.empty() ? std::string("ux0:data/") : dataExtractPath;
            }
            std::string cov = absVitaForgeUrl(coverUrl);
            std::string ico = absVitaForgeUrl(iconUrl);
            std::string bg  = absVitaForgeUrl(bgUrl);
            if (!cov.empty()) e.coverUrl = cov;
            else if (!ico.empty()) e.coverUrl = ico;
            if (!ico.empty()) e.iconUrl = ico;
            else if (!cov.empty()) e.iconUrl = cov;
            if (!bg.empty()) e.backdropUrl = bg;

            const std::string cat = toLowerCopy(category);
            if (cat.find("vita") != std::string::npos) {
                e.platform = PlatformKind::PSVita;
                e.category = "psvita";
            } else if (cat.find("psp") != std::string::npos) {
                e.platform = PlatformKind::PSP;
                e.category = "psp";
            } else if (cat.find("ps1") != std::string::npos || cat.find("psx") != std::string::npos) {
                e.platform = PlatformKind::PS1;
                e.category = "ps1";
            } else if (cat.find("plugin") != std::string::npos) {
                e.platform = PlatformKind::Plugin;
                e.category = "plugins";
                size_t sl = dlUrl.find_last_of('/');
                if (sl != std::string::npos && sl + 1 < dlUrl.size()) {
                    e.pluginFilename = dlUrl.substr(sl + 1);
                }
                e.pluginSection = (e.pluginFilename.find(".skprx") != std::string::npos) ? "*KERNEL" : "*ALL";
            } else if (cat.find("emu") != std::string::npos) {
                e.platform = PlatformKind::Emulator;
                e.category = "emulators";
            } else if (cat.find("util") != std::string::npos) {
                e.platform = PlatformKind::Utility;
                e.category = "utilities";
            } else if (cat.find("port") != std::string::npos || !e.dataFilesUrl.empty()) {
                e.platform = PlatformKind::Port;
                e.category = "ports";
            } else {
                e.platform = PlatformKind::Homebrew;
                e.category = "homebrew";
            }
            if (e.coverUrl.empty() && !e.titleId.empty()) {
                e.coverUrl = buildFallbackCoverUrl(e.platform, e.titleId);
            }
            e.requirements = "FW 3.60 / 3.65 HENkaku • VitaForge";
            out.push_back(std::move(e));
            ++added;
        }

        bool null() override { return !stop.load(); }
        bool boolean(bool) override { return !stop.load(); }
        bool number_integer(number_integer_t val) override {
            if (inItem && depth == itemsArrayDepth + 1) {
                if (curKey == "id") idStr = std::to_string(val);
                else if (curKey == "size" && val > 0) sizeBytes = static_cast<uint64_t>(val);
                else if (curKey == "data_size" && val > 0) dataSizeBytes = static_cast<uint64_t>(val);
            }
            return !stop.load();
        }
        bool number_unsigned(number_unsigned_t val) override {
            if (inItem && depth == itemsArrayDepth + 1) {
                if (curKey == "id") idStr = std::to_string(val);
                else if (curKey == "size") sizeBytes = static_cast<uint64_t>(val);
                else if (curKey == "data_size") dataSizeBytes = static_cast<uint64_t>(val);
            }
            return !stop.load();
        }
        bool number_float(number_float_t, const string_t&) override { return !stop.load(); }
        bool string(string_t& val) override {
            if (inItem && depth == itemsArrayDepth + 1) {
                if (curKey == "id") idStr = val;
                else if (curKey == "title_id" || curKey == "titleid") titleId = val;
                else if (curKey == "content_id") contentId = val;
                else if (curKey == "name") name = val;
                else if (curKey == "author") author = val;
                else if (curKey == "long_description" && !val.empty()) desc = val;
                else if (curKey == "description" && desc.empty()) desc = val;
                else if (curKey == "version") version = val;
                else if (curKey == "date" || curKey == "updated_at" || curKey == "created_at") {
                    if (date.empty() || curKey == "updated_at") date = val;
                }
                else if (curKey == "category") category = val;
                else if (curKey == "download_url" || (curKey == "url" && dlUrl.empty())) dlUrl = val;
                else if (curKey == "data_url") dataUrl = val;
                else if (curKey == "data_extract_path") dataExtractPath = val;
                else if (curKey == "zrif") zrif = val;
                else if (curKey == "cover_url") coverUrl = val;
                else if (curKey == "icon_url" || curKey == "icon") iconUrl = val;
                else if (curKey == "background_url") bgUrl = val;
                else if (curKey == "size") sizeBytes = static_cast<uint64_t>(std::strtoull(val.c_str(), nullptr, 10));
                else if (curKey == "data_size") dataSizeBytes = static_cast<uint64_t>(std::strtoull(val.c_str(), nullptr, 10));
            }
            return !stop.load();
        }
        bool binary(binary_t&) override { return !stop.load(); }
        bool start_object(std::size_t) override {
            ++depth;
            if (itemsArrayDepth >= 0 && depth == itemsArrayDepth + 1) {
                inItem = true;
                resetItem();
            }
            return !stop.load();
        }
        bool key(string_t& val) override {
            if (depth == 1 && (val == "data" || val == "apps" || val == "items")) {
                curKey = val;
            } else if (inItem && depth == itemsArrayDepth + 1) {
                curKey = val;
            }
            return !stop.load();
        }
        bool end_object() override {
            if (inItem && depth == itemsArrayDepth + 1) {
                flushItem();
                inItem = false;
            }
            --depth;
            return !stop.load();
        }
        bool start_array(std::size_t) override {
            ++depth;
            if (depth == 1) {
                inRootArray = true;
                itemsArrayDepth = 1;
            } else if (depth == 2 && (curKey == "data" || curKey == "apps" || curKey == "items")) {
                itemsArrayDepth = 2;
            }
            return !stop.load();
        }
        bool end_array() override {
            if (depth == itemsArrayDepth) {
                itemsArrayDepth = -1;
            }
            --depth;
            return !stop.load();
        }
        bool parse_error(std::size_t, const std::string&, const nlohmann::detail::exception&) override {
            return false;
        }
    };

    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return 0;
    VitaForgeSax sax(out, stopRequested_);
    try {
        Json::sax_parse(fp, &sax);
    } catch (...) {
        BootLog::logf("VitaForge SAX parse exception");
    }
    std::fclose(fp);
    BootLog::logf("Parsed VitaForge catalog (SAX): +%u items", static_cast<unsigned>(sax.added));
    return sax.added;
}

void CatalogManager::deduplicateAndPromoteNewest(std::vector<CatalogEntry>& items) {
    auto isValidTitleId = [](const std::string& tid) {
        if (tid.size() < 9) return false;
        std::string low = toLowerCopy(tid);
        if (low == "000000000" || low == "vitahb000" || low == "unknown00") return false;
        return true;
    };
    auto normTitle = [](const std::string& s) {
        std::string low = toLowerCopy(s);
        // Strip common trailing/embedded qualifiers ("vita", "psvita", "port", "homebrew", "v1.x", "edition")
        auto eraseToken = [&](const char* tok) {
            size_t len = std::strlen(tok);
            size_t pos = 0;
            while ((pos = low.find(tok, pos)) != std::string::npos) {
                low.erase(pos, len);
            }
        };
        eraseToken("ps vita");
        eraseToken("psvita");
        eraseToken(" vita");
        eraseToken("-vita");
        eraseToken(" port");
        eraseToken("(port)");
        eraseToken(" homebrew");
        eraseToken(" edition");
        // Strip version suffix like " v1.2" or " v2.0.1"
        for (size_t i = 0; i + 2 < low.size(); ++i) {
            if (low[i] == ' ' && low[i + 1] == 'v' && std::isdigit(static_cast<unsigned char>(low[i + 2]))) {
                low.erase(i);
                break;
            }
        }
        std::string r;
        r.reserve(low.size());
        for (unsigned char c : low) {
            if (std::isalnum(c)) r.push_back(static_cast<char>(c));
        }
        return r;
    };
    auto makeVariant = [](const CatalogEntry& e) {
        CatalogVariant v;
        v.sourceName = e.sourceName.empty() ? std::string("PSVitaAlive") : e.sourceName;
        v.dataSourceName = !e.dataFilesUrl.empty() ? v.sourceName : std::string();
        v.version = e.version.empty() ? std::string("1.0") : e.version;
        v.versionDate = e.versionDate;
        v.primaryUrl = e.primaryUrl;
        v.dataFilesUrl = e.dataFilesUrl;
        v.dataExtractPath = e.dataExtractPath;
        v.sizeBytes = e.sizeBytes;
        v.dataFilesSizeBytes = e.dataFilesSizeBytes;
        v.sizeLabel = e.sizeLabel;
        return v;
    };

    std::vector<CatalogEntry> merged;
    merged.reserve(items.size());
    std::unordered_map<std::string, size_t> tidMap;
    std::unordered_map<std::string, size_t> titleMap;
    tidMap.reserve(items.size());
    titleMap.reserve(items.size());

    for (auto& e : items) {
        std::string tidKey = isValidTitleId(e.titleId) ? toLowerCopy(e.titleId) : "";
        std::string ttlKey = normTitle(e.title);

        size_t matchIdx = static_cast<size_t>(-1);
        if (!tidKey.empty()) {
            auto it = tidMap.find(tidKey);
            if (it != tidMap.end()) matchIdx = it->second;
        }
        if (matchIdx == static_cast<size_t>(-1) && !ttlKey.empty()) {
            auto it = titleMap.find(ttlKey);
            if (it != titleMap.end() &&
                (merged[it->second].platform == e.platform ||
                 (merged[it->second].platform == PlatformKind::Port && e.platform == PlatformKind::Homebrew) ||
                 (merged[it->second].platform == PlatformKind::Homebrew && e.platform == PlatformKind::Port))) {
                matchIdx = it->second;
            }
        }

        if (matchIdx == static_cast<size_t>(-1)) {
            CatalogVariant v = makeVariant(e);
            e.variants.clear();
            e.variants.push_back(std::move(v));
            e.activeVariantIdx = 0;
            size_t idx = merged.size();
            if (!tidKey.empty()) tidMap[tidKey] = idx;
            if (!ttlKey.empty()) titleMap[ttlKey] = idx;
            merged.push_back(std::move(e));
        } else {
            CatalogEntry& dst = merged[matchIdx];
            CatalogVariant cand = makeVariant(e);

            // Avoid exact duplicate source+version
            bool dupVar = false;
            for (const auto& ex : dst.variants) {
                if (ex.sourceName == cand.sourceName && ex.version == cand.version) {
                    dupVar = true;
                    break;
                }
            }
            if (!dupVar && !cand.primaryUrl.empty()) {
                dst.variants.push_back(cand);
                // Sort variants: highest semantic version first!
                std::stable_sort(dst.variants.begin(), dst.variants.end(),
                                 [](const CatalogVariant& x, const CatalogVariant& y) {
                                     return compareSemanticVersions(x.version, y.version) > 0;
                                 });
                dst.applyVariant(0);
            }
            // Enrich missing metadata/artwork from the merged entry
            if (dst.coverUrl.empty() && !e.coverUrl.empty()) dst.coverUrl = e.coverUrl;
            if (dst.iconUrl.empty() && !e.iconUrl.empty()) dst.iconUrl = e.iconUrl;
            if (dst.backdropUrl.empty() && !e.backdropUrl.empty()) dst.backdropUrl = e.backdropUrl;
            if (dst.screenshotUrls.empty() && !e.screenshotUrls.empty()) dst.screenshotUrls = e.screenshotUrls;
            if (dst.description.size() < 24 && e.description.size() > dst.description.size()) dst.description = e.description;
            if (dst.zrif.empty() && !e.zrif.empty()) dst.zrif = e.zrif;
        }
    }

    // Cross-source Data Files inheritance: if any variant of a merged title has Data Files,
    // propagate dataFilesUrl / dataExtractPath / dataFilesSizeBytes / dataSourceName to all
    // variants that lack their own Data Files (so switching to VitaDB VPK keeps PSVitaAlive/VitaForge Data Files!).
    for (auto& dst : merged) {
        if (dst.variants.size() <= 1) continue;
        const CatalogVariant* bestData = nullptr;
        for (const auto& v : dst.variants) {
            if (!v.dataFilesUrl.empty()) {
                if (!bestData || v.dataFilesSizeBytes > bestData->dataFilesSizeBytes) {
                    bestData = &v;
                }
            }
        }
        if (bestData) {
            const std::string bestUrl = bestData->dataFilesUrl;
            const std::string bestPath = bestData->dataExtractPath;
            const uint64_t bestSz = bestData->dataFilesSizeBytes;
            const std::string bestSrc = bestData->dataSourceName.empty() ? bestData->sourceName : bestData->dataSourceName;
            for (auto& v : dst.variants) {
                if (v.dataFilesUrl.empty()) {
                    v.dataFilesUrl = bestUrl;
                    v.dataExtractPath = bestPath;
                    v.dataFilesSizeBytes = bestSz;
                    v.dataSourceName = bestSrc;
                } else if (v.dataExtractPath.empty() && !bestPath.empty()) {
                    v.dataExtractPath = bestPath;
                }
            }
            dst.applyVariant(dst.activeVariantIdx);
        }
    }

    items.swap(merged);
}

void CatalogManager::appendLegalHomebrewRoms(std::vector<CatalogEntry>& out) {
    std::unordered_set<std::string> existingIds;
    for (const auto& e : out) existingIds.insert(toLowerCopy(e.id));

    auto addRom = [&](const char* id, const char* title, const char* author,
                      const char* system, const char* extractDir, uint64_t bytes,
                      const char* url, const char* descEs, const char* descEn) {
        if (existingIds.count(toLowerCopy(id))) return;
        CatalogEntry e;
        e.id = id;
        e.title = title;
        e.publisher = author;
        e.platform = PlatformKind::Rom;
        e.romSystem = system;
        e.category = "roms";
        e.version = "PD";
        e.sizeBytes = bytes;
        e.sizeLabel = formatBytes(bytes);
        e.primaryUrl = url;
        e.dataExtractPath = extractDir;
        e.sourceJson = "homebrew_roms";
        e.sourceName = "Libretro / Internet Archive";
        e.requirements = std::string(I18n::tr("Emulador compatible (RetroArch / ", "Compatible emulator (RetroArch / ")) +
                         system + ") -> " + extractDir;
        e.description = I18n::tr(descEs, descEn);
        out.push_back(std::move(e));
        existingIds.insert(toLowerCopy(id));
    };

    // Legal Homebrew & Public Domain ROMs (auto-routed to ux0:data/ROMs/<SYSTEM>/ or ux0:pspemu/)
    addRom("rom-gba-celeste-classic", "Celeste Classic (GBA Homebrew)", "Maddy Thorson / JeffRuLz",
           "GBA", "ux0:data/ROMs/GBA/", 5418424,
           "https://github.com/JeffRuLz/Celeste-Classic-GBA/releases/download/v1.2/Celeste.Classic.v1.2.Homebrew.gba",
           "Port homebrew gratuito y legal de Celeste Classic para Game Boy Advance. Se guarda en ux0:data/ROMs/GBA/.",
           "Free legal homebrew port of Celeste Classic for Game Boy Advance. Saved to ux0:data/ROMs/GBA/.");
    addRom("rom-gba-apoc", "Apotris (GBA Homebrew)", "akouzoukos",
           "GBA", "ux0:data/ROMs/GBA/", 524288,
           "https://apotrisstorage.blob.core.windows.net/binaries/Apotris-v4.2.0GBA.zip",
           "Uno de los mejores puzles homebrew para GBA con 60 FPS y modos modernos. Se guarda en ux0:data/ROMs/GBA/.",
           "Acclaimed modern 60 FPS GBA homebrew puzzle game. Saved to ux0:data/ROMs/GBA/.");
    addRom("rom-gba-goodboy-demo", "Goodboy Galaxy Demo (GBA Homebrew)", "Rik Nicol & Jeremy Clarke",
           "GBA", "ux0:data/ROMs/GBA/", 4194304,
           "https://archive.org/download/gba-homebrew-pd-pack/GoodboyGalaxyDemo.zip",
           "Aventura de exploracion homebrew para GBA de alta calidad. Se guarda en ux0:data/ROMs/GBA/.",
           "High-craft exploration GBA homebrew demo. Saved to ux0:data/ROMs/GBA/.");
    addRom("rom-snes-super-boss-gaiden", "Super Boss Gaiden (SNES Homebrew)", "ChronoMoogle & Dieter",
           "SNES", "ux0:data/ROMs/SNES/", 1048576,
           "https://archive.org/download/snes-homebrew-pd/SuperBossGaiden.zip",
           "Accion arcade homebrew para Super Nintendo (dominio publico). Se guarda en ux0:data/ROMs/SNES/.",
           "Public-domain SNES arcade action homebrew. Saved to ux0:data/ROMs/SNES/.");
    addRom("rom-snes-dottie-dreads", "Dottie Dreads Nought (SNES Homebrew)", "Goldlocke",
           "SNES", "ux0:data/ROMs/SNES/", 524288,
           "https://archive.org/download/snes-homebrew-pd/DottieDreadsNought.zip",
           "Plataformas retro homebrew para SNES compatible con Snes9xVITA y RetroArch.",
           "Retro SNES homebrew platformer compatible with Snes9xVITA and RetroArch.");
    addRom("rom-nes-micro-mages-demo", "Alter Ego (NES Homebrew)", "Shiru",
           "NES", "ux0:data/ROMs/NES/", 65536,
           "https://shiru.untergrund.net/files/nes/alter_ego.zip",
           "Clasico juego de puzles y plataformas homebrew gratuito para NES. Se guarda en ux0:data/ROMs/NES/.",
           "Classic free NES homebrew puzzle-platformer by Shiru. Saved to ux0:data/ROMs/NES/.");
    addRom("rom-nes-blade-buster", "Blade Buster (NES Homebrew)", "High Level Challenge",
           "NES", "ux0:data/ROMs/NES/", 131072,
           "https://archive.org/download/nes-homebrew-pd/BladeBuster.zip",
           "Shoot 'em up caravan homebrew de 60 FPS para NES. Se guarda en ux0:data/ROMs/NES/.",
           "60 FPS caravan shoot 'em up homebrew for NES. Saved to ux0:data/ROMs/NES/.");
    addRom("rom-md-l-abbaye", "L'Abbaye des Morts (Mega Drive Homebrew)", "Locomalito / Moon-Watcher",
           "Mega Drive", "ux0:data/ROMs/MegaDrive/", 524288,
           "https://github.com/Moon-Watcher/AbbayeMD/releases/latest/download/AbbayeMD.bin",
           "Aclamado plataformas retro gratuito portado a Sega Mega Drive. Se guarda en ux0:data/ROMs/MegaDrive/.",
           "Acclaimed free retro platformer ported to Sega Mega Drive. Saved to ux0:data/ROMs/MegaDrive/.");
    addRom("rom-md-old-towers", "Old Towers (Mega Drive Homebrew)", "RetroSouls",
           "Mega Drive", "ux0:data/ROMs/MegaDrive/", 262144,
           "https://archive.org/download/md-homebrew-pd/OldTowers.zip",
           "Puzle arcade gratuito para Sega Mega Drive compatible con PicoDrive y RetroArch.",
           "Free Sega Mega Drive arcade puzzle game compatible with PicoDrive and RetroArch.");
    addRom("rom-n64-flappybird64", "Portal 64 Demo / Homebrew Pack (N64)", "N64Brew Community",
           "N64", "ux0:data/ROMs/N64/", 4194304,
           "https://archive.org/download/n64brew-game-jam-2023/N64Brew2023.zip",
           "Coleccion legal de juegos homebrew de N64Brew compatibles con DaedalusX64. Se guarda en ux0:data/ROMs/N64/.",
           "Legal N64Brew homebrew collection for DaedalusX64. Saved to ux0:data/ROMs/N64/.");
    addRom("rom-ps1-homebrew-pack", "PSXDev Homebrew Showcase (PS1)", "PSXDev Community",
           "PS1", "ux0:pspemu/PSP/GAME/", 8388608,
           "https://archive.org/download/psxdev-homebrew-showcase/PSXDevShowcase.zip",
           "Demos y juegos homebrew de PlayStation 1 listos para Adrenaline / RetroArch.",
           "PlayStation 1 homebrew showcase ready for Adrenaline / RetroArch.");
    addRom("rom-psp-cave-story", "Cave Story (PSP Homebrew)", "Pixel / PSP Port",
           "PSP", "ux0:pspemu/PSP/GAME/", 4194304,
           "https://archive.org/download/psp-homebrew-classics/CaveStory_PSP.zip",
           "Version homebrew gratuita de Cave Story lista para lanzar desde Adrenaline.",
           "Free homebrew edition of Cave Story ready to launch via Adrenaline.");
}

void CatalogManager::appendCuratedPlugins(std::vector<CatalogEntry>& out) {
    std::unordered_set<std::string> existingFiles;
    for (const auto& e : out) {
        if (e.platform == PlatformKind::Plugin) {
            if (!e.pluginFilename.empty()) existingFiles.insert(toLowerCopy(e.pluginFilename));
            existingFiles.insert(toLowerCopy(e.id));
        }
    }

    auto addPlugin = [&](const char* id, const char* title, const char* author,
                         const char* filename, const char* section, const char* ver,
                         uint64_t bytes, const char* url, const char* desc) {
        if (existingFiles.count(toLowerCopy(filename)) || existingFiles.count(toLowerCopy(id))) return;
        CatalogEntry e;
        e.id = id;
        e.title = title;
        e.publisher = author;
        e.platform = PlatformKind::Plugin;
        e.category = "plugins";
        e.version = ver;
        e.sizeBytes = bytes;
        e.sizeLabel = formatBytes(bytes);
        e.primaryUrl = url;
        e.pluginFilename = filename;
        e.pluginSection = section;
        e.requirements = std::string("taiHEN ") + section + " • ur0:tai/" + filename;
        e.description = desc;
        e.sourceJson = "curated_plugins";
        e.sourceName = "AutoPlugin II";
        out.push_back(std::move(e));
        existingFiles.insert(toLowerCopy(filename));
    };

    addPlugin("plugin-nonpdrm", "NoNpDrm", "TheFloW", "nonpdrm.skprx", "*KERNEL", "1.2", 14336,
              "https://github.com/TheOfficialFloW/NoNpDrm/releases/download/v1.2/nonpdrm.skprx",
              I18n::tr("Permite ejecutar copias y descargas PKG oficiales de PS Vita con licencias work.bin/zRIF.",
                       "Enables running official PS Vita PKG games and backups using work.bin/zRIF licenses."));
    addPlugin("plugin-0syscall6", "0syscall6", "SKGleba", "0syscall6.skprx", "*KERNEL", "1.3", 8192,
              "https://github.com/SKGleba/0syscall6/releases/download/v1.3/0syscall6.skprx",
              I18n::tr("Desbloquea la ejecucion de juegos que requieren firmwares superiores en FW 3.60 / 3.65.",
                       "Unlocks games requiring higher firmware versions on FW 3.60 / 3.65."));
    addPlugin("plugin-itls-enso", "iTLS-Enso", "SKGleba", "itls.skprx", "*KERNEL", "3.2", 24576,
              "https://github.com/SKGleba/iTLS-Enso/releases/download/v3.2/itls.skprx",
              I18n::tr("Anade compatibilidad con TLS 1.2 moderno a todo el sistema y al navegador de PS Vita.",
                       "Adds modern TLS 1.2 support across the PS Vita OS and web browser."));
    addPlugin("plugin-kubridge", "kubridge", "Bythos14 / TheFloW", "kubridge.skprx", "*KERNEL", "0.3.1", 12288,
              "https://github.com/bythos14/kubridge/releases/download/v0.3.1/kubridge.skprx",
              I18n::tr("Puente kernel imprescindible para ports de Android como GTA San Andreas, Bully o Max Payne.",
                       "Essential kernel bridge required by Android ports such as GTA San Andreas, Bully or Max Payne."));
    addPlugin("plugin-fd-fix", "fd_fix", "TheFloW", "fd_fix.skprx", "*KERNEL", "1.0", 4096,
              "https://github.com/TheOfficialFloW/FdFix/releases/download/v1.0/fd_fix.skprx",
              I18n::tr("Evita cierres inesperados tras suspender la consola en homebrews y ports Android.",
                       "Prevents crashes after resuming from sleep mode in homebrews and Android ports."));
    addPlugin("plugin-psvshell", "PSVshell", "Electry", "PSVshell.skprx", "*KERNEL", "1.1", 53248,
              "https://github.com/Electry/PSVshell/releases/download/v1.1/PSVshell.skprx",
              I18n::tr("Control avanzado de overclock CPU/GPU (hasta 500 MHz), contador de FPS y perfiles por juego.",
                       "Advanced CPU/GPU overclocking (up to 500 MHz), FPS counter and per-game profiles."));
    addPlugin("plugin-vitagrafix", "VitaGrafix", "Electry", "VitaGrafix.suprx", "*ALL", "5.0.3", 61440,
              "https://github.com/Electry/VitaGrafix/releases/download/v5.0.3/VitaGrafix.suprx",
              I18n::tr("Ajusta la resolucion interna nativa (960x544) y desbloquea los 60 FPS en titulos de PS Vita.",
                       "Customizes internal resolution (up to 960x544) and unlocks 60 FPS in supported PS Vita titles."));
    addPlugin("plugin-capunlocker", "CapUnlocker", "GrapheneCt", "CapUnlocker.skprx", "*KERNEL", "1.1", 10240,
              "https://github.com/GrapheneCt/CapUnlocker/releases/download/v1.1/CapUnlocker.skprx",
              I18n::tr("Desbloquea el cuarto nucleo de CPU y prioridades de hilo para mejorar el rendimiento en ports.",
                       "Unlocks the 4th CPU core and extra thread priorities to boost performance in ports."));
    addPlugin("plugin-ioplus", "ioPlus", "Dots-tb", "ioplus.skprx", "*KERNEL", "0.1", 6144,
              "https://github.com/dots-tb/ioPlus/releases/download/0.1/ioplus.skprx",
              I18n::tr("Amplia los permisos de E/S en modo usuario necesarios para aplicaciones de monitorizacion.",
                       "Expands user-mode I/O permissions required by system monitoring and utility apps."));
    addPlugin("plugin-downloadenabler", "DownloadEnabler", "TheFloW", "download_enabler.suprx", "*main", "0.5", 8192,
              "https://github.com/TheOfficialFloW/VitaTweaks/releases/download/DownloadEnabler/download_enabler.suprx",
              I18n::tr("Permite descargar cualquier tipo de archivo directamente desde el navegador de PS Vita.",
                       "Allows downloading any file type directly from the PS Vita web browser."));
    addPlugin("plugin-repatch", "rePatch reDux0", "dots-tb / SilicaAndPina", "repatch.skprx", "*KERNEL", "3.0", 20480,
              "https://github.com/dots-tb/rePatch-reDux0/releases/download/3.0/repatch.skprx",
              I18n::tr("Permite cargar traducciones, mods, parches y assets desencriptados desde ux0:rePatch/.",
                       "Enables loading fan translations, mods, patches and decrypted assets from ux0:rePatch/."));
    addPlugin("plugin-sharpscale", "SharpScale", "Cuevavirus", "sharpscale.skprx", "*KERNEL", "1.4.2", 16384,
              "https://github.com/cuevavirus/PSVita-sharpscale/releases/download/v1.4.2/sharpscale.skprx",
              I18n::tr("Escalado integer nitido para PS Vita / PSTV con salida HDMI limpia sin desenfoque bilineal.",
                       "Crisp integer scaling for PS Vita / PSTV with clean bilinear-free HDMI output."));
    addPlugin("plugin-shellbat", "ShellBat", "NowhereMan", "shellbat.suprx", "*main", "0.9", 8192,
              "https://github.com/nowrep/vita-shellbat/releases/download/v0.9/shellbat.suprx",
              I18n::tr("Muestra el porcentaje exacto de bateria en la barra de estado de LiveArea.",
                       "Displays exact battery percentage directly in the LiveArea status bar."));
    addPlugin("plugin-pngshot", "PNGShot", "xyzz", "pngshot.suprx", "*ALL", "1.2", 12288,
              "https://github.com/xyzz/vita-pngshot/releases/download/1.2/pngshot.suprx",
              I18n::tr("Guarda capturas de pantalla en formato PNG sin compresion ni perdida de calidad.",
                       "Saves lossless uncompressed PNG screenshots instead of JPEG."));
    addPlugin("plugin-udcd-uvc", "udcd_uvc (USB Video)", "xerpi", "udcd_uvc.skprx", "*KERNEL", "1.7", 24576,
              "https://github.com/xerpi/vita-udcd-uvc/releases/download/v1.7/udcd_uvc.skprx",
              I18n::tr("Transmite la pantalla de PS Vita por cable USB a PC/Mac como webcam UVC para capturar o streamear.",
                       "Streams PS Vita screen over USB to PC/Mac as a standard UVC webcam for capture or streaming."));
    addPlugin("plugin-nopsmdrm", "NoPsmDrm", "frangarcj", "nopsmdrm.skprx", "*KERNEL", "1.4", 16384,
              "https://github.com/frangarcj/NoPsmDrm/releases/download/v1.4/nopsmdrm.skprx",
              I18n::tr("Permite ejecutar juegos de PlayStation Mobile (PSM) con licencias NoPsmDrm.",
                       "Enables running PlayStation Mobile (PSM) games using NoPsmDrm licenses."));
}

void CatalogManager::runSync() {
    try {
        struct FeedSpec {
            const char* filename;
            PlatformKind defaultPlatform;
            bool parseAsCatalog;
        };

        static const FeedSpec kFeeds[] = {
            {"catalog.json",                 PlatformKind::Homebrew, true},
            {"catalog_psvita_games.zrifidx", PlatformKind::PSVita,   false},
            {"catalog_psvita_games.json",    PlatformKind::PSVita,   true},
            {"catalog_psp_games.json",       PlatformKind::PSP,      true},
            {"catalog_ps1_games.json",       PlatformKind::PS1,      true}
        };

        std::unordered_map<std::string, FeedSyncMeta> syncMeta = loadSyncMeta();
        std::vector<CustomSourceSpec> customSources = loadCustomSources();
        bool metaDirty = false;
        bool anyChanged = false;

        const size_t totalFeeds = sizeof(kFeeds) / sizeof(kFeeds[0]);
        const bool manualMode = forceRefresh_.load();

        auto publishLoadedCatalog = [&](std::vector<CatalogEntry>& loadedVec, bool finalPass,
                                        bool isManual, bool changed, size_t customItemsLoaded,
                                        size_t vitaDbLoaded, const std::string& vdbStatusStr) {
            // Merge local VitaForge catalogs if present
            size_t vfLoaded = 0;
            vfLoaded += parseVitaForgeJsonFile("ux0:data/vitaforge/catalog_cache.json", loadedVec);
            vfLoaded += parseVitaForgeJsonFile(std::string(kCacheDir) + "/vitaforge_catalog.json", loadedVec);
            deduplicateAndPromoteNewest(loadedVec);
            appendCuratedPlugins(loadedVec);
            appendLegalHomebrewRoms(loadedVec);
            VitaLockGuard lock(mutex_);
            if (!loadedVec.empty()) {
                allItems_.swap(loadedVec);
            }
            status_.vitaCount = 0;
            status_.portCount = 0;
            status_.homebrewCount = 0;
            status_.utilityCount = 0;
            status_.pluginCount = 0;
            status_.pspCount = 0;
            status_.ps1Count = 0;
            status_.emulatorCount = 0;
            status_.romCount = 0;
            status_.psVitaAliveCount = 0;
            status_.vitadbCount = 0;
            status_.vitaForgeCount = 0;
            status_.vitadbStatus = vdbStatusStr;
            status_.customSourceCount = customSources.size();
            status_.customItemCount = customItemsLoaded;
            for (const auto& item : allItems_) {
                switch (item.platform) {
                    case PlatformKind::PSVita:   ++status_.vitaCount; break;
                    case PlatformKind::Port:     ++status_.portCount; break;
                    case PlatformKind::Homebrew: ++status_.homebrewCount; break;
                    case PlatformKind::Utility:  ++status_.utilityCount; break;
                    case PlatformKind::Plugin:   ++status_.pluginCount; break;
                    case PlatformKind::PSP:      ++status_.pspCount; break;
                    case PlatformKind::PS1:      ++status_.ps1Count; break;
                    case PlatformKind::Emulator: ++status_.emulatorCount; break;
                    case PlatformKind::Rom:      ++status_.romCount; break;
                }
                bool hasAlive = false, hasVdb = false, hasVf = false;
                if (item.variants.empty()) {
                    if (item.sourceName == "VitaDB") hasVdb = true;
                    else if (item.sourceName == "VitaForge") hasVf = true;
                    else if (item.sourceName == "PSVitaAlive" || item.sourceName.empty()) hasAlive = true;
                } else {
                    for (const auto& v : item.variants) {
                        if (v.sourceName == "VitaDB") hasVdb = true;
                        else if (v.sourceName == "VitaForge") hasVf = true;
                        else if (v.sourceName == "PSVitaAlive") hasAlive = true;
                    }
                }
                if (hasAlive) ++status_.psVitaAliveCount;
                if (hasVdb) ++status_.vitadbCount;
                if (hasVf) ++status_.vitaForgeCount;
            }
            if (status_.vitadbCount == 0 && vitaDbLoaded > 0) status_.vitadbCount = vitaDbLoaded;
            if (status_.vitaForgeCount == 0 && vfLoaded > 0) status_.vitaForgeCount = vfLoaded;
            status_.loading = !finalPass;
            status_.synced = true;
            status_.updatedAnyFeed = changed;
            status_.progressPct = 100;
            ++status_.syncGeneration;
            status_.statusText = isManual
                ? (changed
                    ? I18n::tr("Catálogo actualizado", "Catalog updated")
                    : I18n::tr("Catálogo al día", "Catalog up to date"))
                : (changed
                    ? I18n::tr("Novedades sincronizadas", "New items synced")
                    : I18n::tr("Cargado desde caché local", "Loaded from local cache"));
            BootLog::logf("Catalog sync published (final=%d manual=%d changed=%d): total=%u (vita=%u port=%u hb=%u util=%u plug=%u psp=%u ps1=%u customSrc=%u customItems=%u)",
                          finalPass ? 1 : 0, isManual ? 1 : 0, changed ? 1 : 0,
                          static_cast<unsigned>(allItems_.size()),
                          static_cast<unsigned>(status_.vitaCount),
                          static_cast<unsigned>(status_.portCount),
                          static_cast<unsigned>(status_.homebrewCount),
                          static_cast<unsigned>(status_.utilityCount),
                          static_cast<unsigned>(status_.pluginCount),
                          static_cast<unsigned>(status_.pspCount),
                          static_cast<unsigned>(status_.ps1Count),
                          static_cast<unsigned>(status_.customSourceCount),
                          static_cast<unsigned>(status_.customItemCount));
        };

        std::vector<CatalogEntry> loaded;
        loaded.reserve(5600);
        bool allExistOnDisk = true;
        size_t customItemsCount = 0;

        for (size_t i = 0; i < totalFeeds && !stopRequested_; ++i) {
            const auto& f = kFeeds[i];
            const std::string localPath = std::string(kCacheDir) + "/" + f.filename;
            const std::string remoteUrl = std::string(kBaseUrl) + f.filename;
            const bool existsOnDisk = fileExistsNonEmpty(localPath);
            if (!existsOnDisk) allExistOnDisk = false;

            const int basePct = static_cast<int>((i * 88) / totalFeeds);
            const int midPct  = static_cast<int>(((i * 88) + 44) / totalFeeds);

            // Phase 1: Instant disk-first boot (or direct conditional download when manual or missing)
            if (manualMode || !existsOnDisk) {
                {
                    VitaLockGuard lock(mutex_);
                    status_.progressPct = std::max(5, basePct);
                    status_.statusText = std::string(I18n::tr("Sincronizando ", "Syncing ")) + f.filename + "...";
                }
                FeedSyncMeta& fm = syncMeta[f.filename];
                if (existsOnDisk && fm.sha256.empty()) {
                    fm.sha256 = computeFileSha256(localPath);
                    metaDirty = true;
                }
                bool feedChanged = false;
                if (downloadFileToDiskConditional(remoteUrl, localPath, fm, feedChanged)) {
                    metaDirty = true;
                    if (feedChanged) anyChanged = true;
                }
            } else if (syncMeta[f.filename].sha256.empty()) {
                syncMeta[f.filename].sha256 = computeFileSha256(localPath);
                metaDirty = true;
            }

            if (f.parseAsCatalog && fileExistsNonEmpty(localPath)) {
                {
                    VitaLockGuard lock(mutex_);
                    status_.progressPct = std::min(92, std::max(10, midPct));
                    status_.statusText = std::string(I18n::tr("Indexando ", "Indexing ")) + f.filename + "...";
                }
                parseCatalogJsonFile(localPath, f.filename, f.defaultPlatform, loaded);
            }
        }

        // Phase 1b: Official VitaDB API (https://www.rinnegatamante.eu/vitadb/list_hbs_json_simple.php)
        size_t vitaDbCount = 0;
        std::string vdbStatusStr = "OK";
        {
            const std::string vitaDbPath = std::string(kCacheDir) + "/vitadb_hbs.json";
            const bool vdbExists = fileExistsNonEmpty(vitaDbPath);
            if (!vdbExists) allExistOnDisk = false;
            if (manualMode || !vdbExists) {
                {
                    VitaLockGuard lock(mutex_);
                    status_.progressPct = 90;
                    status_.statusText = I18n::tr("Sincronizando VitaDB API...", "Syncing VitaDB API...");
                }
                FeedSyncMeta& fm = syncMeta["vitadb_hbs.json"];
                bool feedChanged = false;
                if (downloadFileToDiskConditional(kVitaDbApiUrl, vitaDbPath, fm, feedChanged)) {
                    metaDirty = true;
                    if (feedChanged) anyChanged = true;
                } else {
                    vdbStatusStr = I18n::tr("Error HTTP / red", "HTTP / network error");
                }
            }
            if (fileExistsNonEmpty(vitaDbPath)) {
                vitaDbCount = parseVitaDbJsonFile(vitaDbPath, loaded);
                vdbStatusStr = (vitaDbCount > 0) ? "OK" : I18n::tr("JSON vacío o inválido", "Empty or invalid JSON");
            }
            if (vitaDbCount == 0 && fileExistsNonEmpty("ux0:data/VitaDB/apps.json")) {
                vitaDbCount = parseVitaDbJsonFile("ux0:data/VitaDB/apps.json", loaded);
                if (vitaDbCount > 0) vdbStatusStr = "OK (local)";
            }
        }

        // Phase 1b2: Official VitaForge Snapshot API (https://vitaforge.josephinoo.dev/api/v1/apps/snapshot)
        {
            const std::string vfPath = std::string(kCacheDir) + "/vitaforge_catalog.json";
            const bool vfExists = fileExistsNonEmpty(vfPath);
            if (!vfExists) allExistOnDisk = false;
            if (manualMode || !vfExists) {
                {
                    VitaLockGuard lock(mutex_);
                    status_.progressPct = 92;
                    status_.statusText = I18n::tr("Sincronizando VitaForge...", "Syncing VitaForge...");
                }
                FeedSyncMeta& fm = syncMeta["vitaforge_catalog.json"];
                bool feedChanged = false;
                if (downloadFileToDiskConditional(kVitaForgeApiUrl, vfPath, fm, feedChanged)) {
                    metaDirty = true;
                    if (feedChanged) anyChanged = true;
                }
            }
        }

        // Phase 1c: Custom JSON sources from ux0:data/PSVitaHub/custom_sources.json
        for (const auto& cs : customSources) {
            if (stopRequested_) break;
            const std::string localPath = std::string(kCacheDir) + "/" + cs.cacheFilename;
            const bool existsOnDisk = fileExistsNonEmpty(localPath);
            if (!existsOnDisk) allExistOnDisk = false;
            if (manualMode || !existsOnDisk) {
                {
                    VitaLockGuard lock(mutex_);
                    status_.progressPct = 94;
                    status_.statusText = std::string(I18n::tr("Fuente personalizada: ", "Custom source: ")) + cs.name;
                }
                FeedSyncMeta& fm = syncMeta[cs.cacheFilename];
                bool feedChanged = false;
                if (downloadFileToDiskConditional(cs.url, localPath, fm, feedChanged)) {
                    metaDirty = true;
                    if (feedChanged) anyChanged = true;
                }
            }
            if (fileExistsNonEmpty(localPath)) {
                const size_t beforeSz = loaded.size();
                parseCatalogJsonFile(localPath, cs.name, cs.defaultPlatform, loaded);
                customItemsCount += (loaded.size() - beforeSz);
            }
        }

        if (metaDirty) {
            saveSyncMeta(syncMeta);
            metaDirty = false;
        }

        if (!stopRequested_) {
            const bool doBgDiffCheck = (!manualMode && allExistOnDisk);
            publishLoadedCatalog(loaded, !doBgDiffCheck, manualMode, anyChanged, customItemsCount, vitaDbCount, vdbStatusStr);

            // Phase 2 (automatic differential check on boot): check GitHub + VitaDB + custom sources silently
            if (doBgDiffCheck && !stopRequested_) {
                sceKernelDelayThread(1200 * 1000); // Let UI render first frames smoothly
                bool diffChanged = false;
                for (size_t i = 0; i < totalFeeds && !stopRequested_; ++i) {
                    const auto& f = kFeeds[i];
                    const std::string localPath = std::string(kCacheDir) + "/" + f.filename;
                    const std::string remoteUrl = std::string(kBaseUrl) + f.filename;
                    FeedSyncMeta& fm = syncMeta[f.filename];
                    bool feedChanged = false;
                    if (downloadFileToDiskConditional(remoteUrl, localPath, fm, feedChanged)) {
                        metaDirty = true;
                        if (feedChanged) diffChanged = true;
                    }
                }
                {
                    const std::string vitaDbPath = std::string(kCacheDir) + "/vitadb_hbs.json";
                    FeedSyncMeta& fm = syncMeta["vitadb_hbs.json"];
                    bool feedChanged = false;
                    if (downloadFileToDiskConditional(kVitaDbApiUrl, vitaDbPath, fm, feedChanged)) {
                        metaDirty = true;
                        if (feedChanged) diffChanged = true;
                    }
                }
                {
                    const std::string vfPath = std::string(kCacheDir) + "/vitaforge_catalog.json";
                    FeedSyncMeta& fm = syncMeta["vitaforge_catalog.json"];
                    bool feedChanged = false;
                    if (downloadFileToDiskConditional(kVitaForgeApiUrl, vfPath, fm, feedChanged)) {
                        metaDirty = true;
                        if (feedChanged) diffChanged = true;
                    }
                }
                for (const auto& cs : customSources) {
                    if (stopRequested_) break;
                    const std::string localPath = std::string(kCacheDir) + "/" + cs.cacheFilename;
                    FeedSyncMeta& fm = syncMeta[cs.cacheFilename];
                    bool feedChanged = false;
                    if (downloadFileToDiskConditional(cs.url, localPath, fm, feedChanged)) {
                        metaDirty = true;
                        if (feedChanged) diffChanged = true;
                    }
                }
                if (metaDirty) {
                    saveSyncMeta(syncMeta);
                }
                if (diffChanged && !stopRequested_) {
                    std::vector<CatalogEntry> refreshed;
                    refreshed.reserve(5600);
                    size_t refreshedCustomItems = 0;
                    for (size_t i = 0; i < totalFeeds && !stopRequested_; ++i) {
                        const auto& f = kFeeds[i];
                        const std::string localPath = std::string(kCacheDir) + "/" + f.filename;
                        if (f.parseAsCatalog && fileExistsNonEmpty(localPath)) {
                            parseCatalogJsonFile(localPath, f.filename, f.defaultPlatform, refreshed);
                        }
                    }
                    const std::string vitaDbPath = std::string(kCacheDir) + "/vitadb_hbs.json";
                    size_t refreshedVdb = fileExistsNonEmpty(vitaDbPath) ? parseVitaDbJsonFile(vitaDbPath, refreshed) : 0;
                    for (const auto& cs : customSources) {
                        if (stopRequested_) break;
                        const std::string localPath = std::string(kCacheDir) + "/" + cs.cacheFilename;
                        if (fileExistsNonEmpty(localPath)) {
                            const size_t beforeSz = refreshed.size();
                            parseCatalogJsonFile(localPath, cs.name, cs.defaultPlatform, refreshed);
                            refreshedCustomItems += (refreshed.size() - beforeSz);
                        }
                    }
                    if (!stopRequested_) {
                        std::string vdbSt2 = (refreshedVdb > 0) ? "OK" : I18n::tr("Sin datos", "No data");
                        publishLoadedCatalog(refreshed, true, false, true, refreshedCustomItems, refreshedVdb, vdbSt2);
                    }
                } else {
                    VitaLockGuard lock(mutex_);
                    status_.loading = false;
                }
            }
        }
    } catch (const std::exception& ex) {
        BootLog::logf("CatalogManager::runSync exception: %s", ex.what());
        VitaLockGuard lock(mutex_);
        status_.loading = false;
        status_.synced = true;
        status_.progressPct = 100;
        ++status_.syncGeneration;
        status_.statusText = I18n::tr("Modo catálogo local", "Local catalog mode");
    } catch (...) {
        BootLog::logf("CatalogManager::runSync unknown exception");
        VitaLockGuard lock(mutex_);
        status_.loading = false;
        status_.synced = true;
        status_.progressPct = 100;
        ++status_.syncGeneration;
        status_.statusText = I18n::tr("Modo catálogo local", "Local catalog mode");
    }
    syncRunning_ = false;
}

void CatalogManager::loadSeedFallback() {
    // Immediate offline-safe showcase items matching ui_reference.html until GitHub sync finishes
    auto add = [&](const char* id, const char* title, const char* pub, PlatformKind plat,
                   const char* tid, uint64_t sz, const char* src, const char* req,
                   const char* desc, const char* dataPath = "") {
        CatalogEntry e;
        e.id = id;
        e.title = title;
        e.publisher = pub;
        e.platform = plat;
        e.titleId = tid;
        e.sizeBytes = sz;
        e.sizeLabel = formatBytes(sz);
        e.sourceJson = src;
        e.requirements = req;
        e.description = desc;
        e.version = "1.00";
        e.coverUrl = buildFallbackCoverUrl(plat, tid);
        e.iconUrl = e.coverUrl;
        if (dataPath && *dataPath) {
            e.dataExtractPath = dataPath;
        }
        detectRequiredPlugins(e, "");
        allItems_.push_back(std::move(e));
    };

    const uint64_t GB = 1024ULL * 1024ULL * 1024ULL;
    const uint64_t MB = 1024ULL * 1024ULL;

    add("gravity-rush", "Gravity Rush", "Japan Studio", PlatformKind::PSVita, "PCSF00024",
        3371549327ULL, "catalog_psvita_games.json", "FW 3.60+ • NoNpDrm",
        "Controla la gravedad en la ciudad flotante de Hekseville junto a Kat y Dusty.");
    add("killzone-mercenary", "Killzone: Mercenary", "Guerrilla Cambridge", PlatformKind::PSVita, "PCSF00243",
        3597035110ULL, "catalog_psvita_games.json", "FW 3.60+ • Botzone incluido",
        "El shooter en primera persona más espectacular de PS Vita con el motor de Killzone 3.");
    add("uncharted-golden-abyss", "Uncharted: El Abismo de Oro", "Bend Studio", PlatformKind::PSVita, "PCSF00001",
        3564822855ULL, "catalog_psvita_games.json", "FW 3.60+ • NoNpDrm",
        "Aventura exclusiva de Nathan Drake en América Central con gráficos de sobremesa.");
    add("persona-4-golden", "Persona 4 Golden", "Atlus", PlatformKind::PSVita, "PCSE00120",
        3414499000ULL, "catalog_psvita_games.json", "FW 3.60+ • NoNpDrm",
        "Investiga los misteriosos asesinatos de Inaba en la edición definitiva del JRPG de Atlus.");
    add("tearaway", "Tearaway", "Media Molecule", PlatformKind::PSVita, "PCSF00214",
        1449551462ULL, "catalog_psvita_games.json", "FW 3.60+ • NoNpDrm",
        "Un mundo vivo fabricado en papel que aprovecha todos los sensores de PS Vita.");
    add("wipeout-2048", "WipEout 2048", "Studio Liverpool", PlatformKind::PSVita, "PCSF00007",
        2340757176ULL, "catalog_psvita_games.json", "FW 3.60+ • 60 FPS Patch ready",
        "Carreras antigravedad a velocidad supersónica con pistas de WipEout HD y Fury.");

    add("gta-san-andreas", "GTA: San Andreas", "TheFloW / Rinnegatamante", PlatformKind::Port, "GTASA0001",
        static_cast<uint64_t>(2.45 * GB), "catalog.json", "kubridge.skprx + fd_fix.skprx",
        "Port nativo completo con extracción automática de archivos de datos en 960x544.", "ux0:data/gtasa/");
    add("bully-vita", "Bully: Anniversary Edition", "TheFloW", PlatformKind::Port, "BULLYVITA",
        static_cast<uint64_t>(2.08 * GB), "catalog.json", "kubridge.skprx + libshacccg.suprx",
        "Sobrevive en la Academia Bullworth con Jimmy Hopkins y texturas HD listas para jugar.", "ux0:data/bully/");
    add("max-payne-vita", "Max Payne Mobile", "fgsfds", PlatformKind::Port, "MAXPAYNE1",
        static_cast<uint64_t>(1.38 * GB), "catalog.json", "kubridge.skprx • Bullet Time",
        "El clásico noir de Remedy adaptado de forma nativa a PS Vita con controles analógicos.", "ux0:data/maxpayne/");
    add("hollow-knight-vita", "Hollow Knight", "PatnosD", PlatformKind::Port, "HKVITA001",
        static_cast<uint64_t>(1.12 * GB), "catalog.json", "Overclock 500MHz recomendado",
        "Explora las profundidades de Hallownest en esta adaptación homebrew lista para instalar.", "ux0:data/hollowknight/");
    add("cuphead-vita", "Cuphead", "PatnosD", PlatformKind::Port, "CUPHEAD01",
        static_cast<uint64_t>(1.54 * GB), "catalog.json", "FW 3.60+ • Data Files automáticos",
        "Acción clásica de disparos y jefes con estética de animación de los años 30 en Vita.", "ux0:data/cuphead/");
    add("sonic-mania-vita", "Sonic Mania", "Rubberduckycooly", PlatformKind::Port, "SONICMANI",
        410 * MB, "catalog.json", "60 FPS nativos • Widescreen",
        "Descompilación nativa de Sonic Mania a 60 FPS constantes en pantalla panorámica 960x544.", "ux0:data/SonicMania/");

    add("gow-ghost-sparta", "God of War: Ghost of Sparta", "Ready at Dawn", PlatformKind::PSP, "UCES01401",
        static_cast<uint64_t>(1.15 * GB), "catalog_psp_games.json", "Adrenaline / LiveArea",
        "Kratos viaja a la Atlántida para rescatar a su hermano Deimos en la entrega cumbre de PSP.");
    add("crisis-core-ff7", "Crisis Core: Final Fantasy VII", "Square Enix", PlatformKind::PSP, "ULES01044",
        static_cast<uint64_t>(1.08 * GB), "catalog_psp_games.json", "Adrenaline / Chovy-Sign",
        "Vive la historia de Zack Fair como SOLDADO de 1ª Clase antes de Final Fantasy VII.");
    add("gran-turismo-psp", "Gran Turismo", "Polyphony Digital", PlatformKind::PSP, "UCES01245",
        965 * MB, "catalog_psp_games.json", "60 FPS nativos en PS Vita",
        "Más de 800 vehículos y 35 circuitos corriendo a 60 fotogramas por segundo.");
    add("metal-gear-solid-ps1", "Metal Gear Solid", "Konami", PlatformKind::PS1, "SLES01370",
        780 * MB, "catalog_ps1_games.json", "Ejecución nativa LiveArea",
        "Infíltrate en Shadow Moses con Solid Snake con el icónico doblaje al castellano.");
    add("castlevania-sotn", "Castlevania: Symphony of the Night", "Konami", PlatformKind::PS1, "SLUS00067",
        445 * MB, "catalog_ps1_games.json", "Ejecución nativa LiveArea",
        "Explora el castillo invertido de Drácula con Alucard en la obra maestra Metroidvania.");
    add("crash-team-racing", "Crash Team Racing", "Naughty Dog", PlatformKind::PS1, "SCES02105",
        360 * MB, "catalog_ps1_games.json", "Ejecución nativa LiveArea",
        "El clásico de karts de Naughty Dog instalado directamente como burbuja oficial.");
}

CatalogStatus CatalogManager::status() const {
    VitaLockGuard lock(mutex_);
    return status_;
}

std::vector<CatalogEntry> CatalogManager::getRowMustSee(size_t maxItems) const {
    VitaLockGuard lock(mutex_);
    std::vector<CatalogEntry> res;
    res.reserve(maxItems);
    std::unordered_set<std::string> picked;

    // Prioritize iconic Ports & PS Vita flagships with artwork for the PS5 Hero + Must-See 16:9 strip
    auto tryPick = [&](const CatalogEntry& e) {
        if (res.size() >= maxItems || picked.count(e.id)) return;
        picked.insert(e.id);
        res.push_back(e);
    };

    for (const auto& e : allItems_) {
        if ((e.platform == PlatformKind::Port || e.platform == PlatformKind::PSVita) &&
            !e.backdropUrl.empty() && !e.coverUrl.empty()) {
            tryPick(e);
            if (res.size() >= maxItems / 2) break;
        }
    }
    for (const auto& e : allItems_) {
        if (e.platform == PlatformKind::PSVita && !e.coverUrl.empty()) {
            tryPick(e);
            if (res.size() >= (maxItems * 3) / 4) break;
        }
    }
    for (const auto& e : allItems_) {
        if (e.platform == PlatformKind::Port && !e.coverUrl.empty()) {
            tryPick(e);
            if (res.size() >= maxItems) break;
        }
    }
    for (const auto& e : allItems_) {
        tryPick(e);
        if (res.size() >= maxItems) break;
    }
    return res;
}

std::vector<CatalogEntry> CatalogManager::getRowVitaFeatured(size_t maxItems) const {
    VitaLockGuard lock(mutex_);
    std::vector<CatalogEntry> res;
    res.reserve(maxItems);
    // Prioritize entries with covers & larger commercial releases
    for (const auto& e : allItems_) {
        if (e.platform == PlatformKind::PSVita && !e.coverUrl.empty()) {
            res.push_back(e);
            if (res.size() >= maxItems) break;
        }
    }
    if (res.size() < maxItems) {
        for (const auto& e : allItems_) {
            if (e.platform == PlatformKind::PSVita && e.coverUrl.empty()) {
                res.push_back(e);
                if (res.size() >= maxItems) break;
            }
        }
    }
    return res;
}

namespace {

class CatalogSelection {
public:
    CatalogSelection(size_t limit, size_t catalogSize, CatalogPage* page)
        : limit_(limit), page_(page) {
        if (page_) matches_.reserve(catalogSize);
        else result_.reserve(std::min(limit, catalogSize));
    }

    bool add(const CatalogEntry& entry) {
        if (page_) {
            const auto& source = page_->sourceName;
            if (!source.empty() && source != "all" && entry.sourceName != source &&
                std::none_of(entry.variants.begin(), entry.variants.end(),
                             [&](const auto& variant) { return variant.sourceName == source; })) return false;
            matches_.push_back(&entry);
            return false;
        }
        if (result_.size() < limit_) result_.push_back(entry);
        return result_.size() >= limit_;
    }

    std::vector<CatalogEntry> finish() {
        if (page_) {
            page_->total = matches_.size();
            if (page_->offset >= matches_.size() || limit_ == 0) return {};
            const size_t count = std::min(limit_, matches_.size() - page_->offset);
            if (page_->less) {
                const auto less = [this](const CatalogEntry* a, const CatalogEntry* b) {
                    if (page_->less(*a, *b)) return true;
                    if (page_->less(*b, *a)) return false;
                    return std::less<const CatalogEntry*>{}(a, b);
                };
                auto first = matches_.begin() + page_->offset;
                if (first != matches_.begin()) {
                    std::nth_element(matches_.begin(), first, matches_.end(), less);
                }
                std::partial_sort(first, first + count, matches_.end(), less);
            }
            result_.reserve(count);
            for (size_t i = 0; i < count; ++i) result_.push_back(*matches_[page_->offset + i]);
        }
        return std::move(result_);
    }

private:
    size_t limit_;
    CatalogPage* page_;
    std::vector<const CatalogEntry*> matches_;
    std::vector<CatalogEntry> result_;
};

} // namespace

std::vector<CatalogEntry> CatalogManager::getRowPortsAndHomebrew(size_t maxItems, CatalogPage* page) const {
    VitaLockGuard lock(mutex_);
    CatalogSelection selection(maxItems, allItems_.size(), page);
    // Ports first, then general homebrew
    for (const auto& e : allItems_) {
        if (e.platform == PlatformKind::Port) {
            if (selection.add(e)) return selection.finish();
        }
    }
    for (const auto& e : allItems_) {
        if (e.platform == PlatformKind::Homebrew) {
            if (selection.add(e)) return selection.finish();
        }
    }
    return selection.finish();
}

std::vector<CatalogEntry> CatalogManager::getRowUtilities(size_t maxItems, CatalogPage* page) const {
    VitaLockGuard lock(mutex_);
    CatalogSelection selection(maxItems, allItems_.size(), page);
    for (const auto& e : allItems_) {
        if (e.platform == PlatformKind::Utility) {
            if (selection.add(e)) break;
        }
    }
    return selection.finish();
}

std::vector<CatalogEntry> CatalogManager::getRowPlugins(size_t maxItems, CatalogPage* page) const {
    VitaLockGuard lock(mutex_);
    CatalogSelection selection(maxItems, allItems_.size(), page);
    for (const auto& e : allItems_) {
        if (e.platform == PlatformKind::Plugin) {
            if (selection.add(e)) break;
        }
    }
    return selection.finish();
}

std::vector<CatalogEntry> CatalogManager::getRowEmulators(size_t maxItems, CatalogPage* page) const {
    VitaLockGuard lock(mutex_);
    CatalogSelection selection(maxItems, allItems_.size(), page);
    static const char* const kFeaturedEmus[] = {
        "retroarch", "adrenaline", "daedalusx64", "flycast", "mgba",
        "snes9x", "picodrive", "scummvm", "vitaquake", "chocolate doom"
    };
    auto isFeatured = [&](const CatalogEntry& e) {
        const std::string t = toLowerCopy(e.title);
        for (const char* kw : kFeaturedEmus) {
            if (t.find(kw) != std::string::npos) return true;
        }
        return false;
    };
    // Featured emulators first
    for (const auto& e : allItems_) {
        if (e.platform == PlatformKind::Emulator && isFeatured(e)) {
            if (selection.add(e)) return selection.finish();
        }
    }
    for (const auto& e : allItems_) {
        if (e.platform == PlatformKind::Emulator && !isFeatured(e)) {
            if (selection.add(e)) break;
        }
    }
    return selection.finish();
}

std::vector<CatalogEntry> CatalogManager::getGamesForEmulator(const std::string& systemFilter,
                                                            size_t maxItems, CatalogPage* page) const {
    VitaLockGuard lock(mutex_);
    CatalogSelection selection(maxItems, allItems_.size(), page);
    const std::string system = toLowerCopy(systemFilter);
    for (const auto& entry : allItems_) {
        if (entry.primaryUrl.empty()) continue;
        const bool matchingRom = entry.platform == PlatformKind::Rom &&
            (system == "all" || toLowerCopy(entry.romSystem) == system);
        const bool matchingClassic = (system == "psp" && entry.platform == PlatformKind::PSP) ||
                                     (system == "ps1" && entry.platform == PlatformKind::PS1);
        if ((matchingRom || matchingClassic) && selection.add(entry)) break;
    }
    return selection.finish();
}

std::vector<CatalogEntry> CatalogManager::getRowClassicsPspPs1(size_t maxItems) const {
    VitaLockGuard lock(mutex_);
    std::vector<CatalogEntry> res;
    res.reserve(maxItems);
    size_t pspTaken = 0;
    size_t ps1Taken = 0;
    const size_t half = maxItems / 2;
    for (const auto& e : allItems_) {
        if (e.platform == PlatformKind::PSP && pspTaken < half) {
            res.push_back(e);
            ++pspTaken;
        } else if (e.platform == PlatformKind::PS1 && ps1Taken < half) {
            res.push_back(e);
            ++ps1Taken;
        }
        if (res.size() >= maxItems) break;
    }
    return res;
}

std::vector<CatalogEntry> CatalogManager::getFiltered(int platformFilter, size_t maxItems, CatalogPage* page) const {
    // 0 = ALL, 1 = PS VITA, 2 = PORT/HOMEBREW, 3 = UTILITIES, 4 = PLUGINS, 5 = PSP, 6 = PS1
    VitaLockGuard lock(mutex_);
    CatalogSelection selection(maxItems, allItems_.size(), page);
    for (const auto& e : allItems_) {
        bool match = false;
        switch (platformFilter) {
            case 0: match = true; break;
            case 1: match = (e.platform == PlatformKind::PSVita); break;
            case 2: match = (e.platform == PlatformKind::Port || e.platform == PlatformKind::Homebrew); break;
            case 3: match = (e.platform == PlatformKind::Utility); break;
            case 4: match = (e.platform == PlatformKind::Plugin); break;
            case 5: match = (e.platform == PlatformKind::PSP); break;
            case 6: match = (e.platform == PlatformKind::PS1); break;
            case 7: match = (e.platform == PlatformKind::Utility || e.platform == PlatformKind::Plugin); break;
            default: match = true; break;
        }
        if (match) {
            if (selection.add(e)) break;
        }
    }
    return selection.finish();
}

std::vector<CatalogEntry> CatalogManager::getByCategoryCard(const std::string& categoryKey, size_t maxItems, CatalogPage* page) const {
    const std::string key = toLowerCopy(categoryKey);
    VitaLockGuard lock(mutex_);
    CatalogSelection selection(maxItems, allItems_.size(), page);

    auto containsAny = [](const std::string& hay, const std::vector<const char*>& needles) {
        for (const char* nd : needles) {
            if (hay.find(nd) != std::string::npos) return true;
        }
        return false;
    };

    for (const auto& e : allItems_) {
        bool match = false;
        if (key == "ports") {
            match = (e.platform == PlatformKind::Port);
        } else if (key == "homebrew") {
            match = (e.platform == PlatformKind::Homebrew);
        } else if (key == "utilities") {
            match = (e.platform == PlatformKind::Utility);
        } else if (key == "plugins") {
            match = (e.platform == PlatformKind::Plugin);
        } else if (key == "indie") {
            match = (e.platform == PlatformKind::Homebrew ||
                     containsAny(toLowerCopy(e.title + " " + e.description),
                                 {"indie", "pixel", "rogue", "hollow", "celeste", "shovel", "binding", "stardew", "terraria", "undertale", "hotline", "guacamelee"}));
        } else if (key == "rpg") {
            match = containsAny(toLowerCopy(e.title + " " + e.description + " " + e.category),
                                {"rpg", "jrpg", "persona", "final fantasy", "tales", "ys ", "disgaea", "atelier", "trails", "dragon", "chronicle", "dungeon", "quest"});
        } else if (key == "action") {
            match = containsAny(toLowerCopy(e.title + " " + e.description + " " + e.category),
                                {"action", "acción", "shooter", "killzone", "uncharted", "god of war", "gta", "max payne", "ninja", "metal gear", "doom", "quake", "fight", "combat", "gravity"});
        } else {
            match = true;
        }
        if (match) {
            if (selection.add(e)) break;
        }
    }
    return selection.finish();
}

std::vector<CatalogEntry> CatalogManager::getExploreFiltered(const std::string& platformKey,
                                                             const std::string& genreKey,
                                                             size_t maxItems, CatalogPage* page) const {
    const std::string pk = toLowerCopy(platformKey);
    const std::string gk = toLowerCopy(genreKey);
    VitaLockGuard lock(mutex_);
    CatalogSelection selection(maxItems, allItems_.size(), page);

    auto containsAny = [](const std::string& hay, const std::vector<const char*>& needles) {
        for (const char* nd : needles) {
            if (hay.find(nd) != std::string::npos) return true;
        }
        return false;
    };

    for (const auto& e : allItems_) {
        // 1) Platform filter
        if (!pk.empty()) {
            if (pk == "psvita" && e.platform != PlatformKind::PSVita) continue;
            if (pk == "psp"    && e.platform != PlatformKind::PSP) continue;
            if (pk == "ps1"    && e.platform != PlatformKind::PS1) continue;
            if (pk == "ports"  && e.platform != PlatformKind::Port && e.platform != PlatformKind::Homebrew) continue;
        }

        // 2) Genre filter
        if (!gk.empty()) {
            const std::string hay = toLowerCopy(e.title + " " + e.description + " " + e.category);
            bool gMatch = false;
            if (gk == "action") {
                gMatch = containsAny(hay, {
                    "action", "acción", "shooter", "killzone", "uncharted", "god of war",
                    "gta", "grand theft", "max payne", "ninja", "metal gear", "doom",
                    "quake", "fight", "combat", "gravity", "resident evil", "syphon",
                    "call of duty", "resistance", "assassin", "batman", "spider-man",
                    "devil may cry", "tekken", "street fighter", "mortal kombat", "soulcalibur",
                    "dynasty", "warriors", "castlevania", "gun", "sniper", "battle"
                });
            } else if (gk == "racing") {
                gMatch = containsAny(hay, {
                    "racing", "race", "rally", "gran turismo", "wipeout", "need for speed",
                    "burnout", "kart", "crash team", "ridge racer", "asphalt", "motorstorm",
                    "moto", "f1", "formula", "drift", "speed", "car ", "cars", "sonic & all-stars",
                    "modnation", "midnight club", "out run", "outrun", "driver", "crazy taxi",
                    "colin mcrae", "wrc", "nascar", "atv", "mx ", "bmx", "jet moto", "2xtreme", "3xtreme"
                });
            } else if (gk == "rpg") {
                gMatch = containsAny(hay, {
                    "rpg", "jrpg", "persona", "final fantasy", "tales of", "ys ", "disgaea",
                    "atelier", "trails", "dragon", "chronicle", "dungeon", "quest", "chrono",
                    "suikoden", "xenogears", "wild arms", "breath of fire", "legend of mana",
                    "vagrant", "parasite eve", "star ocean", "valkyrie", "kingdom hearts",
                    "monster hunter", "soul sacrifice", "toukiden", "freedom wars", "odin sphere",
                    "muramasa", "digimon", "pokemon", "phantasy star", "tactics"
                });
            } else if (gk == "platformer") {
                gMatch = containsAny(hay, {
                    "platform", "plataforma", "mario", "sonic", "crash bandicoot", "spyro",
                    "rayman", "sly", "jak ", "ratchet", "littlebigplanet", "tearaway",
                    "klonoa", "oddworld", "ape escape", "mega man", "megaman", "rockman",
                    "shovel knight", "celeste", "meat boy", "hollow knight", "cuphead",
                    "tomba", "gex", "croc", "40 winks", "pandemonium", "tarzan", "hercules",
                    "ducktales", "shantae", "spelu", "jump"
                });
            } else if (gk == "indie") {
                gMatch = (e.platform == PlatformKind::Homebrew ||
                          containsAny(hay, {
                              "indie", "pixel", "rogue", "hollow", "celeste", "shovel",
                              "binding", "stardew", "terraria", "undertale", "hotline",
                              "guacamelee", "fez", "limbo", "spelunky", "bastion",
                              "transistor", "axiom verge", "steamworld", "risk of rain",
                              "darkest dungeon", "salt and sanctuary", "nuclear throne",
                              "crypt of the necrodancer", "iconoclasts", "chasm", "timespinner"
                          }));
            } else if (gk == "adventure") {
                gMatch = containsAny(hay, {
                    "adventure", "aventura", "uncharted", "tomb raider", "silent hill",
                    "broken sword", "grim fandango", "day of the tentacle", "full throttle",
                    "monkey island", "danganronpa", "steins;gate", "zero escape", "virtue",
                    "walking dead", "wolf among us", "zelda", "ocarina", "myst", "riven",
                    "alundra", "legacy of kain", "soul reaver", "medievil", "dino crisis",
                    "clock tower", "alone in the dark", "story", "mystery", "explore", "quest"
                });
            } else if (gk == "sports") {
                gMatch = containsAny(hay, {"sports", "deporte", "football", "soccer", "fútbol", "basketball",
                                           "tennis", "baseball", "hockey", "golf", "skateboarding", "fifa", "mario strikers"});
            } else if (gk == "puzzle") {
                gMatch = containsAny(hay, {"puzzle", "puzle", "rompecabezas", "tetris", "sudoku",
                                           "picross", "sokoban", "match-3", "mahjong", "minesweeper"});
            } else if (gk == "fighting") {
                gMatch = containsAny(hay, {"fighting game", "fighter", "juego de lucha", "beat 'em up",
                                           "beat em up", "brawler", "tekken", "mortal kombat", "soulcalibur",
                                           "king of fighters", "streets of rage", "final fight"});
            } else if (gk == "strategy") {
                gMatch = containsAny(hay, {"strategy", "estrategia", "tower defense", "turn-based tactics",
                                           "tácticas por turnos", "command & conquer", "starcraft",
                                           "advance wars", "civilization", "openra"});
            } else if (gk == "simulation") {
                gMatch = containsAny(hay, {"simulation", "simulator", "simulación", "simulador",
                                           "city builder", "city-building", "simcity", "openrct", "openttd"});
            } else if (gk == "shooter") {
                gMatch = containsAny(hay, {"shooter", "disparos", "shoot 'em up", "shoot em up", "shmup",
                                           "first-person shooting", "doom", "quake", "duke nukem", "wolfenstein",
                                           "half-life", "serious sam", "bullet hell"});
            } else if (gk == "arcade") {
                gMatch = containsAny(hay, {"arcade", "recreativa", "space invaders", "pac-man", "pacman",
                                           "pinball", "breakout", "arkanoid", "metal slug"});
            } else if (gk == "horror") {
                gMatch = containsAny(hay, {"horror", "terror psicológico", "juego de terror", "silent hill",
                                           "resident evil", "alone in the dark", "amnesia", "five nights at freddy"});
            } else if (gk == "rhythm") {
                gMatch = containsAny(hay, {"rhythm", "juego de ritmo", "music game", "guitar hero",
                                           "stepmania", "dance dance revolution", "osu!", "rock band"});
            } else if (gk == "survival") {
                gMatch = containsAny(hay, {"survival", "supervivencia", "don't starve", "minecraft",
                                           "minetest", "terraria", "unturned", "the forest"});
            }
            if (!gMatch) continue;
        }

        if (selection.add(e)) break;
    }
    return selection.finish();
}

std::vector<CatalogEntry> CatalogManager::getFavoritesList(size_t maxItems) const {
    VitaLockGuard lock(mutex_);
    std::vector<CatalogEntry> res;
    res.reserve(std::min(maxItems, favorites_.size()));
    for (const auto& e : allItems_) {
        if (favorites_.count(e.id)) {
            res.push_back(e);
            if (res.size() >= maxItems) break;
        }
    }
    return res;
}

void CatalogManager::forceReloadVitaDb() {
    std::string vitaDbPath = std::string(kCacheDir) + "/vitadb_hbs.json";
    sceIoRemove(vitaDbPath.c_str());
    startAsyncSync(true);
}

std::vector<CatalogEntry> CatalogManager::getBySourceFilter(const std::string& sourceName, size_t maxItems, CatalogPage* page) const {
    VitaLockGuard lock(mutex_);
    CatalogSelection selection(maxItems, allItems_.size(), page);
    if (sourceName.empty() || sourceName == "all") {
        for (const auto& e : allItems_) {
            if (selection.add(e)) break;
        }
        return selection.finish();
    }
    for (const auto& e : allItems_) {
        bool match = (e.sourceName == sourceName);
        if (!match) {
            for (const auto& v : e.variants) {
                if (v.sourceName == sourceName) { match = true; break; }
            }
        }
        if (match) {
            if (selection.add(e)) break;
        }
    }
    return selection.finish();
}

std::vector<CatalogEntry> CatalogManager::search(const std::string& query, size_t maxItems, CatalogPage* page) const {
    const std::string q = toLowerCopy(query);
    VitaLockGuard lock(mutex_);
    CatalogSelection selection(maxItems, allItems_.size(), page);
    for (const auto& e : allItems_) {
        if (q.empty() ||
            toLowerCopy(e.title).find(q) != std::string::npos ||
            toLowerCopy(e.titleId).find(q) != std::string::npos ||
            toLowerCopy(e.publisher).find(q) != std::string::npos ||
            toLowerCopy(e.platformTag()).find(q) != std::string::npos) {
            if (selection.add(e)) break;
        }
    }
    return selection.finish();
}

std::vector<std::pair<std::string, std::string>> CatalogManager::getAllCoverPairs() const {
    VitaLockGuard lock(mutex_);
    std::vector<std::pair<std::string, std::string>> out;
    out.reserve(allItems_.size());
    for (const auto& e : allItems_) {
        if (!e.id.empty() && !e.coverUrl.empty()) {
            out.emplace_back(e.coverCacheKey(), e.coverUrl);
        }
    }
    return out;
}

bool CatalogManager::findById(const std::string& id, CatalogEntry& out) const {
    VitaLockGuard lock(mutex_);
    for (const auto& e : allItems_) {
        if (e.id == id) {
            out = e;
            return true;
        }
    }
    return false;
}

bool CatalogManager::findPluginByFilename(const std::string& filename, CatalogEntry& out) const {
    const std::string wanted = toLowerCopy(filename);
    if (wanted.empty()) return false;
    VitaLockGuard lock(mutex_);
    for (const auto& e : allItems_) {
        if (e.platform != PlatformKind::Plugin) continue;
        const std::string pfn = toLowerCopy(e.pluginFilename);
        if (pfn == wanted) {
            out = e;
            return true;
        }
        // Fallback: match stem (e.g. "itls.suprx" -> "itls.skprx", "repatch.skprx" -> "repatch_ex.skprx")
        if ((wanted == "itls.suprx" && pfn == "itls.skprx") ||
            (wanted == "repatch.skprx" && pfn.find("repatch") != std::string::npos) ||
            (wanted == "kubridge.skprx" && pfn.find("kubridge") != std::string::npos)) {
            out = e;
            return true;
        }
    }
    return false;
}

bool CatalogManager::isFavorite(const std::string& id) const {
    VitaLockGuard lock(mutex_);
    return favorites_.find(id) != favorites_.end();
}

size_t CatalogManager::favoritesCount() const {
    VitaLockGuard lock(mutex_);
    return favorites_.size();
}

void CatalogManager::toggleFavorite(const std::string& id) {
    {
        VitaLockGuard lock(mutex_);
        if (favorites_.count(id)) favorites_.erase(id);
        else favorites_.insert(id);
    }
    saveFavorites();
}

void CatalogManager::loadFavorites() {
    SceUID fd = sceIoOpen("ux0:data/PSVitaHub/favorites.txt", SCE_O_RDONLY, 0);
    if (fd < 0) return;
    char buf[4096];
    std::string content;
    while (true) {
        int n = sceIoRead(fd, buf, sizeof(buf));
        if (n <= 0) break;
        content.append(buf, static_cast<size_t>(n));
    }
    sceIoClose(fd);

    VitaLockGuard lock(mutex_);
    favorites_.clear();
    size_t pos = 0;
    while (pos < content.size()) {
        size_t nl = content.find('\n', pos);
        if (nl == std::string::npos) nl = content.size();
        std::string line = content.substr(pos, nl - pos);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.empty()) favorites_.insert(line);
        pos = nl + 1;
    }
}

void CatalogManager::saveFavorites() const {
    std::string data;
    {
        VitaLockGuard lock(mutex_);
        for (const auto& id : favorites_) {
            data += id;
            data.push_back('\n');
        }
    }
    SceUID fd = sceIoOpen("ux0:data/PSVitaHub/favorites.txt",
                          SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd >= 0) {
        sceIoWrite(fd, data.data(), static_cast<SceSize>(data.size()));
        sceIoClose(fd);
    }
}

} // namespace ps5
