#include "net/catalog_manager.hpp"
#include "common/logger.hpp"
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
        0x10000100,
        0x20000, // 128 KB stack for JSON SAX + libcurl + SHA256
        0,
        0,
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
        SceUInt timeout = 2000000;
        sceKernelWaitThreadEnd(threadId_, nullptr, &timeout);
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
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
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
    sceIoClose(fd);

    if (res == CURLE_OK && httpCode == 304 && haveLocal) {
        sceIoRemove(tmpPath.c_str());
        if (!hdrs.etag.empty()) inOutMeta.etag = hdrs.etag;
        if (!hdrs.lastModified.empty()) inOutMeta.lastModified = hdrs.lastModified;
        outChanged = false;
        BootLog::logf("Catalog unchanged (HTTP 304): %s", url.c_str());
        return true;
    }

    if (res != CURLE_OK || !sink.ok || httpCode != 200) {
        BootLog::logf("Catalog download failed (%s): curl=%d http=%ld", url.c_str(), static_cast<int>(res), httpCode);
        sceIoRemove(tmpPath.c_str());
        return false;
    }

    uint8_t digest[SHA256_DIGEST_LENGTH];
    SHA256_Final(digest, &sink.sha);
    const std::string newSha = sha256Hex(digest);
    outChanged = (!haveLocal || newSha != inOutMeta.sha256);

    sceIoRemove(destPath.c_str());
    if (sceIoRename(tmpPath.c_str(), destPath.c_str()) < 0) {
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
        LinksArr,
        LinkObj,
        Ignore
    };

    std::vector<Ctx> stack;
    std::string curKey;

    CatalogEntry curApp;
    CatalogLink curLink;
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

        if (defaultPlatform == PlatformKind::Homebrew) {
            const std::string catLow = toLowerCopy(curApp.category);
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
            } else if (catLow == "ports" || catLow == "port" || !curApp.dataFilesUrl.empty()) {
                curApp.platform = PlatformKind::Port;
            } else if (catLow == "utilities" || catLow == "utility" ||
                       catLow == "emulators" || catLow == "emulator" ||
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
        out.push_back(std::move(e));
        existingFiles.insert(toLowerCopy(filename));
    };

    addPlugin("plugin-nonpdrm", "NoNpDrm", "TheFloW", "nonpdrm.skprx", "*KERNEL", "1.2", 14336,
              "https://github.com/TheOfficialFloW/NoNpDrm/releases/download/v1.2/nonpdrm.skprx",
              "Permite ejecutar copias y descargas PKG oficiales de PS Vita con licencias work.bin/zRIF.");
    addPlugin("plugin-0syscall6", "0syscall6", "SKGleba", "0syscall6.skprx", "*KERNEL", "1.3", 8192,
              "https://github.com/SKGleba/0syscall6/releases/download/v1.3/0syscall6.skprx",
              "Desbloquea la ejecución de juegos que requieren firmwares superiores en FW 3.60 / 3.65.");
    addPlugin("plugin-itls-enso", "iTLS-Enso", "SKGleba", "itls.skprx", "*KERNEL", "3.2", 24576,
              "https://github.com/SKGleba/iTLS-Enso/releases/download/v3.2/itls.skprx",
              "Añade compatibilidad con TLS 1.2 moderno a todo el sistema y al navegador de PS Vita.");
    addPlugin("plugin-kubridge", "kubridge", "Bythos14 / TheFloW", "kubridge.skprx", "*KERNEL", "0.3.1", 12288,
              "https://github.com/bythos14/kubridge/releases/download/v0.3.1/kubridge.skprx",
              "Puente kernel imprescindible para ports de Android como GTA San Andreas, Bully o Max Payne.");
    addPlugin("plugin-fd-fix", "fd_fix", "TheFloW", "fd_fix.skprx", "*KERNEL", "1.0", 4096,
              "https://github.com/TheOfficialFloW/FdFix/releases/download/v1.0/fd_fix.skprx",
              "Evita cierres inesperados tras suspender la consola en homebrews y ports Android.");
    addPlugin("plugin-psvshell", "PSVshell", "Electry", "PSVshell.skprx", "*KERNEL", "1.1", 53248,
              "https://github.com/Electry/PSVshell/releases/download/v1.1/PSVshell.skprx",
              "Control avanzado de overclock CPU/GPU (hasta 500 MHz), contador de FPS y perfiles por juego.");
    addPlugin("plugin-vitagrafix", "VitaGrafix", "Electry", "VitaGrafix.suprx", "*ALL", "5.0.3", 61440,
              "https://github.com/Electry/VitaGrafix/releases/download/v5.0.3/VitaGrafix.suprx",
              "Ajusta la resolución interna nativa (960x544) y desbloquea los 60 FPS en títulos de PS Vita.");
    addPlugin("plugin-capunlocker", "CapUnlocker", "GrapheneCt", "CapUnlocker.skprx", "*KERNEL", "1.1", 10240,
              "https://github.com/GrapheneCt/CapUnlocker/releases/download/v1.1/CapUnlocker.skprx",
              "Desbloquea el cuarto núcleo de CPU y prioridades de hilo para mejorar el rendimiento en ports.");
    addPlugin("plugin-ioplus", "ioPlus", "Dots-tb", "ioplus.skprx", "*KERNEL", "0.1", 6144,
              "https://github.com/dots-tb/ioPlus/releases/download/0.1/ioplus.skprx",
              "Amplía los permisos de E/S en modo usuario necesarios para aplicaciones de monitorización y ajustes.");
    addPlugin("plugin-downloadenabler", "DownloadEnabler", "TheFloW", "download_enabler.suprx", "*main", "0.5", 8192,
              "https://github.com/TheOfficialFloW/VitaTweaks/releases/download/DownloadEnabler/download_enabler.suprx",
              "Permite descargar cualquier tipo de archivo directamente desde el navegador de PS Vita.");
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
        bool metaDirty = false;
        bool anyChanged = false;

        const size_t totalFeeds = sizeof(kFeeds) / sizeof(kFeeds[0]);
        const bool manualMode = forceRefresh_.load();

        auto publishLoadedCatalog = [&](std::vector<CatalogEntry>& loadedVec, bool finalPass,
                                        bool isManual, bool changed) {
            appendCuratedPlugins(loadedVec);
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
            for (const auto& item : allItems_) {
                switch (item.platform) {
                    case PlatformKind::PSVita:   ++status_.vitaCount; break;
                    case PlatformKind::Port:     ++status_.portCount; break;
                    case PlatformKind::Homebrew: ++status_.homebrewCount; break;
                    case PlatformKind::Utility:  ++status_.utilityCount; break;
                    case PlatformKind::Plugin:   ++status_.pluginCount; break;
                    case PlatformKind::PSP:      ++status_.pspCount; break;
                    case PlatformKind::PS1:      ++status_.ps1Count; break;
                }
            }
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
            BootLog::logf("Catalog sync published (final=%d manual=%d changed=%d): total=%u (vita=%u port=%u hb=%u util=%u plug=%u psp=%u ps1=%u)",
                          finalPass ? 1 : 0, isManual ? 1 : 0, changed ? 1 : 0,
                          static_cast<unsigned>(allItems_.size()),
                          static_cast<unsigned>(status_.vitaCount),
                          static_cast<unsigned>(status_.portCount),
                          static_cast<unsigned>(status_.homebrewCount),
                          static_cast<unsigned>(status_.utilityCount),
                          static_cast<unsigned>(status_.pluginCount),
                          static_cast<unsigned>(status_.pspCount),
                          static_cast<unsigned>(status_.ps1Count));
        };

        std::vector<CatalogEntry> loaded;
        loaded.reserve(5600);
        bool allExistOnDisk = true;

        for (size_t i = 0; i < totalFeeds && !stopRequested_; ++i) {
            const auto& f = kFeeds[i];
            const std::string localPath = std::string(kCacheDir) + "/" + f.filename;
            const std::string remoteUrl = std::string(kBaseUrl) + f.filename;
            const bool existsOnDisk = fileExistsNonEmpty(localPath);
            if (!existsOnDisk) allExistOnDisk = false;

            const int basePct = static_cast<int>((i * 92) / totalFeeds);
            const int midPct  = static_cast<int>(((i * 92) + 46) / totalFeeds);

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
                    status_.progressPct = std::min(96, std::max(10, midPct));
                    status_.statusText = std::string(I18n::tr("Indexando ", "Indexing ")) + f.filename + "...";
                }
                parseCatalogJsonFile(localPath, f.filename, f.defaultPlatform, loaded);
            }
        }

        if (metaDirty) {
            saveSyncMeta(syncMeta);
            metaDirty = false;
        }

        if (!stopRequested_) {
            const bool doBgDiffCheck = (!manualMode && allExistOnDisk);
            publishLoadedCatalog(loaded, !doBgDiffCheck, manualMode, anyChanged);

            // Phase 2 (automatic differential check on boot): check GitHub ETag/Last-Modified silently
            // without blocking UI; if any catalog updated on GitHub, re-index & trigger new cover downloads!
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
                if (metaDirty) {
                    saveSyncMeta(syncMeta);
                }
                if (diffChanged && !stopRequested_) {
                    std::vector<CatalogEntry> refreshed;
                    refreshed.reserve(5600);
                    for (size_t i = 0; i < totalFeeds && !stopRequested_; ++i) {
                        const auto& f = kFeeds[i];
                        const std::string localPath = std::string(kCacheDir) + "/" + f.filename;
                        if (f.parseAsCatalog && fileExistsNonEmpty(localPath)) {
                            parseCatalogJsonFile(localPath, f.filename, f.defaultPlatform, refreshed);
                        }
                    }
                    if (!stopRequested_) {
                        publishLoadedCatalog(refreshed, true, false, true);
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

std::vector<CatalogEntry> CatalogManager::getRowPortsAndHomebrew(size_t maxItems) const {
    VitaLockGuard lock(mutex_);
    std::vector<CatalogEntry> res;
    res.reserve(maxItems);
    // Ports first, then general homebrew
    for (const auto& e : allItems_) {
        if (e.platform == PlatformKind::Port) {
            res.push_back(e);
            if (res.size() >= maxItems) return res;
        }
    }
    for (const auto& e : allItems_) {
        if (e.platform == PlatformKind::Homebrew) {
            res.push_back(e);
            if (res.size() >= maxItems) return res;
        }
    }
    return res;
}

std::vector<CatalogEntry> CatalogManager::getRowUtilities(size_t maxItems) const {
    VitaLockGuard lock(mutex_);
    std::vector<CatalogEntry> res;
    res.reserve(maxItems);
    for (const auto& e : allItems_) {
        if (e.platform == PlatformKind::Utility) {
            res.push_back(e);
            if (res.size() >= maxItems) break;
        }
    }
    return res;
}

std::vector<CatalogEntry> CatalogManager::getRowPlugins(size_t maxItems) const {
    VitaLockGuard lock(mutex_);
    std::vector<CatalogEntry> res;
    res.reserve(maxItems);
    for (const auto& e : allItems_) {
        if (e.platform == PlatformKind::Plugin) {
            res.push_back(e);
            if (res.size() >= maxItems) break;
        }
    }
    return res;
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

std::vector<CatalogEntry> CatalogManager::getFiltered(int platformFilter, size_t maxItems) const {
    // 0 = ALL, 1 = PS VITA, 2 = PORT/HOMEBREW, 3 = UTILITIES, 4 = PLUGINS, 5 = PSP, 6 = PS1
    VitaLockGuard lock(mutex_);
    std::vector<CatalogEntry> res;
    res.reserve(std::min(maxItems, allItems_.size()));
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
            default: match = true; break;
        }
        if (match) {
            res.push_back(e);
            if (res.size() >= maxItems) break;
        }
    }
    return res;
}

std::vector<CatalogEntry> CatalogManager::getByCategoryCard(const std::string& categoryKey, size_t maxItems) const {
    const std::string key = toLowerCopy(categoryKey);
    VitaLockGuard lock(mutex_);
    std::vector<CatalogEntry> res;
    res.reserve(std::min(maxItems, allItems_.size()));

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
            res.push_back(e);
            if (res.size() >= maxItems) break;
        }
    }
    return res;
}

