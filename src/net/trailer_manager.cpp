#include "net/trailer_manager.hpp"

#include <curl/curl.h>
#include <json.hpp>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>

#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace ps5 {

namespace {

using Json = nlohmann::json;

void logTrailer(const char* fmt, ...) {
    char msg[512];
    char line[600];
    va_list ap;
    va_start(ap, fmt);
    sceClibVsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    unsigned long long ms = static_cast<unsigned long long>(sceKernelGetProcessTimeWide() / 1000ULL);
    int len = sceClibSnprintf(line, sizeof(line), "[%10llu ms] %s\n", ms, msg);
    if (len <= 0) return;
    sceIoMkdir("ux0:data/PSVitaHub", 0777);
    SceUID fd = sceIoOpen(TrailerManager::kDebugLogPath, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd >= 0) {
        sceIoWrite(fd, line, static_cast<SceSize>(len));
        sceIoClose(fd);
    }
}

size_t writeStringCb(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    const size_t bytes = size * nmemb;
    // Cap response at 512 KB — first videoId is always near the top
    if (out->size() < 512 * 1024) {
        size_t take = std::min(bytes, (512 * 1024) - out->size());
        out->append(static_cast<const char*>(ptr), take);
    }
    return bytes;
}

std::string urlEncode(const std::string& s) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else if (c == ' ') {
            out.push_back('+');
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

bool isValidVideoId(const std::string& id) {
    if (id.size() != 11) return false;
    for (unsigned char c : id) {
        if (!(std::isalnum(c) || c == '-' || c == '_')) return false;
    }
    return true;
}

std::string extractVideoIdFromJsonOrHtml(const std::string& body) {
    // 1) Try Piped JSON: "url":"/watch?v=XXXXXXXXXXX"
    size_t wp = body.find("/watch?v=");
    if (wp != std::string::npos && wp + 9 + 11 <= body.size()) {
        std::string cand = body.substr(wp + 9, 11);
        if (isValidVideoId(cand)) return cand;
    }
    // 2) Try YouTube HTML / Invidious JSON patterns
    const char* patterns[] = {
        "\"videoRenderer\":{\"videoId\":\"",
        "\"videoId\":\"",
        "\"videoId\": \""
    };
    for (const char* pat : patterns) {
        size_t pos = body.find(pat);
        if (pos != std::string::npos) {
            pos += std::strlen(pat);
            if (pos + 11 <= body.size()) {
                std::string cand = body.substr(pos, 11);
                if (isValidVideoId(cand)) return cand;
            }
        }
    }
    return {};
}

struct SearchTransfer {
    const std::atomic<bool>& running;
    const std::atomic<unsigned>& currentGeneration;
    unsigned generation;

    bool cancelled() const {
        return !running.load() || generation != currentGeneration.load();
    }
};

bool httpGetSmall(const std::string& url,
                  const char* extraCookie,
                  long timeoutSec,
                  long& outHttpCode,
                  std::string& outBody,
                  SearchTransfer& transfer) {
    if (transfer.cancelled()) return false;
    outHttpCode = 0;
    outBody.clear();
    CURL* curl = curl_easy_init();
    if (!curl) return false;

    struct curl_slist* hdrs = nullptr;
    hdrs = curl_slist_append(hdrs, "Accept-Language: en-US,en;q=0.9");
    if (extraCookie && extraCookie[0]) {
        std::string ck = std::string("Cookie: ") + extraCookie;
        hdrs = curl_slist_append(hdrs, ck.c_str());
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_USERAGENT,
                     "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 Chrome/124.0.0.0 Safari/537.36");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 4L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, std::min(timeoutSec, 5L));
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeoutSec);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &transfer);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
        +[](void* data, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            return static_cast<const SearchTransfer*>(data)->cancelled();
        });
    curl_easy_setopt(curl, CURLOPT_CAINFO, "app0:assets/certs/roots.pem");
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeStringCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &outBody);

    CURLcode res = curl_easy_perform(curl);
    if (res == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &outHttpCode);
    }
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    return (res == CURLE_OK && outHttpCode >= 200 && outHttpCode < 400 && !outBody.empty());
}

} // namespace

TrailerManager::~TrailerManager() {
    shutdown();
}

void TrailerManager::init() {
    if (running_.load()) return;
    loadCache();
    running_ = true;
    threadId_ = sceKernelCreateThread("VitaHubTrailer", workerThreadEntry, 0x10000100, 0x10000, 0, 0, nullptr);
    if (threadId_ >= 0) {
        TrailerManager* self = this;
        sceKernelStartThread(threadId_, sizeof(self), &self);
    }
}

void TrailerManager::shutdown() {
    running_ = false;
    if (threadId_ >= 0) {
        sceKernelWaitThreadEnd(threadId_, nullptr, nullptr);
        sceKernelDeleteThread(threadId_);
        threadId_ = -1;
    }
}

std::string TrailerManager::getCachedVideoId(const std::string& itemId) const {
    VitaLockGuard lock(mutex_);
    auto it = cache_.find(itemId);
    if (it != cache_.end()) return it->second;
    return {};
}

