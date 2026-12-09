#include "net/reviews_manager.hpp"
#include "system/i18n.hpp"

#include <curl/curl.h>
#include <json.hpp>
#include <openssl/sha.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/openpsid.h>

#include <algorithm>
#include <cctype>
#include <cstring>

namespace ps5 {

namespace {

using Json = nlohmann::json;

size_t writeStrCb(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    const size_t bytes = size * nmemb;
    if (out->size() < 256 * 1024) {
        out->append(static_cast<const char*>(ptr), bytes);
    }
    return bytes;
}

std::string sanitizeFilename(const std::string& id) {
    std::string out;
    out.reserve(id.size());
    for (unsigned char c : id) {
        if (std::isalnum(c) || c == '-' || c == '_') out.push_back(static_cast<char>(c));
        else out.push_back('_');
    }
    if (out.size() > 64) out.resize(64);
    return out.empty() ? "item" : out;
}

std::string urlEncodeSimple(const std::string& s) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

} // namespace

ReviewsManager::~ReviewsManager() {
    shutdown();
}

void ReviewsManager::init() {
    if (running_.load()) return;
    sceIoMkdir("ux0:data/PSVitaHub", 0777);
    sceIoMkdir(kCacheDir, 0777);
    initDeviceHash();
    loadProfile();
    running_ = true;
    threadId_ = sceKernelCreateThread("VitaHubReviews", workerThreadEntry, 0x10000100, 0x10000, 0, 0, nullptr);
    if (threadId_ >= 0) {
        ReviewsManager* self = this;
        sceKernelStartThread(threadId_, sizeof(self), &self);
    }
}

void ReviewsManager::shutdown() {
    running_ = false;
    if (threadId_ >= 0) {
        sceKernelWaitThreadEnd(threadId_, nullptr, nullptr);
        sceKernelDeleteThread(threadId_);
        threadId_ = -1;
    }
}

void ReviewsManager::initDeviceHash() {
    SceKernelOpenPsId psid{};
    sceClibMemset(&psid, 0, sizeof(psid));
    sceKernelGetOpenPsId(&psid);

    // Salt + OpenPSID -> anonymous SHA-256 hex digest (never exposes raw console ID)
    uint8_t input[48];
    const char* salt = "PSVitaHub-v1.1-Salt";
    sceClibMemcpy(input, salt, 19);
    sceClibMemcpy(input + 19, psid.id, 16);

    uint8_t digest[SHA256_DIGEST_LENGTH];
    SHA256(input, 35, digest);

    static const char* kHex = "0123456789abcdef";
    deviceHash_.clear();
    deviceHash_.reserve(64);
    for (int i = 0; i < SHA256_DIGEST_LENGTH; ++i) {
        deviceHash_.push_back(kHex[(digest[i] >> 4) & 0xF]);
        deviceHash_.push_back(kHex[digest[i] & 0xF]);
    }
}

std::string ReviewsManager::getNickname() const {
    VitaLockGuard lock(mutex_);
    return nickname_;
}

// The API counts UTF-16 units. Never split an encoded character at the limit.
static void limitReviewText(std::string& value, size_t limit) {
    size_t i = 0, used = 0;
    while (i < value.size()) {
        const unsigned char c = static_cast<unsigned char>(value[i]);
        const size_t width = c < 0x80 ? 1 : (c < 0xe0 ? 2 : (c < 0xf0 ? 3 : 4));
        const size_t units = width == 4 ? 2 : 1;
        if (width > value.size() - i || units > limit - used) break;
        i += width;
        used += units;
    }
    value.resize(i);
}

void ReviewsManager::setNickname(const std::string& nick) {
    VitaLockGuard lock(mutex_);
    std::string cleaned = nick;
    while (!cleaned.empty() && std::isspace(static_cast<unsigned char>(cleaned.back()))) cleaned.pop_back();
    while (!cleaned.empty() && std::isspace(static_cast<unsigned char>(cleaned.front()))) cleaned.erase(cleaned.begin());
    limitReviewText(cleaned, 24);
    nickname_ = cleaned.empty() ? "VitaPlayer" : cleaned;
    saveProfileLocked();
}

void ReviewsManager::loadProfile() {
    SceUID fd = sceIoOpen(kProfilePath, SCE_O_RDONLY, 0);
    if (fd < 0) return;
    char buf[512];
    int n = sceIoRead(fd, buf, sizeof(buf) - 1);
    sceIoClose(fd);
    if (n <= 0) return;
    buf[n] = '\0';
    std::string content(buf);
    size_t p = content.find("nickname=");
    if (p != std::string::npos) {
        p += 9;
        size_t nl = content.find_first_of("\r\n", p);
        std::string nick = (nl == std::string::npos) ? content.substr(p) : content.substr(p, nl - p);
        if (!nick.empty()) {
            limitReviewText(nick, 24);
            nickname_ = nick;
        }
    }
    size_t u = content.find("api_url=");
    if (u != std::string::npos) {
        u += 8;
        size_t nl = content.find_first_of("\r\n", u);
        std::string customUrl = (nl == std::string::npos) ? content.substr(u) : content.substr(u, nl - u);
        if (customUrl.rfind("https://", 0) == 0 || customUrl.rfind("http://", 0) == 0) {
            apiBaseUrl_ = customUrl;
        }
    }
}

void ReviewsManager::saveProfileLocked() const {
    std::string out = "nickname=" + nickname_ + "\n";
    if (apiBaseUrl_ != DEFAULT_REVIEWS_API_URL) out += "api_url=" + apiBaseUrl_ + "\n";
    SceUID fd = sceIoOpen(kProfilePath, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd >= 0) {
        sceIoWrite(fd, out.data(), static_cast<SceSize>(out.size()));
        sceIoClose(fd);
    }
}

static std::string reviewsCacheKey(const std::string& item, const std::string& lang) {
    return item + "|" + (lang.empty() ? "all" : lang);
}

ItemReviewsData ReviewsManager::getCachedReviews(const std::string& itemId, const std::string& lang,
                                                  size_t maxComments) const {
    VitaLockGuard lock(mutex_);
    ItemReviewsData result;
    result.itemId = itemId;
    const auto it = cache_.find(reviewsCacheKey(itemId, lang));
    if (it == cache_.end()) return result;
    const auto& cached = it->second;
    result.avgRating = cached.avgRating;
    result.voteCount = cached.voteCount;
    for (int i = 0; i < 5; ++i) result.histogram[i] = cached.histogram[i];
    result.loaded = cached.loaded;
    result.loading = cached.loading;
    result.comments.assign(cached.comments.begin(),
                           cached.comments.begin() + std::min(maxComments, cached.comments.size()));
    return result;
}

void ReviewsManager::fetchReviewsAsync(const std::string& itemId, const std::string& langFilter) {
    if (itemId.empty()) return;
    VitaLockGuard lock(mutex_);
    cancelFetchLocked();
    fetchItemId_ = itemId;
    fetchLang_ = langFilter.empty() ? "all" : langFilter;
    auto& cached = cache_[reviewsCacheKey(itemId, fetchLang_)];
    cached.itemId = itemId;
    cached.loading = true;
    hasPendingFetch_ = true;
}

void ReviewsManager::cancelFetch() {
    VitaLockGuard lock(mutex_);
    cancelFetchLocked();
}

void ReviewsManager::cancelFetchLocked() {
    ++fetchGeneration_;
    if (!fetchItemId_.empty()) {
        auto old = cache_.find(reviewsCacheKey(fetchItemId_, fetchLang_));
        if (old != cache_.end()) old->second.loading = false;
    }
    fetchItemId_.clear();
    hasPendingFetch_ = false;
}

bool ReviewsManager::submitReviewAsync(const std::string& itemId,
                                       int rating,
                                       const std::string& lang,
                                       const std::string& comment) {
    if (itemId.empty()) return false;
    VitaLockGuard lock(mutex_);
    if (submitStatus_.pending) return false;
    submitItemId_ = itemId;
    submitRating_ = std::max(1, std::min(5, rating));
    submitLang_ = lang.empty() ? "en" : lang;
    submitComment_ = comment;
    limitReviewText(submitComment_, 280);
    hasPendingSubmit_ = true;
    submitStatus_ = ReviewSubmitStatus{true, false, false, "", itemId};
    return true;
}

ReviewSubmitStatus ReviewsManager::pollSubmitStatus() {
    VitaLockGuard lock(mutex_);
    ReviewSubmitStatus st = submitStatus_;
    if (submitStatus_.done) {
        submitStatus_.done = false;
    }
    return st;
}

void ReviewsManager::loadItemCacheFromDisk(const std::string& itemId, const std::string& lang,
                                          unsigned generation) {
    const std::string key = reviewsCacheKey(itemId, lang);
    {
        VitaLockGuard lock(mutex_);
        auto it = cache_.find(key);
        if (it != cache_.end() && it->second.loaded) return;
    }
    const std::string path = std::string(kCacheDir) + "/" + sanitizeFilename(key) + ".json";
    SceUID fd = sceIoOpen(path.c_str(), SCE_O_RDONLY, 0);
    if (fd < 0) return;
    std::string raw;
    char buf[4096];
    while (true) {
        int n = sceIoRead(fd, buf, sizeof(buf));
        if (n <= 0) break;
        raw.append(buf, static_cast<size_t>(n));
    }
    sceIoClose(fd);

    ItemReviewsData parsed;
    if (parseReviewsJson(itemId, raw, parsed)) {
        VitaLockGuard lock(mutex_);
        if (generation != fetchGeneration_.load()) return;
        parsed.loading = true;
        cache_[key] = std::move(parsed);
    }
}

void ReviewsManager::saveItemCacheToDisk(const std::string& key, const std::string& rawJson) const {
    const std::string path = std::string(kCacheDir) + "/" + sanitizeFilename(key) + ".json";
    SceUID fd = sceIoOpen(path.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd >= 0) {
        sceIoWrite(fd, rawJson.data(), static_cast<SceSize>(rawJson.size()));
        sceIoClose(fd);
    }
}

bool ReviewsManager::parseReviewsJson(const std::string& itemId,
                                      const std::string& rawJson,
                                      ItemReviewsData& out) const {
    try {
        Json j = Json::parse(rawJson, nullptr, false);
        if (!j.is_object() || !j.value("ok", false)) return false;
        out.itemId = itemId;
        out.avgRating = j.value("avg_rating", 0.0f);
        out.voteCount = j.value("vote_count", 0);
        for (int i = 0; i < 5; ++i) out.histogram[i] = 0;
        if (j.contains("histogram") && j["histogram"].is_array() && j["histogram"].size() == 5) {
            for (int i = 0; i < 5; ++i) {
                out.histogram[i] = j["histogram"][static_cast<size_t>(i)].get<int>();
            }
        }
        out.loaded = true;
        out.loading = false;
        out.comments.clear();
        if (j.contains("comments") && j["comments"].is_array()) {
            for (const auto& c : j["comments"]) {
                if (!c.is_object()) continue;
                ReviewComment rc;
                rc.id = c.value("id", static_cast<int64_t>(0));
                rc.nickname = c.value("nickname", std::string("VitaPlayer"));
                rc.rating = c.value("rating", 5);
                rc.lang = c.value("lang", std::string("en"));
                rc.comment = c.value("comment", std::string());
                rc.createdAt = c.value("created_at", static_cast<int64_t>(0));
                if (!rc.comment.empty()) out.comments.push_back(std::move(rc));
            }
        }
        return true;
    } catch (...) {
        return false;
    }
}

int ReviewsManager::workerThreadEntry(SceSize args, void* argp) {
    (void)args;
    ReviewsManager* self = argp ? *static_cast<ReviewsManager**>(argp) : nullptr;
    if (self) self->workerLoop();
    sceKernelExitThread(0);
    return 0;
}

void ReviewsManager::workerLoop() {
    while (running_.load()) {
        // 1) Process pending POST submit first
        bool doSubmit = false;
        std::string sItem, sLang, sComment, sNick, baseUrl;
        int sRating = 5;
        {
            VitaLockGuard lock(mutex_);
            baseUrl = apiBaseUrl_;
            if (hasPendingSubmit_) {
                doSubmit = true;
                sItem = submitItemId_;
                sRating = submitRating_;
                sLang = submitLang_;
                sComment = submitComment_;
                sNick = nickname_;
                hasPendingSubmit_ = false;
            }
        }

        if (doSubmit) {
            Json bodyObj = {
                {"item_id", sItem},
                {"device_hash", deviceHash_},
                {"nickname", sNick},
                {"rating", sRating},
                {"lang", sLang},
                {"comment", sComment}
            };
            std::string bodyStr = bodyObj.dump(-1, ' ', false, Json::error_handler_t::replace);
            std::string resp;
            long httpCode = 0;

            CURL* curl = curl_easy_init();
            if (curl) {
                std::string url = baseUrl + "/api/reviews";
                struct curl_slist* hdrs = curl_slist_append(nullptr, "Content-Type: application/json");
                curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
                curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
                curl_easy_setopt(curl, CURLOPT_POST, 1L);
                curl_easy_setopt(curl, CURLOPT_POSTFIELDS, bodyStr.c_str());
                curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(bodyStr.size()));
                curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
                curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
                curl_easy_setopt(curl, CURLOPT_TIMEOUT, 12L);
                curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
                curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &running_);
                curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
                    +[](void* flag, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
                        return !static_cast<const std::atomic<bool>*>(flag)->load();
                    });
                curl_easy_setopt(curl, CURLOPT_CAINFO, "app0:assets/certs/roots.pem");
                curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
                curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
                curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeStrCb);
                curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
                CURLcode r = curl_easy_perform(curl);
                if (r == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
                curl_slist_free_all(hdrs);
                curl_easy_cleanup(curl);
            }