std::vector<CatalogEntry> CatalogManager::getExploreFiltered(const std::string& platformKey,
                                                             const std::string& genreKey,
                                                             size_t maxItems) const {
    const std::string pk = toLowerCopy(platformKey);
    const std::string gk = toLowerCopy(genreKey);
    VitaLockGuard lock(mutex_);
    std::vector<CatalogEntry> res;
    res.reserve(std::min(maxItems, allItems_.size()));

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
            }
            if (!gMatch) continue;
        }

        res.push_back(e);
        if (res.size() >= maxItems) break;
    }
    return res;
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

std::vector<CatalogEntry> CatalogManager::search(const std::string& query, size_t maxItems) const {
    const std::string q = toLowerCopy(query);
    VitaLockGuard lock(mutex_);
    std::vector<CatalogEntry> res;
    res.reserve(std::min(maxItems, allItems_.size()));
    for (const auto& e : allItems_) {
        if (q.empty() ||
            toLowerCopy(e.title).find(q) != std::string::npos ||
            toLowerCopy(e.titleId).find(q) != std::string::npos ||
            toLowerCopy(e.publisher).find(q) != std::string::npos ||
            toLowerCopy(e.platformTag()).find(q) != std::string::npos) {
            res.push_back(e);
            if (res.size() >= maxItems) break;
        }
    }
    return res;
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