void TrailerManager::requestTrailerAsync(const std::string& itemId,
                                         const std::string& title,
                                         const std::string& platformTag) {
    if (itemId.empty() || title.empty()) return;
    VitaLockGuard lock(mutex_);
    auto it = cache_.find(itemId);
    if (it != cache_.end() && !it->second.empty()) return;
    ++searchGeneration_;
    pendingItemId_ = itemId;
    pendingQuery_ = title + " " + platformTag + " trailer";
    hasPending_ = true;
}

void TrailerManager::cancelSearch() {
    VitaLockGuard lock(mutex_);
    ++searchGeneration_;
    hasPending_ = false;
}

std::string TrailerManager::thumbnailUrl(const std::string& videoId) {
    if (videoId.empty()) return {};
    return "https://i.ytimg.com/vi/" + videoId + "/hqdefault.jpg";
}

std::string TrailerManager::watchUrl(const std::string& videoId) {
    if (videoId.empty()) return {};
    return "https://m.youtube.com/watch?v=" + videoId;
}

std::string TrailerManager::searchFallbackUrl(const std::string& title, const std::string& platformTag) {
    std::string q = title + " " + platformTag + " trailer";
    return "https://m.youtube.com/results?search_query=" + urlEncode(q);
}

int TrailerManager::workerThreadEntry(SceSize args, void* argp) {
    (void)args;
    TrailerManager* self = argp ? *static_cast<TrailerManager**>(argp) : nullptr;
    if (self) self->workerLoop();
    sceKernelExitThread(0);
    return 0;
}

void TrailerManager::workerLoop() {
    while (running_.load()) {
        std::string itemId, query;
        unsigned generation = 0;
        {
            VitaLockGuard lock(mutex_);
            if (hasPending_) {
                itemId = pendingItemId_;
                query = pendingQuery_;
                generation = searchGeneration_.load();
                hasPending_ = false;
            }
        }
        if (itemId.empty()) {
            sceKernelDelayThread(120 * 1000);
            continue;
        }

        std::string vid = searchYouTubeVideoId(query, generation);
        if (vid.empty()) continue;
        {
            VitaLockGuard lock(mutex_);
            if (generation != searchGeneration_.load()) continue;
            cache_[itemId] = std::move(vid);
        }
        // Only this worker modifies the cache after init; readers can keep using it during disk I/O.
        saveCache();
    }
}

std::string TrailerManager::searchYouTubeVideoId(const std::string& query, unsigned generation) const {
    SearchTransfer transfer{running_, searchGeneration_, generation};
    const std::string enc = urlEncode(query);
    std::string body;
    long httpCode = 0;

    // 1) Primary fast channel: YouTube results with CONSENT cookie (verified 200 OK & instant videoId)
    {
        const std::string ytUrl = "https://www.youtube.com/results?search_query=" + enc;
        const bool ok = httpGetSmall(ytUrl, "CONSENT=YES+cb.20210328-17-p0.en+FX+667", 10L, httpCode, body, transfer);
        if (transfer.cancelled()) return {};
        std::string vid = ok ? extractVideoIdFromJsonOrHtml(body) : "";
        logTrailer("YT-CONSENT q='%s' http=%ld bytes=%u vid='%s'",
                   query.c_str(), httpCode, static_cast<unsigned>(body.size()), vid.c_str());
        if (!vid.empty()) return vid;
    }

    // 2) Fallback JSON APIs: Piped & Invidious public instances
    const std::string apiUrls[2] = {
        "https://pipedapi.kavin.rocks/search?q=" + enc + "&filter=videos",
        "https://inv.nadeko.net/api/v1/search?q=" + enc + "&type=video"
    };
    for (const auto& u : apiUrls) {
        const bool ok = httpGetSmall(u, nullptr, 6L, httpCode, body, transfer);
        if (transfer.cancelled()) return {};
        std::string vid = ok ? extractVideoIdFromJsonOrHtml(body) : "";
        logTrailer("API-FALLBACK url='%s' http=%ld bytes=%u vid='%s'",
                   u.c_str(), httpCode, static_cast<unsigned>(body.size()), vid.c_str());
        if (!vid.empty()) return vid;
    }

    return {};
}

void TrailerManager::loadCache() {
    SceUID fd = sceIoOpen(kCachePath, SCE_O_RDONLY, 0);
    if (fd < 0) return;
    std::string raw;
    char buf[4096];
    while (true) {
        int n = sceIoRead(fd, buf, sizeof(buf));
        if (n <= 0) break;
        raw.append(buf, static_cast<size_t>(n));
    }
    sceIoClose(fd);
    if (raw.empty()) return;

    try {
        Json j = Json::parse(raw, nullptr, false);
        if (j.is_object()) {
            VitaLockGuard lock(mutex_);
            for (auto it = j.begin(); it != j.end(); ++it) {
                if (it.value().is_string()) {
                    std::string v = it.value().get<std::string>();
                    if (isValidVideoId(v)) cache_[it.key()] = v;
                }
            }
        }
    } catch (...) {}
}

void TrailerManager::saveCache() const {
    sceIoMkdir("ux0:data/PSVitaHub", 0777);
    Json j = Json::object();
    for (const auto& kv : cache_) {
        if (!kv.second.empty()) j[kv.first] = kv.second;
    }
    std::string dumped = j.dump(2);
    SceUID fd = sceIoOpen(kCachePath, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd >= 0) {
        sceIoWrite(fd, dumped.data(), static_cast<SceSize>(dumped.size()));
        sceIoClose(fd);
    }
}

} // namespace ps5