            bool ok = false;
            std::string msg;
            try {
                Json j = Json::parse(resp, nullptr, false);
                if (httpCode >= 200 && httpCode < 300 && j.is_object() && j.value("ok", false)) {
                    ok = true;
                    msg = I18n::tr("Valoracion enviada con exito", "Review posted successfully");
                } else if (j.is_object() && j.contains("error") && j["error"].is_string()) {
                    msg = j["error"].get<std::string>();
                }
            } catch (...) {}
            if (!ok && msg.empty()) {
                msg = I18n::tr("No se pudo enviar la valoracion", "Could not submit review");
            }

            {
                VitaLockGuard lock(mutex_);
                submitStatus_ = ReviewSubmitStatus{false, true, ok, msg, sItem};
                if (ok && fetchItemId_ == sItem) {
                    // Refresh only if this game is still active, keeping its current language.
                    cache_[reviewsCacheKey(fetchItemId_, fetchLang_)].loading = true;
                    hasPendingFetch_ = true;
                }
            }
            continue;
        }

        // 2) Process pending GET fetch
        bool doFetch = false;
        std::string fItem, fLang;
        unsigned generation = 0;
        {
            VitaLockGuard lock(mutex_);
            if (hasPendingFetch_) {
                doFetch = true;
                generation = fetchGeneration_.load();
                fItem = fetchItemId_;
                fLang = fetchLang_;
                hasPendingFetch_ = false;
            }
        }

        if (doFetch) {
            const std::string key = reviewsCacheKey(fItem, fLang);
            loadItemCacheFromDisk(fItem, fLang, generation);
            if (generation != fetchGeneration_.load()) continue;
            struct FetchTransfer {
                const ReviewsManager* reviews;
                unsigned generation;
            } transfer{this, generation};
            std::string url = baseUrl + "/api/reviews?item_id=" + urlEncodeSimple(fItem) +
                              "&lang=" + urlEncodeSimple(fLang);
            std::string resp;
            long httpCode = 0;

            CURL* curl = curl_easy_init();
            if (curl) {
                curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
                curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
                curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
                curl_easy_setopt(curl, CURLOPT_TIMEOUT, 12L);
                curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
                curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &transfer);
                curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
                    +[](void* data, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
                        const auto& request = *static_cast<const FetchTransfer*>(data);
                        return !request.reviews->running_.load() ||
                               request.generation != request.reviews->fetchGeneration_.load();
                    });
                curl_easy_setopt(curl, CURLOPT_CAINFO, "app0:assets/certs/roots.pem");
                curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
                curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
                curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeStrCb);
                curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
                CURLcode r = curl_easy_perform(curl);
                if (r == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
                curl_easy_cleanup(curl);
            }

            if (generation != fetchGeneration_.load()) continue;
            ItemReviewsData parsed;
            if (httpCode >= 200 && httpCode < 300 && parseReviewsJson(fItem, resp, parsed)) {
                saveItemCacheToDisk(key, resp);
                VitaLockGuard lock(mutex_);
                if (generation == fetchGeneration_.load()) cache_[key] = std::move(parsed);
            } else {
                VitaLockGuard lock(mutex_);
                if (generation == fetchGeneration_.load()) cache_[key].loading = false;
            }
            continue;
        }

        sceKernelDelayThread(100 * 1000);
    }
}

} // namespace ps5
