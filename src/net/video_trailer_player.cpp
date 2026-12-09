#include "net/video_trailer_player.hpp"
#include "net/reviews_manager.hpp"
#include "net/trailer_manager.hpp"
#include "system/boot_log.hpp"
#include "system/i18n.hpp"

#include <curl/curl.h>
#include <json.hpp>
#include <psp2/audiodec.h>
#include <psp2/audioout.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/sysmodule.h>
#include <psp2/videodec.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <unordered_map>

namespace ps5 {

namespace {

using Json = nlohmann::json;

constexpr const char* kTrailerLogPath = "ux0:data/PSVitaHub/trailer_debug.log";
constexpr size_t kRingCapacity = 1024 * 1024;  // 1 MB circular RAM ring buffer (zero ux0: disk writes)
constexpr size_t kRingChunkBytes = 256 * 1024; // 256 KB HTTP Range producer blocks

void appendVideoDebugLog(const std::string& line) {
    sceIoMkdir("ux0:data/PSVitaHub", 0777);
    SceUID fd = sceIoOpen(kTrailerLogPath, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd >= 0) {
        std::string msg = "[AVPlayer] " + line + "\n";
        sceIoWrite(fd, msg.data(), static_cast<SceSize>(msg.size()));
        sceIoClose(fd);
    }
}

size_t curlWriteStrCb(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    const size_t total = size * nmemb;
    if (!out || out->size() + total > 512 * 1024) return 0;
    out->append(static_cast<const char*>(ptr), total);
    return total;
}

int curlProgressAbortCb(void* clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto* stopFlag = static_cast<std::atomic<bool>*>(clientp);
    return (stopFlag && stopFlag->load()) ? 1 : 0;
}

bool httpGetSmallJson(const std::string& url, std::string& outBody, std::atomic<bool>* stopFlag, long timeoutSec = 6) {
    outBody.clear();
    CURL* curl = curl_easy_init();
    if (!curl) return false;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 4L);
    curl_easy_setopt(curl, CURLOPT_CAINFO, "app0:assets/certs/roots.pem");
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 4L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeoutSec);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Mozilla/5.0 (PlayStation Vita) PSVitaHub/1.3");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteStrCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &outBody);
    if (stopFlag) {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curlProgressAbortCb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, stopFlag);
    }
    CURLcode res = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(curl);
    return (res == CURLE_OK && code >= 200 && code < 300 && !outBody.empty());
}

std::string urlEncodeMini(const std::string& s) {
    static const char kHex[] = "0123456789ABCDEF";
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

bool isValidYtId11(const std::string& id) {
    if (id.size() != 11) return false;
    for (unsigned char c : id) {
        if (!(std::isalnum(c) || c == '_' || c == '-')) return false;
    }
    return true;
}

} // namespace

VideoTrailerPlayer::~VideoTrailerPlayer() {
    shutdown();
}

void VideoTrailerPlayer::shutdown() {
    urlPrefetchStop_ = true;
    if (urlPrefetchThread_ >= 0) {
        sceKernelWaitThreadEnd(urlPrefetchThread_, nullptr, nullptr);
        sceKernelDeleteThread(urlPrefetchThread_);
        urlPrefetchThread_ = -1;
    }
    stop();
    releaseGlTexture();
}

void VideoTrailerPlayer::ensureSysmoduleLoaded() {
    if (sysmoduleLoaded_) return;
    int r = sceSysmoduleLoadModule(SCE_SYSMODULE_AVPLAYER);
    if (r >= 0 || r == static_cast<int>(0x805A1000)) { // loaded or already loaded
        sysmoduleLoaded_ = true;
    } else {
        BootLog::logf("VideoTrailerPlayer: sceSysmoduleLoadModule(AVPLAYER) failed 0x%08X", r);
    }
}

void VideoTrailerPlayer::releaseGlTexture() {
    if (videoTex_ != 0) {
        glDeleteTextures(1, &videoTex_);
        videoTex_ = 0;
    }
    texW_ = 0;
    texH_ = 0;
    hasFrame_ = false;
    pendingTexRelease_ = false;
}

void VideoTrailerPlayer::startForGame(const std::string& cacheKey,
                                      const std::string& title,
                                      const std::string& platformTag,
                                      const std::string& knownVideoId) {
    stop();

    {
        VitaLockGuard lock(mutex_);
        reqCacheKey_ = cacheKey;
        reqTitle_ = title;
        reqPlatform_ = platformTag;
        reqKnownVideoId_ = knownVideoId;
        resolvedVideoId_ = knownVideoId;
    }
    stopRequested_ = false;
    audioEnabled_ = false;
    paused_ = false;
    durationMs_ = 0;
    curTimeMs_ = 0;
    pendingSeekDeltaMs_ = 0;
    avioPos_ = 0;
    audioActive_ = false;
    audioClockMs_ = 0;
    audioResetGen_ = 0;
    {
        VitaLockGuard fk(frameMutex_);
        pendingFrameReady_ = false;
        pendingW_ = 0;
        pendingH_ = 0;
    }
    state_ = VideoTrailerState::Searching;

    workerThread_ = sceKernelCreateThread(
        "PSVH_TrailerVid",
        &VideoTrailerPlayer::workerThreadEntry,
        0x10000100,
        256 * 1024,
        0,
        0,
        nullptr);
    if (workerThread_ >= 0) {
        VideoTrailerPlayer* self = this;
        sceKernelStartThread(workerThread_, sizeof(self), &self);
    } else {
        state_ = VideoTrailerState::Unavailable;
    }
}

void VideoTrailerPlayer::prefetchForGame(const std::string& cacheKey,
                                         const std::string& title,
                                         const std::string& platformTag,
                                         const std::string& knownVideoId) {
    if (cacheKey.empty() || title.empty()) return;
    {
        VitaLockGuard ck(prefetchCacheMutex_);
        if (prefetchCache_.find(cacheKey) != prefetchCache_.end()) return;
    }

    // Cancel any previous in-flight URL prefetch for another game
    urlPrefetchStop_ = true;
    if (urlPrefetchThread_ >= 0) {
        sceKernelWaitThreadEnd(urlPrefetchThread_, nullptr, nullptr);
        sceKernelDeleteThread(urlPrefetchThread_);
        urlPrefetchThread_ = -1;
    }

    urlPrefetchStop_ = false;
    {
        VitaLockGuard ck(prefetchCacheMutex_);
        urlPrefetchKey_ = cacheKey;
        urlPrefetchTitle_ = title;
        urlPrefetchPlat_ = platformTag;
        urlPrefetchKnownVid_ = knownVideoId;
    }

    urlPrefetchThread_ = sceKernelCreateThread(
        "PSVH_TrlUrlPre",
        &VideoTrailerPlayer::urlPrefetchThreadEntry,
        0x10000100,
        96 * 1024,
        0,
        0,
        nullptr);
    if (urlPrefetchThread_ >= 0) {
        VideoTrailerPlayer* self = this;
        sceKernelStartThread(urlPrefetchThread_, sizeof(self), &self);
    }
}

void VideoTrailerPlayer::requestStop() {
    stopRequested_ = true;
    audioEnabled_ = false;
    stopCleanupPending_ = workerThread_ >= 0 || audioThread_ >= 0 || prefetchThread_ >= 0;
}

void VideoTrailerPlayer::finishStopIfReady() {
    if (!stopCleanupPending_) return;
    for (SceUID thread : {workerThread_, audioThread_, prefetchThread_}) {
        if (thread < 0) continue;
        SceUInt timeout = 0;
        const int result = sceKernelWaitThreadEnd(thread, nullptr, &timeout);
        if (result < 0 && static_cast<uint32_t>(result) != 0x80028021u) return;
    }
    stop();
    releaseGlTexture();
}

void VideoTrailerPlayer::stop() {
    requestStop();
    stopCleanupPending_ = false;

    if (workerThread_ >= 0) {
        sceKernelWaitThreadEnd(workerThread_, nullptr, nullptr);
        sceKernelDeleteThread(workerThread_);
        workerThread_ = -1;
    }

    if (audioThread_ >= 0) {
        sceKernelWaitThreadEnd(audioThread_, nullptr, nullptr);
        sceKernelDeleteThread(audioThread_);
        audioThread_ = -1;
    }

    if (prefetchThread_ >= 0) {
        sceKernelWaitThreadEnd(prefetchThread_, nullptr, nullptr);
        sceKernelDeleteThread(prefetchThread_);
        prefetchThread_ = -1;
    }

    audioActive_ = false;
    audioClockMs_ = 0;
    {
        VitaLockGuard rk(ringMutex_);
        ringBuf_.clear();
        ringHeadPos_ = 0;
        ringTailPos_ = 0;
        ringReadCursor_ = 0;
        ringProducerEof_ = false;
        ringProducerErr_ = false;
    }

    {
        VitaLockGuard lock(mutex_);
        closeAvPlayerLocked();
        resolvedVideoId_.clear();
    }

    pendingTexRelease_ = true;
    hasFrame_ = false;
    paused_ = false;
    durationMs_ = 0;
    curTimeMs_ = 0;
    pendingSeekDeltaMs_ = 0;
    avioPos_ = 0;
    audioActive_ = false;
    audioClockMs_ = 0;
    audioResetGen_ = 0;
    {
        VitaLockGuard fk(frameMutex_);
        pendingRgba_.clear();
        pendingFrameReady_ = false;
        pendingW_ = 0;
        pendingH_ = 0;
    }
    state_ = VideoTrailerState::Idle;
}

void VideoTrailerPlayer::togglePause() {
    setPaused(!paused_.load());
}

void VideoTrailerPlayer::setPaused(bool paused) {
    paused_.store(paused);
    VitaLockGuard lock(mutex_);
    if (isValidAvHandle(avHandle_)) {
        if (paused) sceAvPlayerPause(avHandle_);
        else sceAvPlayerResume(avHandle_);
    }
}

void VideoTrailerPlayer::seekRelativeMs(int64_t deltaMs) {
    pendingSeekDeltaMs_.fetch_add(deltaMs);
    VitaLockGuard lock(mutex_);
    if (!isValidAvHandle(avHandle_) || !sceAvPlayerIsActive(avHandle_)) return;
    int64_t cur = static_cast<int64_t>(sceAvPlayerCurrentTime(avHandle_));
    int64_t target = cur + deltaMs;
    if (target < 0) target = 0;
    uint64_t dur = durationMs_.load();
    if (dur > 1000 && static_cast<uint64_t>(target) > dur - 500) {
        target = static_cast<int64_t>(dur - 500);
    }
    sceAvPlayerJumpToTime(avHandle_, static_cast<uint64_t>(target));
}

uint64_t VideoTrailerPlayer::currentTimeMs() const {
    uint64_t ffMs = curTimeMs_.load();
    if (ffMs > 0) return ffMs;
    VitaLockGuard lock(mutex_);
    if (!isValidAvHandle(avHandle_) || !sceAvPlayerIsActive(avHandle_)) return 0;
    return sceAvPlayerCurrentTime(avHandle_);
}

void VideoTrailerPlayer::closeAvPlayerLocked() {
    if (isValidAvHandle(avHandle_)) {
        sceAvPlayerStop(avHandle_);
        sceAvPlayerClose(avHandle_);
        avHandle_ = 0;
    }
}

std::string VideoTrailerPlayer::activeVideoId() const {
    VitaLockGuard lock(mutex_);
    return resolvedVideoId_;
}

std::string VideoTrailerPlayer::lastError() const {
    VitaLockGuard lock(mutex_);
    return lastError_;
}

std::string VideoTrailerPlayer::statusLabel() const {
    switch (state_.load()) {
        case VideoTrailerState::Searching:
            return I18n::tr("Buscando tráiler HD...", "Finding HD trailer...");
        case VideoTrailerState::Buffering:
            return I18n::tr("Cargando vídeo MP4...", "Buffering MP4 video...");
        case VideoTrailerState::Playing:
            return paused_.load()
                ? I18n::tr("PAUSADO • Pulsa ✕ para reanudar", "PAUSED • Press ✕ to resume")
                : (audioEnabled_.load()
                    ? I18n::tr("EN VIVO • Audio ON", "LIVE • Audio ON")
                    : I18n::tr("EN VIVO • Pulsa ✕ para ver", "LIVE • Press ✕ to watch"));
        case VideoTrailerState::Unavailable:
            return I18n::tr("Reproducir Tráiler", "Play Trailer");
        default:
            return "";
    }
}

int VideoTrailerPlayer::workerThreadEntry(SceSize args, void* argp) {
    if (args >= sizeof(VideoTrailerPlayer*) && argp) {
        VideoTrailerPlayer* self = *reinterpret_cast<VideoTrailerPlayer**>(argp);
        if (self) self->runWorker();
    }
    return sceKernelExitDeleteThread(0);
}

int VideoTrailerPlayer::audioThreadEntry(SceSize args, void* argp) {
    if (args >= sizeof(VideoTrailerPlayer*) && argp) {
        VideoTrailerPlayer* self = *reinterpret_cast<VideoTrailerPlayer**>(argp);
        if (self) self->runAudioLoop();
    }
    return sceKernelExitDeleteThread(0);
}

int VideoTrailerPlayer::prefetchThreadEntry(SceSize args, void* argp) {
    if (args >= sizeof(VideoTrailerPlayer*) && argp) {
        VideoTrailerPlayer* self = *reinterpret_cast<VideoTrailerPlayer**>(argp);
        if (self) self->runPrefetchLoop();
    }
    return sceKernelExitDeleteThread(0);
}

int VideoTrailerPlayer::urlPrefetchThreadEntry(SceSize args, void* argp) {
    if (args >= sizeof(VideoTrailerPlayer*) && argp) {
        VideoTrailerPlayer* self = *reinterpret_cast<VideoTrailerPlayer**>(argp);
        if (self) self->runUrlPrefetch();
    }
    return sceKernelExitDeleteThread(0);
}

void VideoTrailerPlayer::runUrlPrefetch() {
    std::string key, title, plat, vid;
    {
        VitaLockGuard ck(prefetchCacheMutex_);
        key = urlPrefetchKey_;
        title = urlPrefetchTitle_;
        plat = urlPrefetchPlat_;
        vid = urlPrefetchKnownVid_;
    }
    if (key.empty() || urlPrefetchStop_.load()) return;

    std::string mp4Url, audioUrl;
    // 1) Lightweight Worker /api/trailer query
    if (!urlPrefetchStop_.load()) {
        std::string wUrl = std::string(DEFAULT_REVIEWS_API_URL) + "/api/trailer?q=" +
                           urlEncodeMini(title) + "&platform=" + urlEncodeMini(plat);
        std::string wBody;
        if (httpGetSmallJson(wUrl, wBody, &urlPrefetchStop_, 8)) {
            try {
                Json wj = Json::parse(wBody, nullptr, false);
                if (wj.is_object()) {
                    if (wj.contains("video_id") && wj["video_id"].is_string()) {
                        std::string cand = wj["video_id"].get<std::string>();
                        if (isValidYtId11(cand)) vid = cand;
                    }
                    if (wj.contains("mp4_url") && wj["mp4_url"].is_string()) {
                        std::string u = wj["mp4_url"].get<std::string>();
                        if (u.rfind("http", 0) == 0) mp4Url = u;
                    }
                }
            } catch (...) {}
        }
    }

    // 2) Fallback search via Invidious if videoId still unknown
    if (!isValidYtId11(vid) && !urlPrefetchStop_.load()) {
        std::string enc = urlEncodeMini(title + " " + plat + " official trailer");
        std::string body;
        if (httpGetSmallJson("https://yt.chocolatemoo53.com/api/v1/search?q=" + enc + "&type=video", body, &urlPrefetchStop_, 6)) {
            try {
                Json arr = Json::parse(body, nullptr, false);
                if (arr.is_array() && !arr.empty() && arr[0].is_object() &&
                    arr[0].contains("videoId") && arr[0]["videoId"].is_string()) {
                    std::string cand = arr[0]["videoId"].get<std::string>();
                    if (isValidYtId11(cand)) vid = cand;
                }
            } catch (...) {}
        }
    }

    if (!isValidYtId11(vid) || urlPrefetchStop_.load()) return;

    if (mp4Url.empty()) {
        resolveStreamMp4Url(vid, mp4Url, audioUrl);
    }

    if (!mp4Url.empty() && !urlPrefetchStop_.load()) {
        VitaLockGuard ck(prefetchCacheMutex_);
        if (prefetchCache_.size() > 32) prefetchCache_.clear();
        prefetchCache_[key] = PrefetchedTrailer{vid, mp4Url, audioUrl};
        appendVideoDebugLog("Prefetch cached 0ms stream for key=" + key + " vid=" + vid);
    }
}

bool VideoTrailerPlayer::resolveStreamMp4Url(const std::string& videoId,
                                             std::string& outMp4Url,
                                             std::string& outAudioUrl) {
    outMp4Url.clear();
    outAudioUrl.clear();
    if (!isValidYtId11(videoId)) return false;

    // 1) Rotate across active Invidious public instances (strict 6s timeout, progressive H.264/AAC MP4 ONLY: itag 18 or 22)
    static const char* const kInvidious[] = {
        "https://yt.chocolatemoo53.com",
        "https://inv.nadeko.net",
        "https://yewtu.be",
        "https://invidious.nerdvpn.de",
        "https://invidious.protokolla.fi"
    };

    for (const char* host : kInvidious) {
        if (stopRequested_) return false;
        std::string url = std::string(host) + "/api/v1/videos/" + videoId;
        std::string body;
        if (!httpGetSmallJson(url, body, &stopRequested_, 12)) continue;

        try {
            Json root = Json::parse(body, nullptr, false);
            if (!root.is_object()) continue;

            // Priority A: Progressive combined audio+video MP4 (H.264 + AAC) -> itag 18 (360p) or 22 (720p)
            if (root.contains("formatStreams") && root["formatStreams"].is_array()) {
                std::string url360, url720;
                for (const auto& f : root["formatStreams"]) {
                    if (!f.is_object()) continue;
                    std::string itag = f.contains("itag") && f["itag"].is_string() ? f["itag"].get<std::string>() : "";
                    std::string u = f.contains("url") && f["url"].is_string() ? f["url"].get<std::string>() : "";
                    if (u.empty()) continue;
                    if (itag == "18") url360 = u;
                    else if (itag == "22") url720 = u;
                }
                if (!url360.empty()) {
                    outMp4Url = url360;
                    appendVideoDebugLog("Resolved progressive 360p (itag=18) via " + std::string(host));
                    return true;
                }
                if (!url720.empty()) {
                    outMp4Url = url720;
                    appendVideoDebugLog("Resolved progressive 720p (itag=22) via " + std::string(host));
                    return true;
                }
            }

            // Priority B: Direct H.264 MP4 (360p itag=134) + companion AAC-LC audio (itag=140) from residential IP
            if (root.contains("adaptiveFormats") && root["adaptiveFormats"].is_array()) {
                std::string u360, u480, u720, uAudio;
                for (const auto& f : root["adaptiveFormats"]) {
                    if (!f.is_object()) continue;
                    std::string type = f.contains("type") && f["type"].is_string() ? f["type"].get<std::string>() : "";
                    std::string itag = f.contains("itag") && f["itag"].is_string() ? f["itag"].get<std::string>() : "";
                    std::string u = f.contains("url") && f["url"].is_string() ? f["url"].get<std::string>() : "";
                    if (u.empty()) continue;
                    if (itag == "140" && uAudio.empty() && type.find("audio/mp4") != std::string::npos) {
                        uAudio = u;
                    }
                    if (type.find("video/mp4") == std::string::npos || type.find("avc1") == std::string::npos) continue;
                    if (itag == "134" && u360.empty()) u360 = u;
                    else if (itag == "135" && u480.empty()) u480 = u;
                    else if ((itag == "136" || itag == "298") && u720.empty()) u720 = u;
                }
                if (!u360.empty()) {
                    outMp4Url = u360;
                    outAudioUrl = uAudio;
                    appendVideoDebugLog("Resolved H.264 360p (itag=134) + AAC=" + std::string(uAudio.empty() ? "0" : "1") +
                                        " via " + std::string(host));
                    return true;
                }
                if (!u480.empty()) {
                    outMp4Url = u480;
                    outAudioUrl = uAudio;
                    appendVideoDebugLog("Resolved H.264 480p (itag=135) + AAC=" + std::string(uAudio.empty() ? "0" : "1") +
                                        " via " + std::string(host));
                    return true;
                }
                if (!u720.empty()) {
                    outMp4Url = u720;
                    outAudioUrl = uAudio;
                    appendVideoDebugLog("Resolved H.264 720p (itag=136) + AAC=" + std::string(uAudio.empty() ? "0" : "1") +
                                        " via " + std::string(host));
                    return true;
                }
            }
        } catch (...) {}
    }

    // 2) Piped public API rotation (strict 6s timeout, progressive MP4 audio+video ONLY, <= 720p)
    static const char* const kPiped[] = {
        "https://pipedapi.kavin.rocks",
        "https://pipedapi.adminforge.de",
        "https://api.piped.private.coffee"
    };
    for (const char* host : kPiped) {
        if (stopRequested_) return false;
        std::string url = std::string(host) + "/streams/" + videoId;
        std::string body;
        if (!httpGetSmallJson(url, body, &stopRequested_, 6)) continue;
        try {
            Json root = Json::parse(body, nullptr, false);
            if (!root.is_object() || !root.contains("videoStreams") || !root["videoStreams"].is_array()) continue;
            std::string bestProg360, bestProg720;
            for (const auto& f : root["videoStreams"]) {
                if (!f.is_object()) continue;
                bool videoOnly = f.contains("videoOnly") && f["videoOnly"].is_boolean() ? f["videoOnly"].get<bool>() : true;
                if (videoOnly) continue; // Ignore DASH video-only streams
                std::string mime = f.contains("mimeType") && f["mimeType"].is_string() ? f["mimeType"].get<std::string>() : "";
                if (mime.find("video/mp4") == std::string::npos) continue;
                int h = f.contains("height") && f["height"].is_number_integer() ? f["height"].get<int>() : 0;
                if (h <= 0 || h > 720) continue;
                std::string u = f.contains("url") && f["url"].is_string() ? f["url"].get<std::string>() : "";
                if (u.empty()) continue;
                if (h <= 360) bestProg360 = u;
                else bestProg720 = u;
            }
            if (!bestProg360.empty()) {
                outMp4Url = bestProg360;
                appendVideoDebugLog("Resolved Piped progressive 360p via " + std::string(host));
                return true;
            }
            if (!bestProg720.empty()) {
                outMp4Url = bestProg720;
                appendVideoDebugLog("Resolved Piped progressive 720p via " + std::string(host));
                return true;
            }
        } catch (...) {}
    }

    appendVideoDebugLog("No progressive MP4 (itag 18/22) available for videoId=" + videoId);
    return false;
}

int VideoTrailerPlayer::avFileOpen(void* p, const char* /*filename*/) {
    auto* self = static_cast<VideoTrailerPlayer*>(p);
    if (!self) return -1;

    VitaLockGuard ioLock(self->ioMutex_);
    if (self->streamCurl_) {
        curl_easy_cleanup(static_cast<CURL*>(self->streamCurl_));
        self->streamCurl_ = nullptr;
    }
    self->streamEffectiveUrl_.clear();
    self->streamTotalBytes_ = 0;
    self->readAheadStart_ = 0;
    self->readAheadLen_ = 0;
    self->readAheadBuf_.clear();
    {
        VitaLockGuard rk(self->ringMutex_);
        self->ringBuf_.resize(kRingCapacity);
        self->ringHeadPos_ = 0;
        self->ringTailPos_ = 0;
        self->ringReadCursor_ = 0;
        self->ringSeekGen_ = 0;
        self->ringProducerEof_ = false;
        self->ringProducerErr_ = false;
    }

    if (self->streamSourceUrl_.empty()) return -1;

    // Probe total size & effective redirect URL via Range: bytes=0-0 (works on CDNs that reject HEAD too!)
    struct ProbeHdrCtx {
        uint64_t contentLength = 0;
        uint64_t contentRangeTotal = 0;
    } pctx{};

    auto hdrCb = +[](char* b, size_t sz, size_t nitems, void* ud) -> size_t {
        const size_t tot = sz * nitems;
        auto* ctx = static_cast<ProbeHdrCtx*>(ud);
        std::string ln(b, tot);
        for (char& ch : ln) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (ln.rfind("http/", 0) == 0) {
            ctx->contentLength = 0;
            ctx->contentRangeTotal = 0;
        } else if (ln.rfind("content-length:", 0) == 0) {
            uint64_t v = std::strtoull(ln.c_str() + 15, nullptr, 10);
            if (v > 0) ctx->contentLength = v;
        } else if (ln.rfind("content-range:", 0) == 0) {
            size_t sl = ln.find('/');
            if (sl != std::string::npos) {
                uint64_t v = std::strtoull(ln.c_str() + sl + 1, nullptr, 10);
                if (v > 0) ctx->contentRangeTotal = v;
            }
        }
        return tot;
    };
    auto discardWrCb = +[](void*, size_t sz, size_t nmemb, void*) -> size_t {
        return sz * nmemb;
    };

    CURL* curl = curl_easy_init();
    if (!curl) return -1;

    curl_easy_setopt(curl, CURLOPT_URL, self->streamSourceUrl_.c_str());
    curl_easy_setopt(curl, CURLOPT_RANGE, "0-0");
    curl_easy_setopt(curl, CURLOPT_TCP_NODELAY, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 8L);
    curl_easy_setopt(curl, CURLOPT_CAINFO, "app0:assets/certs/roots.pem");
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 6L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curlProgressAbortCb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &self->stopRequested_);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36");
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, hdrCb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &pctx);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, discardWrCb);

    CURLcode res = curl_easy_perform(curl);
    long httpCode = 0;
    char* eff = nullptr;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &eff);

    uint64_t total = (pctx.contentRangeTotal > 0) ? pctx.contentRangeTotal : pctx.contentLength;
    std::string finalUrl = (eff && *eff) ? std::string(eff) : self->streamSourceUrl_;

    if (res != CURLE_OK || (httpCode != 200 && httpCode != 206) || total < 4096) {
        appendVideoDebugLog("avFileOpen FAILED curl=" + std::to_string(static_cast<int>(res)) +
                            " http=" + std::to_string(httpCode) +
                            " size=" + std::to_string(total));
        curl_easy_cleanup(curl);
        return -1;
    }

    self->streamEffectiveUrl_ = finalUrl;
    self->streamTotalBytes_ = total;
    self->streamCurl_ = curl; // Keep persistent HTTP/1.1+TLS connection alive!

    appendVideoDebugLog("avFileOpen OK (1MB Ring RAM) http=" + std::to_string(httpCode) +
                        " size=" + std::to_string(total));
    return 0;
}

int VideoTrailerPlayer::avFileClose(void* p) {
    auto* self = static_cast<VideoTrailerPlayer*>(p);
    if (!self) return 0;
    VitaLockGuard ioLock(self->ioMutex_);
    if (self->streamCurl_) {
        curl_easy_cleanup(static_cast<CURL*>(self->streamCurl_));
        self->streamCurl_ = nullptr;
    }
    self->readAheadBuf_.clear();
    self->readAheadStart_ = 0;
    self->readAheadLen_ = 0;
    return 0;
}

uint64_t VideoTrailerPlayer::avFileSize(void* p) {
    auto* self = static_cast<VideoTrailerPlayer*>(p);
    if (!self) return 0;
    VitaLockGuard ioLock(self->ioMutex_);
    return self->streamTotalBytes_;
}

int VideoTrailerPlayer::avFileReadOffset(void* p, uint8_t* buffer, uint64_t position, uint32_t length) {
    auto* self = static_cast<VideoTrailerPlayer*>(p);
    if (!self || !buffer || length == 0 || self->stopRequested_.load()) return 0;

    uint64_t totalSize = 0;
    {
        VitaLockGuard ioLock(self->ioMutex_);
        if (self->streamEffectiveUrl_.empty()) return 0;
        totalSize = self->streamTotalBytes_;
    }
    if (position >= totalSize) return 0;

    uint32_t want = length;
    if (position + want > totalSize) {
        want = static_cast<uint32_t>(totalSize - position);
    }

    // Zero-latency read directly from our 1 MB circular RAM ring buffer (fed continuously by producer thread)
    while (!self->stopRequested_.load()) {
        {
            VitaLockGuard rk(self->ringMutex_);
            if (self->ringBuf_.size() < kRingCapacity) return -1;

            // If consumer jumped outside current ring window (seek or loop), reset producer to exact target offset
            const bool beforeHead = (position < self->ringHeadPos_);
            const bool farAhead = (position > self->ringTailPos_ + 64 * 1024ULL);
            if (beforeHead || farAhead) {
                self->ringHeadPos_ = position;
                self->ringTailPos_ = position;
                self->ringReadCursor_ = position;
                self->ringSeekGen_++;
                self->ringProducerEof_ = false;
                self->ringProducerErr_ = false;
            } else if (position >= self->ringHeadPos_ && position < self->ringTailPos_) {
                const uint64_t avail = self->ringTailPos_ - position;
                const uint32_t take = static_cast<uint32_t>(std::min<uint64_t>(want, avail));
                const size_t startIdx = static_cast<size_t>(position % kRingCapacity);
                const size_t firstPart = std::min<size_t>(take, kRingCapacity - startIdx);
                std::memcpy(buffer, self->ringBuf_.data() + startIdx, firstPart);
                if (firstPart < take) {
                    std::memcpy(buffer + firstPart, self->ringBuf_.data(), take - firstPart);
                }
                self->ringReadCursor_ = position + take;
                return static_cast<int>(take);
            } else if (self->ringProducerEof_ || self->ringProducerErr_) {
                return self->ringProducerErr_ ? -1 : 0;
            }
        }
        sceKernelDelayThread(2000); // 2 ms wait for incoming producer bytes
    }
    return 0;
}

void VideoTrailerPlayer::runPrefetchLoop() {
    CURL* curl = curl_easy_init();
    if (!curl) return;

    struct RingSink {
        VideoTrailerPlayer* self = nullptr;
        uint32_t startGen = 0;
        uint64_t writePos = 0;
    };

    auto ringWrCb = +[](void* ptr, size_t sz, size_t nmemb, void* ud) -> size_t {
        auto* s = static_cast<RingSink*>(ud);
        const size_t tot = sz * nmemb;
        if (!s || !s->self || s->self->stopRequested_.load()) return 0;
        auto* self = s->self;
        const auto* src = static_cast<const uint8_t*>(ptr);

        size_t written = 0;
        while (written < tot && !self->stopRequested_.load()) {
            {
                VitaLockGuard rk(self->ringMutex_);
                if (self->ringSeekGen_ != s->startGen) return 0; // Abort transfer on seek!
                if (self->ringBuf_.size() < kRingCapacity) return 0;

                // Ensure we never overwrite unread bytes ahead of ringReadCursor_
                const uint64_t safeHead = (self->ringReadCursor_ > 64 * 1024ULL)
                    ? (self->ringReadCursor_ - 64 * 1024ULL)
                    : 0ULL;
                if (self->ringHeadPos_ < safeHead) {
                    self->ringHeadPos_ = std::min(safeHead, self->ringTailPos_);
                }
                const uint64_t used = (self->ringTailPos_ > self->ringHeadPos_)
                    ? (self->ringTailPos_ - self->ringHeadPos_)
                    : 0ULL;
                if (used < kRingCapacity) {
                    const size_t freeSpace = static_cast<size_t>(kRingCapacity - used);
                    const size_t chunk = std::min(tot - written, freeSpace);
                    const size_t dstIdx = static_cast<size_t>(s->writePos % kRingCapacity);
                    const size_t firstPart = std::min(chunk, kRingCapacity - dstIdx);
                    std::memcpy(self->ringBuf_.data() + dstIdx, src + written, firstPart);
                    if (firstPart < chunk) {
                        std::memcpy(self->ringBuf_.data(), src + written + firstPart, chunk - firstPart);
                    }
                    s->writePos += chunk;
                    self->ringTailPos_ = s->writePos;
                    written += chunk;
                    continue;
                }
            }
            sceKernelDelayThread(3000);
        }
        return written;
    };

    while (!stopRequested_.load()) {
        std::string url;
        uint64_t total = 0;
        {
            VitaLockGuard ioLock(ioMutex_);
            url = streamEffectiveUrl_;
            total = streamTotalBytes_;
        }
        if (url.empty() || total == 0) {
            sceKernelDelayThread(10 * 1000);
            continue;
        }

        uint64_t fetchStart = 0;
        uint32_t gen = 0;
        bool needFetch = false;
        {
            VitaLockGuard rk(ringMutex_);
            const uint64_t safeHead = (ringReadCursor_ > 64 * 1024ULL)
                ? (ringReadCursor_ - 64 * 1024ULL)
                : 0ULL;
            if (ringHeadPos_ < safeHead) {
                ringHeadPos_ = std::min(safeHead, ringTailPos_);
            }
            const uint64_t bufferedAhead = (ringTailPos_ > ringReadCursor_)
                ? (ringTailPos_ - ringReadCursor_)
                : 0ULL;

            if (ringTailPos_ >= total) {
                ringProducerEof_ = true;
            } else if (bufferedAhead + kRingChunkBytes <= kRingCapacity - 64 * 1024ULL) {
                fetchStart = ringTailPos_;
                gen = ringSeekGen_;
                needFetch = true;
            }
        }

        if (!needFetch) {
            sceKernelDelayThread(8 * 1000);
            continue;
        }

        uint64_t endPos = fetchStart + static_cast<uint64_t>(kRingChunkBytes) - 1ULL;
        if (endPos >= total) endPos = total - 1ULL;

        char rangeBuf[64];
        sceClibSnprintf(rangeBuf, sizeof(rangeBuf), "%llu-%llu",
                        static_cast<unsigned long long>(fetchStart),
                        static_cast<unsigned long long>(endPos));

        RingSink sink{this, gen, fetchStart};

        // Keep persistent HTTP/1.1+TLS connection alive with TCP_NODELAY + 128 KB socket buffer!
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_RANGE, rangeBuf);
        curl_easy_setopt(curl, CURLOPT_TCP_NODELAY, 1L);
        curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
        curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 131072L);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 6L);
        curl_easy_setopt(curl, CURLOPT_CAINFO, "app0:assets/certs/roots.pem");
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 12L);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36");
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, ringWrCb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curlProgressAbortCb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &stopRequested_);

        CURLcode res = curl_easy_perform(curl);
        if (res != CURLE_OK && sink.writePos == fetchStart && !stopRequested_.load()) {
            VitaLockGuard rk(ringMutex_);
            if (ringSeekGen_ == gen) {
                ringProducerErr_ = true;
            }
            sceKernelDelayThread(30 * 1000);
        }
    }

    curl_easy_cleanup(curl);
}

namespace {

inline uint16_t rdBE16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}
inline uint32_t rdBE32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}
inline uint64_t rdBE64(const uint8_t* p) {
    return (static_cast<uint64_t>(rdBE32(p)) << 32) | rdBE32(p + 4);
}
constexpr uint32_t mp4Tag(char a, char b, char c, char d) {
    return (static_cast<uint32_t>(static_cast<uint8_t>(a)) << 24) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 8) |
           static_cast<uint32_t>(static_cast<uint8_t>(d));
}

struct Mp4TrackInfo {
    uint32_t movieTimescale = 1000;
    uint64_t movieDuration = 0;
    uint32_t trackTimescale = 30000;
    uint32_t defaultSampleDuration = 1000;
    uint32_t defaultSampleSize = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint8_t nalLenSize = 4;
    std::vector<uint8_t> spsPpsAnnexB;
};

void parseMp4MoovBoxes(const uint8_t* data, size_t off, size_t end, Mp4TrackInfo& out) {
    while (off + 8 <= end) {
        uint64_t sz = rdBE32(data + off);
        uint32_t typ = rdBE32(data + off + 4);
        size_t hdr = 8;
        if (sz == 1) {
            if (off + 16 > end) break;
            sz = rdBE64(data + off + 8);
            hdr = 16;
        } else if (sz == 0) {
            sz = end - off;
        }
        if (sz < hdr || off + sz > end) break;
        const size_t body = off + hdr;
        const size_t next = static_cast<size_t>(off + sz);

        if (typ == mp4Tag('m','o','o','v') || typ == mp4Tag('m','v','e','x') ||
            typ == mp4Tag('t','r','a','k') || typ == mp4Tag('m','d','i','a') ||
            typ == mp4Tag('m','i','n','f') || typ == mp4Tag('s','t','b','l')) {
            parseMp4MoovBoxes(data, body, next, out);
        } else if (typ == mp4Tag('s','t','s','d')) {
            if (body + 8 < next) parseMp4MoovBoxes(data, body + 8, next, out);
        } else if (typ == mp4Tag('a','v','c','1') || typ == mp4Tag('a','v','c','3')) {
            if (body + 78 <= next) {
                out.width = rdBE16(data + body + 24);
                out.height = rdBE16(data + body + 26);
                parseMp4MoovBoxes(data, body + 78, next, out);
            }
        } else if (typ == mp4Tag('a','v','c','C')) {
            if (body + 7 <= next) {
                const uint8_t* c = data + body;
                const size_t clen = next - body;
                out.nalLenSize = static_cast<uint8_t>((c[4] & 0x03) + 1);
                size_t p = 5;
                out.spsPpsAnnexB.clear();
                uint8_t numSps = c[p++] & 0x1F;
                for (uint8_t i = 0; i < numSps && p + 2 <= clen; ++i) {
                    uint16_t sl = rdBE16(c + p); p += 2;
                    if (p + sl > clen) break;
                    out.spsPpsAnnexB.push_back(0); out.spsPpsAnnexB.push_back(0);
                    out.spsPpsAnnexB.push_back(0); out.spsPpsAnnexB.push_back(1);
                    out.spsPpsAnnexB.insert(out.spsPpsAnnexB.end(), c + p, c + p + sl);
                    p += sl;
                }
                if (p < clen) {
                    uint8_t numPps = c[p++];
                    for (uint8_t i = 0; i < numPps && p + 2 <= clen; ++i) {
                        uint16_t pl = rdBE16(c + p); p += 2;
                        if (p + pl > clen) break;
                        out.spsPpsAnnexB.push_back(0); out.spsPpsAnnexB.push_back(0);
                        out.spsPpsAnnexB.push_back(0); out.spsPpsAnnexB.push_back(1);
                        out.spsPpsAnnexB.insert(out.spsPpsAnnexB.end(), c + p, c + p + pl);
                        p += pl;
                    }
                }
            }
        } else if (typ == mp4Tag('m','v','h','d')) {
            if (body + 20 <= next) {
                uint8_t ver = data[body];
                if (ver == 0 && body + 20 <= next) {
                    out.movieTimescale = rdBE32(data + body + 12);
                    out.movieDuration = rdBE32(data + body + 16);
                } else if (ver == 1 && body + 32 <= next) {
                    out.movieTimescale = rdBE32(data + body + 20);
                    out.movieDuration = rdBE64(data + body + 24);
                }
            }
        } else if (typ == mp4Tag('m','d','h','d')) {
            if (body + 20 <= next) {
                uint8_t ver = data[body];
                if (ver == 0 && body + 16 <= next) {
                    uint32_t ts = rdBE32(data + body + 12);
                    if (ts > 0) out.trackTimescale = ts;
                } else if (ver == 1 && body + 24 <= next) {
                    uint32_t ts = rdBE32(data + body + 20);
                    if (ts > 0) out.trackTimescale = ts;
                }
            }
        } else if (typ == mp4Tag('t','r','e','x')) {
            if (body + 20 <= next) {
                uint32_t dd = rdBE32(data + body + 12);
                uint32_t ds = rdBE32(data + body + 16);
                if (dd > 0) out.defaultSampleDuration = dd;
                if (ds > 0) out.defaultSampleSize = ds;
            }
        }
        off = next;
    }
}

struct FragSample {
    uint64_t fileOffset = 0;
    uint32_t size = 0;
    uint32_t duration = 0;
};

void parseMp4MoofSamples(const uint8_t* data, size_t len, uint64_t moofFileOffset,
                         const Mp4TrackInfo& track, std::vector<FragSample>& outSamples) {
    outSamples.clear();
    size_t off = 8; // skip 'moof' header
    while (off + 8 <= len) {
        uint64_t sz = rdBE32(data + off);
        uint32_t typ = rdBE32(data + off + 4);
        size_t hdr = 8;
        if (sz == 1 && off + 16 <= len) { sz = rdBE64(data + off + 8); hdr = 16; }
        if (sz < hdr || off + sz > len) break;
        const size_t body = off + hdr;
        const size_t next = static_cast<size_t>(off + sz);

        if (typ == mp4Tag('t','r','a','f')) {
            uint64_t baseDataOffset = moofFileOffset;
            uint32_t defDur = track.defaultSampleDuration;
            uint32_t defSize = track.defaultSampleSize;

            size_t toff = body;
            while (toff + 8 <= next) {
                uint64_t tsz = rdBE32(data + toff);
                uint32_t ttyp = rdBE32(data + toff + 4);
                size_t thdr = 8;
                if (tsz == 1 && toff + 16 <= next) { tsz = rdBE64(data + toff + 8); thdr = 16; }
                if (tsz < thdr || toff + tsz > next) break;
                const size_t tbody = toff + thdr;
                const size_t tnext = static_cast<size_t>(toff + tsz);

                if (ttyp == mp4Tag('t','f','h','d') && tbody + 8 <= tnext) {
                    uint32_t fl = rdBE32(data + tbody) & 0x00FFFFFFU;
                    size_t p = tbody + 8;
                    if (fl & 0x000001U) { if (p + 8 <= tnext) baseDataOffset = rdBE64(data + p); p += 8; }
                    if (fl & 0x000002U) p += 4;
                    if (fl & 0x000008U) { if (p + 4 <= tnext) defDur = rdBE32(data + p); p += 4; }
                    if (fl & 0x000010U) { if (p + 4 <= tnext) defSize = rdBE32(data + p); p += 4; }
                } else if (ttyp == mp4Tag('t','r','u','n') && tbody + 8 <= tnext) {
                    uint32_t fl = rdBE32(data + tbody) & 0x00FFFFFFU;
                    uint32_t cnt = rdBE32(data + tbody + 4);
                    size_t p = tbody + 8;
                    int32_t dataOff = 0;
                    if (fl & 0x000001U) {
                        if (p + 4 <= tnext) dataOff = static_cast<int32_t>(rdBE32(data + p));
                        p += 4;
                    }
                    if (fl & 0x000004U) p += 4; // first_sample_flags

                    uint64_t curFileOff = static_cast<uint64_t>(static_cast<int64_t>(baseDataOffset) + dataOff);
                    outSamples.reserve(outSamples.size() + cnt);
                    for (uint32_t i = 0; i < cnt; ++i) {
                        uint32_t sd = defDur;
                        uint32_t ss = defSize;
                        if (fl & 0x000100U) { if (p + 4 > tnext) break; sd = rdBE32(data + p); p += 4; }
                        if (fl & 0x000200U) { if (p + 4 > tnext) break; ss = rdBE32(data + p); p += 4; }
                        if (fl & 0x000400U) { if (p + 4 > tnext) break; p += 4; }
                        if (fl & 0x000800U) { if (p + 4 > tnext) break; p += 4; }
                        if (ss > 0) {
                            outSamples.push_back({curFileOff, ss, sd > 0 ? sd : defDur});
                            curFileOff += ss;
                        }
                    }
                }
                toff = tnext;
            }
        }
        off = next;
    }
}

} // namespace

bool VideoTrailerPlayer::runHwVideodecLoop(const std::string& streamUrl,
                                           const std::string& audioUrl,
                                           std::string& outErr) {
    outErr.clear();

    {
        VitaLockGuard ioLock(ioMutex_);
        streamSourceUrl_ = streamUrl;
    }
    audioStreamUrl_ = audioUrl;

    if (avFileOpen(this, "stream://trailer.mp4") < 0) {
        outErr = "avFileOpen_failed";
        return false;
    }

    // Launch background 512 KB async prefetch thread so network chunks arrive BEFORE the decoder needs them
    prefetchThread_ = sceKernelCreateThread(
        "PSVH_TrailerPre",
        &VideoTrailerPlayer::prefetchThreadEntry,
        0x10000100,
        64 * 1024,
        0,
        0,
        nullptr);
    if (prefetchThread_ >= 0) {
        VideoTrailerPlayer* self = this;
        sceKernelStartThread(prefetchThread_, sizeof(self), &self);
    }

    const uint64_t totalSize = avFileSize(this);
    auto readExact = [&](uint64_t pos, uint8_t* dst, size_t len) -> bool {
        size_t got = 0;
        while (got < len && !stopRequested_.load()) {
            int n = avFileReadOffset(this, dst + got, pos + got, static_cast<uint32_t>(len - got));
            if (n <= 0) return false;
            got += static_cast<size_t>(n);
        }
        return got == len;
    };

    // 1) Parse top-level boxes until we find 'moov' (typically at byte 28, ~700 bytes!)
    Mp4TrackInfo track{};
    uint64_t scanPos = 0;
    uint64_t afterMoovPos = 0;
    bool foundMoov = false;

    while (scanPos + 8 <= totalSize && !stopRequested_.load()) {
        uint8_t hdr[16];
        if (!readExact(scanPos, hdr, 8)) break;
        uint64_t boxSz = rdBE32(hdr);
        uint32_t boxTyp = rdBE32(hdr + 4);
        size_t hdrLen = 8;
        if (boxSz == 1) {
            if (!readExact(scanPos + 8, hdr + 8, 8)) break;
            boxSz = rdBE64(hdr + 8);
            hdrLen = 16;
        } else if (boxSz == 0) {
            boxSz = totalSize - scanPos;
        }
        if (boxSz < hdrLen || scanPos + boxSz > totalSize) break;

        if (boxTyp == mp4Tag('m','o','o','v')) {
            if (boxSz > 2 * 1024 * 1024) {
                outErr = "moov_too_large";
                avFileClose(this);
                return false;
            }
            std::vector<uint8_t> moovBuf(static_cast<size_t>(boxSz));
            if (!readExact(scanPos, moovBuf.data(), moovBuf.size())) {
                outErr = "moov_read_failed";
                avFileClose(this);
                return false;
            }
            parseMp4MoovBoxes(moovBuf.data(), 0, moovBuf.size(), track);
            foundMoov = true;
            afterMoovPos = scanPos + boxSz;
            break;
        }
        scanPos += boxSz;
    }

    if (!foundMoov || track.width == 0 || track.height == 0 || track.spsPpsAnnexB.empty()) {
        outErr = "mp4_moov_avcC_missing";
        avFileClose(this);
        return false;
    }

    if (track.movieTimescale > 0 && track.movieDuration > 0) {
        durationMs_.store((track.movieDuration * 1000ULL) / track.movieTimescale);
    }

    // 2) Initialize PS Vita hardware H.264 decoder (SceVideodec -> RGBA8888 directly in silicon!)
    sceSysmoduleLoadModule(SCE_SYSMODULE_AVCDEC);
    {
        SceKernelFreeMemorySizeInfo fmi{};
        fmi.size = sizeof(fmi);
        sceKernelGetFreeMemorySize(&fmi);
        char mlog[128];
        sceClibSnprintf(mlog, sizeof(mlog), "FreeMem before SceVideodec: user=%dKB cdram=%dKB phycont=%dKB",
                        fmi.size_user / 1024, fmi.size_cdram / 1024, fmi.size_phycont / 1024);
        appendVideoDebugLog(mlog);
    }

    const uint32_t srcW = track.width;
    const uint32_t srcH = track.height;
    const uint32_t alignedW = (srcW + 15U) & ~15U;
    const uint32_t alignedH = (srcH + 15U) & ~15U;
    constexpr uint32_t kRefFrames = 5;

    SceVideodecQueryInitInfoHwAvcdec vInit{};
    vInit.size = sizeof(vInit);
    vInit.horizontal = alignedW;
    vInit.vertical = alignedH;
    vInit.numOfRefFrames = kRefFrames;
    vInit.numOfStreams = 1;

    int r = sceVideodecInitLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC, &vInit);
    if (r < 0 && r != static_cast<int>(SCE_VIDEODEC_ERROR_ALREADY_USED)) {
        char ebuf[64];
        sceClibSnprintf(ebuf, sizeof(ebuf), "sceVideodecInit=0x%08X", static_cast<unsigned>(r));
        outErr = ebuf;
        avFileClose(this);
        return false;
    }

    SceAvcdecQueryDecoderInfo qInfo{};
    qInfo.horizontal = alignedW;
    qInfo.vertical = alignedH;
    qInfo.numOfRefFrames = kRefFrames;

    SceAvcdecDecoderInfo decInfo{};
    r = sceAvcdecQueryDecoderMemSize(SCE_VIDEODEC_TYPE_HW_AVCDEC, &qInfo, &decInfo);
    if (r < 0 || decInfo.frameMemSize == 0) {
        char ebuf[64];
        sceClibSnprintf(ebuf, sizeof(ebuf), "avcQueryMem=0x%08X", static_cast<unsigned>(r));
        outErr = ebuf;
        sceVideodecTermLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC);
        avFileClose(this);
        return false;
    }

    const uint32_t frmAllocSz = (decInfo.frameMemSize + 0xFFFFFU) & ~0xFFFFFU;
    SceUID frameMemUid = sceKernelAllocMemBlock("PSVH_AvcFrm", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, frmAllocSz, nullptr);
    void* frameMemBase = nullptr;
    if (frameMemUid < 0 || sceKernelGetMemBlockBase(frameMemUid, &frameMemBase) < 0 || !frameMemBase) {
        if (frameMemUid >= 0) sceKernelFreeMemBlock(frameMemUid);
        outErr = "avc_frame_phycont_oom";
        sceVideodecTermLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC);
        avFileClose(this);
        return false;
    }

    SceAvcdecCtrl ctrl{};
    ctrl.frameBuf.pBuf = frameMemBase;
    ctrl.frameBuf.size = decInfo.frameMemSize;
    r = sceAvcdecCreateDecoder(SCE_VIDEODEC_TYPE_HW_AVCDEC, &ctrl, &qInfo);
    if (r < 0) {
        char ebuf[64];
        sceClibSnprintf(ebuf, sizeof(ebuf), "avcCreate=0x%08X", static_cast<unsigned>(r));
        outErr = ebuf;
        sceKernelFreeMemBlock(frameMemUid);
        sceVideodecTermLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC);
        avFileClose(this);
        return false;
    }

    const uint32_t outRgbaBytes = alignedW * alignedH * 4U;
    const uint32_t outAllocSz = (outRgbaBytes + 0xFFFFFU) & ~0xFFFFFU;
    SceUID outMemUid = sceKernelAllocMemBlock("PSVH_AvcOut", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, outAllocSz, nullptr);
    void* outMemBase = nullptr;
    if (outMemUid < 0 || sceKernelGetMemBlockBase(outMemUid, &outMemBase) < 0 || !outMemBase) {
        if (outMemUid >= 0) sceKernelFreeMemBlock(outMemUid);
        sceAvcdecDeleteDecoder(&ctrl);
        sceKernelFreeMemBlock(frameMemUid);
        sceVideodecTermLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC);
        outErr = "avc_out_phycont_oom";
        avFileClose(this);
        return false;
    }

    size_t esCap = 256 * 1024;
    auto* esBuf = static_cast<uint8_t*>(memalign(256, esCap));
    if (!esBuf) {
        sceKernelFreeMemBlock(outMemUid);
        sceAvcdecDeleteDecoder(&ctrl);
        sceKernelFreeMemBlock(frameMemUid);
        sceVideodecTermLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC);
        outErr = "avc_es_oom";
        avFileClose(this);
        return false;
    }

    {
        char logBuf[128];
        sceClibSnprintf(logBuf, sizeof(logBuf), "SceVideodec HW OK: %ux%u (aligned %ux%u) frm=%uKB spsPps=%uB dur=%llums",
                        srcW, srcH, alignedW, alignedH,
                        static_cast<unsigned>(decInfo.frameMemSize / 1024),
                        static_cast<unsigned>(track.spsPpsAnnexB.size()),
                        static_cast<unsigned long long>(durationMs_.load()));
        appendVideoDebugLog(logBuf);
    }

    std::vector<uint8_t> moofBuf;
    std::vector<FragSample> samples;
    std::vector<uint8_t> rawSample;
    std::vector<uint8_t> rgbaTmp(static_cast<size_t>(srcW) * static_cast<size_t>(srcH) * 4);

    state_ = VideoTrailerState::Playing;

    // Launch companion hardware AAC-LC stereo audio thread (itag=140 -> SceAudiodec -> SceAudioOut)
    if (!audioStreamUrl_.empty() && audioThread_ < 0) {
        audioThread_ = sceKernelCreateThread(
            "PSVH_TrailerAud",
            &VideoTrailerPlayer::audioThreadEntry,
            0x10000100,
            128 * 1024,
            0,
            0,
            nullptr);
        if (audioThread_ >= 0) {
            VideoTrailerPlayer* self = this;
            sceKernelStartThread(audioThread_, sizeof(self), &self);
        }
    }

    bool decodedAnyFrame = false;
    bool sentInitialSpsPps = false;
    uint64_t boxPos = afterMoovPos;
    uint64_t firstMoofPos = 0;
    uint64_t accTimeTicks = 0;
    uint64_t nextFrameDueUs = sceKernelGetProcessTimeWide();

    while (!stopRequested_.load()) {
        if (boxPos + 8 > totalSize) {
            if (!decodedAnyFrame || firstMoofPos == 0) break;
            boxPos = firstMoofPos;
            accTimeTicks = 0;
            curTimeMs_.store(0);
            audioResetGen_.fetch_add(1);
            sentInitialSpsPps = false;
            nextFrameDueUs = sceKernelGetProcessTimeWide();
            continue;
        }

        uint8_t bhdr[16];
        if (!readExact(boxPos, bhdr, 8)) break;
        uint64_t boxSz = rdBE32(bhdr);
        uint32_t boxTyp = rdBE32(bhdr + 4);
        size_t hdrLen = 8;
        if (boxSz == 1) {
            if (!readExact(boxPos + 8, bhdr + 8, 8)) break;
            boxSz = rdBE64(bhdr + 8);
            hdrLen = 16;
        } else if (boxSz == 0) {
            boxSz = totalSize - boxPos;
        }
        if (boxSz < hdrLen || boxPos + boxSz > totalSize) break;

        if (boxTyp == mp4Tag('m','o','o','f') && boxSz <= 512 * 1024) {
            if (firstMoofPos == 0) firstMoofPos = boxPos;
            moofBuf.resize(static_cast<size_t>(boxSz));
            if (!readExact(boxPos, moofBuf.data(), moofBuf.size())) break;

            parseMp4MoofSamples(moofBuf.data(), moofBuf.size(), boxPos, track, samples);

            // Handle relative seek (+10s / -10s) at fragment granularity cleanly
            int64_t seekDelta = pendingSeekDeltaMs_.exchange(0);
            if (seekDelta < 0 && firstMoofPos > 0) {
                boxPos = firstMoofPos;
                accTimeTicks = 0;
                curTimeMs_.store(0);
                sentInitialSpsPps = false;
                nextFrameDueUs = sceKernelGetProcessTimeWide();
                continue;
            }
            if (seekDelta > 0) {
                uint64_t fragTicks = 0;
                for (const auto& s : samples) fragTicks += s.duration;
                accTimeTicks += fragTicks;
                curTimeMs_.store((accTimeTicks * 1000ULL) / std::max<uint32_t>(1U, track.trackTimescale));
                boxPos += boxSz;
                nextFrameDueUs = sceKernelGetProcessTimeWide();
                continue;
            }

            for (const auto& s : samples) {
                if (stopRequested_.load()) break;

                while (paused_.load() && !stopRequested_.load()) {
                    sceKernelDelayThread(20 * 1000);
                    nextFrameDueUs = sceKernelGetProcessTimeWide();
                }
                if (stopRequested_.load()) break;
                if (pendingSeekDeltaMs_.load() != 0) break;

                if (s.size == 0 || s.size > 1024 * 1024) continue;
                rawSample.resize(s.size);
                if (!readExact(s.fileOffset, rawSample.data(), s.size)) {
                    stopRequested_ = true;
                    break;
                }

                // Convert AVCC length-prefixed NALUs -> Annex-B (00 00 00 01)
                const size_t maxNeeded = track.spsPpsAnnexB.size() + s.size + 64;
                if (maxNeeded > esCap) {
                    esCap = (maxNeeded + 4095) & ~static_cast<size_t>(4095);
                    free(esBuf);
                    esBuf = static_cast<uint8_t*>(memalign(256, esCap));
                    if (!esBuf) break;
                }

                // Scan once to see if this sample contains an IDR slice (NALU type 5)
                bool isIdr = false;
                {
                    size_t sp = 0;
                    const uint8_t nls = track.nalLenSize;
                    while (sp + nls <= s.size) {
                        uint32_t nl = 0;
                        for (uint8_t k = 0; k < nls; ++k) nl = (nl << 8) | rawSample[sp + k];
                        sp += nls;
                        if (nl == 0 || sp + nl > s.size) break;
                        if ((rawSample[sp] & 0x1F) == 5) isIdr = true;
                        sp += nl;
                    }
                }

                size_t esLen = 0;
                if (!sentInitialSpsPps || isIdr) {
                    std::memcpy(esBuf, track.spsPpsAnnexB.data(), track.spsPpsAnnexB.size());
                    esLen += track.spsPpsAnnexB.size();
                    sentInitialSpsPps = true;
                }

                {
                    size_t sp = 0;
                    const uint8_t nls = track.nalLenSize;
                    while (sp + nls <= s.size) {
                        uint32_t nl = 0;
                        for (uint8_t k = 0; k < nls; ++k) nl = (nl << 8) | rawSample[sp + k];
                        sp += nls;
                        if (nl == 0 || sp + nl > s.size) break;
                        if (esLen + 4 + nl > esCap) break;
                        esBuf[esLen++] = 0;
                        esBuf[esLen++] = 0;
                        esBuf[esLen++] = 0;
                        esBuf[esLen++] = 1;
                        std::memcpy(esBuf + esLen, rawSample.data() + sp, nl);
                        esLen += nl;
                        sp += nl;
                    }
                }

                if (esLen > 0) {
                    SceAvcdecAu au{};
                    au.pts.upper = 0xFFFFFFFFU;
                    au.pts.lower = 0xFFFFFFFFU;
                    au.dts.upper = 0xFFFFFFFFU;
                    au.dts.lower = 0xFFFFFFFFU;
                    au.es.pBuf = esBuf;
                    au.es.size = static_cast<uint32_t>(esLen);

                    SceAvcdecPicture pic{};
                    pic.size = sizeof(pic);
                    pic.frame.pixelType = SCE_AVCDEC_PIXELFORMAT_RGBA8888;
                    pic.frame.framePitch = alignedW;
                    pic.frame.frameWidth = alignedW;
                    pic.frame.frameHeight = alignedH;
                    pic.frame.opt.rgba.alpha = 255;
                    pic.frame.opt.rgba.cscCoefficient = 0;
                    pic.frame.pPicture[0] = outMemBase;

                    SceAvcdecPicture* picPtr = &pic;
                    SceAvcdecArrayPicture arr{};
                    arr.numOfElm = 1;
                    arr.pPicture = &picPtr;

                    int dr = sceAvcdecDecode(&ctrl, &au, &arr);
                    if (dr >= 0 && arr.numOfOutput > 0) {
                        const auto* srcRows = static_cast<const uint8_t*>(outMemBase);
                        const size_t srcStride = static_cast<size_t>(alignedW) * 4;
                        const size_t dstStride = static_cast<size_t>(srcW) * 4;
                        if (srcStride == dstStride) {
                            // Fast single-call NEON memcpy (640x360 has alignedW == srcW == 640!)
                            std::memcpy(rgbaTmp.data(), srcRows, dstStride * srcH);
                        } else {
                            for (uint32_t y = 0; y < srcH; ++y) {
                                std::memcpy(rgbaTmp.data() + y * dstStride, srcRows + y * srcStride, dstStride);
                            }
                        }

                        {
                            VitaLockGuard fk(frameMutex_);
                            pendingRgba_.swap(rgbaTmp);
                            if (rgbaTmp.size() != dstStride * srcH) {
                                rgbaTmp.resize(dstStride * srcH);
                            }
                            pendingW_ = static_cast<int>(srcW);
                            pendingH_ = static_cast<int>(srcH);
                            pendingFrameReady_ = true;
                        }

                        if (!decodedAnyFrame) {
                            decodedAnyFrame = true;
                            appendVideoDebugLog("SceVideodec HW first RGBA frame decoded!");
                        }

                        const uint64_t frameUs = (static_cast<uint64_t>(s.duration) * 1000000ULL) /
                                                 std::max<uint32_t>(1U, track.trackTimescale);
                        const uint64_t vidMs = (accTimeTicks * 1000ULL) / std::max<uint32_t>(1U, track.trackTimescale);

                        if (audioActive_.load()) {
                            // Sync smoothly to hardware AAC audio clock (lip-sync!)
                            uint64_t audMs = audioClockMs_.load();
                            if (vidMs > audMs + 8ULL && vidMs < audMs + 1500ULL) {
                                uint64_t waitUs = (vidMs - audMs) * 1000ULL;
                                if (waitUs > 80000ULL) waitUs = 80000ULL;
                                while (waitUs > 0 && !stopRequested_.load() && !paused_.load()) {
                                    uint64_t step = std::min<uint64_t>(waitUs, 6000ULL);
                                    sceKernelDelayThread(static_cast<SceUInt>(step));
                                    waitUs -= step;
                                }
                            }
                            nextFrameDueUs = sceKernelGetProcessTimeWide();
                        } else {
                            nextFrameDueUs += (frameUs > 5000ULL && frameUs < 100000ULL) ? frameUs : 33333ULL;
                            uint64_t nowUs = sceKernelGetProcessTimeWide();
                            if (nextFrameDueUs > nowUs) {
                                uint64_t waitUs = nextFrameDueUs - nowUs;
                                if (waitUs > 100000ULL) {
                                    waitUs = 33333ULL;
                                    nextFrameDueUs = nowUs + waitUs;
                                }
                                while (waitUs > 0 && !stopRequested_.load() && !paused_.load()) {
                                    uint64_t step = std::min<uint64_t>(waitUs, 6000ULL);
                                    sceKernelDelayThread(static_cast<SceUInt>(step));
                                    waitUs -= step;
                                }
                            } else if (nowUs - nextFrameDueUs > 200000ULL) {
                                nextFrameDueUs = nowUs;
                            }
                        }
                    } else if (dr < 0 && !decodedAnyFrame) {
                        char ebuf[64];
                        sceClibSnprintf(ebuf, sizeof(ebuf), "avcDecode=0x%08X", static_cast<unsigned>(dr));
                        appendVideoDebugLog(ebuf);
                    }
                }

                accTimeTicks += s.duration;
                curTimeMs_.store((accTimeTicks * 1000ULL) / std::max<uint32_t>(1U, track.trackTimescale));
            }
        }

        boxPos += boxSz;
    }

    if (esBuf) free(esBuf);
    sceKernelFreeMemBlock(outMemUid);
    sceAvcdecDeleteDecoder(&ctrl);
    sceKernelFreeMemBlock(frameMemUid);
    sceVideodecTermLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC);
    avFileClose(this);

    if (!decodedAnyFrame && !stopRequested_.load()) {
        outErr = "hw_videodec_no_frames";
        return false;
    }
    return true;
}

void VideoTrailerPlayer::runWorker() {
    std::string cacheKey, title, plat, vid;
    {
        VitaLockGuard lock(mutex_);
        cacheKey = reqCacheKey_;
        title = reqTitle_;
        plat = reqPlatform_;
        vid = reqKnownVideoId_;
        lastError_.clear();
    }

    auto setErr = [&](const std::string& e) {
        {
            VitaLockGuard lock(mutex_);
            lastError_ = e;
        }
        appendVideoDebugLog("ERROR: " + e);
    };

    // 0) Instant 0 ms hit from Game Hub silent prefetch cache!
    std::string mp4Url;
    std::string audioUrl;
    if (!cacheKey.empty()) {
        VitaLockGuard ck(prefetchCacheMutex_);
        auto it = prefetchCache_.find(cacheKey);
        if (it != prefetchCache_.end() && !it->second.mp4Url.empty()) {
            vid = it->second.videoId;
            mp4Url = it->second.mp4Url;
            audioUrl = it->second.audioUrl;
            appendVideoDebugLog("Prefetch HIT (0ms start!) key=" + cacheKey + " vid=" + vid);
        }
    }

    // 1) Query Cloudflare Worker (/api/trailer?q=<TITLE>&platform=<PLAT>) — JSON-only + 24h edge cache
    if (mp4Url.empty() && !stopRequested_) {
        std::string wUrl = std::string(DEFAULT_REVIEWS_API_URL) + "/api/trailer?q=" +
                           urlEncodeMini(title) + "&platform=" + urlEncodeMini(plat);
        std::string wBody;
        if (httpGetSmallJson(wUrl, wBody, &stopRequested_, 14)) {
            try {
                Json wj = Json::parse(wBody, nullptr, false);
                if (wj.is_object()) {
                    if (wj.contains("video_id") && wj["video_id"].is_string()) {
                        std::string cand = wj["video_id"].get<std::string>();
                        if (isValidYtId11(cand)) vid = cand;
                    }
                    if (wj.contains("mp4_url") && wj["mp4_url"].is_string()) {
                        std::string u = wj["mp4_url"].get<std::string>();
                        if (u.rfind("http", 0) == 0) mp4Url = u;
                    }
                    appendVideoDebugLog("Worker /api/trailer ok=" +
                                        std::string(wj.value("ok", false) ? "true" : "false") +
                                        " vid=" + vid + " hasMp4=" + (mp4Url.empty() ? "0" : "1"));
                }
            } catch (...) {
                setErr("Worker JSON parse error");
            }
        } else {
            appendVideoDebugLog("Worker /api/trailer timeout/net error, falling back to direct search");
        }
    }

    // 2) Fallback: if videoId still empty, search via Invidious / YouTube CONSENT
    if (!isValidYtId11(vid) && !stopRequested_) {
        std::string query = title + " " + plat + " official trailer";
        std::string enc = urlEncodeMini(query);
        static const char* const kSearchHosts[] = {
            "https://yt.chocolatemoo53.com",
            "https://inv.nadeko.net"
        };
        for (const char* host : kSearchHosts) {
            if (stopRequested_) break;
            std::string body;
            if (httpGetSmallJson(std::string(host) + "/api/v1/search?q=" + enc + "&type=video", body, &stopRequested_, 6)) {
                try {
                    Json arr = Json::parse(body, nullptr, false);
                    if (arr.is_array() && !arr.empty() && arr[0].is_object() &&
                        arr[0].contains("videoId") && arr[0]["videoId"].is_string()) {
                        std::string cand = arr[0]["videoId"].get<std::string>();
                        if (isValidYtId11(cand)) {
                            vid = cand;
                            break;
                        }
                    }
                } catch (...) {}
            }
        }
        if (!isValidYtId11(vid) && !stopRequested_) {
            CURL* curl = curl_easy_init();
            if (curl) {
                std::string html;
                std::string ytUrl = "https://www.youtube.com/results?search_query=" + enc;
                struct curl_slist* hdrs = nullptr;
                hdrs = curl_slist_append(hdrs, "Cookie: CONSENT=YES+cb.20210328-17-p0.en+FX+667");
                curl_easy_setopt(curl, CURLOPT_URL, ytUrl.c_str());
                curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
                curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
                curl_easy_setopt(curl, CURLOPT_CAINFO, "app0:assets/certs/roots.pem");
                curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
                curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
                curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
                curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
                curl_easy_setopt(curl, CURLOPT_TIMEOUT, 7L);
                curl_easy_setopt(curl, CURLOPT_USERAGENT, "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36");
                curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteStrCb);
                curl_easy_setopt(curl, CURLOPT_WRITEDATA, &html);
                curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
                curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curlProgressAbortCb);
                curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &stopRequested_);
                curl_easy_perform(curl);
                curl_slist_free_all(hdrs);
                curl_easy_cleanup(curl);

                const char* needle = "\"videoId\":\"";
                size_t p = html.find(needle);
                if (p != std::string::npos && p + 11 + 11 <= html.size()) {
                    std::string cand = html.substr(p + 11, 11);
                    if (isValidYtId11(cand)) vid = cand;
                }
            }
        }
    }

    if (!isValidYtId11(vid) || stopRequested_) {
        setErr("video_id_not_found");
        state_ = VideoTrailerState::Unavailable;
        return;
    }

    {
        VitaLockGuard lock(mutex_);
        resolvedVideoId_ = vid;
    }

    state_ = VideoTrailerState::Buffering;
    if (mp4Url.empty()) {
        if (!resolveStreamMp4Url(vid, mp4Url, audioUrl) || stopRequested_) {
            setErr("no_mp4_stream (vid=" + vid + ")");
            state_ = VideoTrailerState::Unavailable;
            return;
        }
        if (!cacheKey.empty() && !mp4Url.empty()) {
            VitaLockGuard ck(prefetchCacheMutex_);
            if (prefetchCache_.size() > 32) prefetchCache_.clear();
            prefetchCache_[cacheKey] = PrefetchedTrailer{vid, mp4Url, audioUrl};
        }
    }

    std::string playErr;
    if (!runHwVideodecLoop(mp4Url, audioUrl, playErr) && !stopRequested_) {
        setErr(playErr.empty() ? ("SceVideodec_open_failed (vid=" + vid + ")") : playErr);
        state_ = VideoTrailerState::Unavailable;
    }
}

void VideoTrailerPlayer::runAudioLoop() {
    const std::string srcUrl = audioStreamUrl_;
    if (srcUrl.empty() || stopRequested_.load()) return;

    // Independent 256 KB RAM HTTP Range reader for companion AAC-LC audio (itag=140)
    CURL* curl = curl_easy_init();
    if (!curl) return;

    struct ProbeHdrCtx {
        uint64_t contentLength = 0;
        uint64_t contentRangeTotal = 0;
    } pctx{};
    auto hdrCb = +[](char* b, size_t sz, size_t nitems, void* ud) -> size_t {
        const size_t tot = sz * nitems;
        auto* ctx = static_cast<ProbeHdrCtx*>(ud);
        std::string ln(b, tot);
        for (char& ch : ln) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (ln.rfind("http/", 0) == 0) {
            ctx->contentLength = 0;
            ctx->contentRangeTotal = 0;
        } else if (ln.rfind("content-length:", 0) == 0) {
            uint64_t v = std::strtoull(ln.c_str() + 15, nullptr, 10);
            if (v > 0) ctx->contentLength = v;
        } else if (ln.rfind("content-range:", 0) == 0) {
            size_t sl = ln.find('/');
            if (sl != std::string::npos) {
                uint64_t v = std::strtoull(ln.c_str() + sl + 1, nullptr, 10);
                if (v > 0) ctx->contentRangeTotal = v;
            }
        }
        return tot;
    };
    auto discardCb = +[](void*, size_t sz, size_t nmemb, void*) -> size_t { return sz * nmemb; };

    curl_easy_setopt(curl, CURLOPT_URL, srcUrl.c_str());
    curl_easy_setopt(curl, CURLOPT_RANGE, "0-0");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 6L);
    curl_easy_setopt(curl, CURLOPT_CAINFO, "app0:assets/certs/roots.pem");
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36");
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, hdrCb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &pctx);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, discardCb);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curlProgressAbortCb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &stopRequested_);

    CURLcode res = curl_easy_perform(curl);
    long code = 0;
    char* eff = nullptr;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &eff);
    const uint64_t totalSize = (pctx.contentRangeTotal > 0) ? pctx.contentRangeTotal : pctx.contentLength;
    const std::string effUrl = (eff && *eff) ? std::string(eff) : srcUrl;

    if (res != CURLE_OK || (code != 200 && code != 206) || totalSize < 1024) {
        appendVideoDebugLog("AAC audio probe failed http=" + std::to_string(code));
        curl_easy_cleanup(curl);
        return;
    }

    constexpr size_t kAudBufSz = 256 * 1024;
    std::vector<uint8_t> audCache(kAudBufSz);
    uint64_t cacheStart = 0;
    size_t cacheLen = 0;

    auto readAudExact = [&](uint64_t pos, uint8_t* dst, size_t len) -> bool {
        size_t got = 0;
        while (got < len && !stopRequested_.load()) {
            const uint64_t curPos = pos + got;
            if (curPos >= totalSize) return false;
            const size_t want = static_cast<size_t>(std::min<uint64_t>(len - got, totalSize - curPos));

            if (cacheLen > 0 && curPos >= cacheStart && (curPos + want) <= (cacheStart + cacheLen)) {
                std::memcpy(dst + got, audCache.data() + static_cast<size_t>(curPos - cacheStart), want);
                got += want;
                continue;
            }

            const size_t fetchLen = std::max<size_t>(kAudBufSz, want);
            uint64_t endPos = curPos + fetchLen - 1ULL;
            if (endPos >= totalSize) endPos = totalSize - 1ULL;
            const size_t expected = static_cast<size_t>(endPos - curPos + 1ULL);
            if (audCache.size() < expected) audCache.resize(expected);

            struct Sink {
                uint8_t* d = nullptr;
                size_t cap = 0;
                size_t pos = 0;
                std::atomic<bool>* stop = nullptr;
            } sink{audCache.data(), expected, 0, &stopRequested_};

            auto wrCb = +[](void* ptr, size_t sz, size_t nmemb, void* ud) -> size_t {
                auto* s = static_cast<Sink*>(ud);
                const size_t tot = sz * nmemb;
                if (!s || !s->d || (s->stop && s->stop->load())) return 0;
                size_t tk = std::min(tot, s->cap - s->pos);
                if (tk > 0) { std::memcpy(s->d + s->pos, ptr, tk); s->pos += tk; }
                return tot;
            };

            char rbuf[64];
            sceClibSnprintf(rbuf, sizeof(rbuf), "%llu-%llu",
                            static_cast<unsigned long long>(curPos),
                            static_cast<unsigned long long>(endPos));

            curl_easy_reset(curl);
            curl_easy_setopt(curl, CURLOPT_URL, effUrl.c_str());
            curl_easy_setopt(curl, CURLOPT_RANGE, rbuf);
            curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
            curl_easy_setopt(curl, CURLOPT_CAINFO, "app0:assets/certs/roots.pem");
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
            curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
            curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
            curl_easy_setopt(curl, CURLOPT_USERAGENT, "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36");
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, wrCb);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
            curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curlProgressAbortCb);
            curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &stopRequested_);

            CURLcode r2 = curl_easy_perform(curl);
            if (r2 != CURLE_OK && sink.pos == 0) return false;
            cacheStart = curPos;
            cacheLen = sink.pos;
            const size_t take = std::min<size_t>(want, sink.pos);
            if (take == 0) return false;
            std::memcpy(dst + got, audCache.data(), take);
            got += take;
        }
        return got == len;
    };

    // Parse audio moov -> mdhd timescale (typically 44100 Hz)
    Mp4TrackInfo audTrack{};
    audTrack.trackTimescale = 44100;
    audTrack.defaultSampleDuration = 1024;
    uint64_t scanPos = 0;
    uint64_t afterMoovPos = 0;
    bool foundMoov = false;

    while (scanPos + 8 <= totalSize && !stopRequested_.load()) {
        uint8_t hdr[16];
        if (!readAudExact(scanPos, hdr, 8)) break;
        uint64_t boxSz = rdBE32(hdr);
        uint32_t boxTyp = rdBE32(hdr + 4);
        size_t hdrLen = 8;
        if (boxSz == 1) {
            if (!readAudExact(scanPos + 8, hdr + 8, 8)) break;
            boxSz = rdBE64(hdr + 8);
            hdrLen = 16;
        } else if (boxSz == 0) {
            boxSz = totalSize - scanPos;
        }
        if (boxSz < hdrLen || scanPos + boxSz > totalSize) break;
        if (boxTyp == mp4Tag('m','o','o','v') && boxSz <= 512 * 1024) {
            std::vector<uint8_t> mb(static_cast<size_t>(boxSz));
            if (readAudExact(scanPos, mb.data(), mb.size())) {
                parseMp4MoovBoxes(mb.data(), 0, mb.size(), audTrack);
                foundMoov = true;
                afterMoovPos = scanPos + boxSz;
            }
            break;
        }
        scanPos += boxSz;
    }

    if (!foundMoov || stopRequested_.load()) {
        curl_easy_cleanup(curl);
        return;
    }

    const uint32_t sampleRate = (audTrack.trackTimescale == 48000U) ? 48000U : 44100U;

    // Initialize PS Vita hardware AAC-LC decoder (SceAudiodec)
    SceAudiodecInitParam initParam{};
    initParam.size = sizeof(initParam.aac);
    initParam.aac.totalStreams = 1;
    int ar = sceAudiodecInitLibrary(SCE_AUDIODEC_TYPE_AAC, &initParam);
    if (ar < 0 && ar != static_cast<int>(SCE_AUDIODEC_ERROR_ALREADY_INITIALIZED)) {
        char ebuf[64];
        sceClibSnprintf(ebuf, sizeof(ebuf), "sceAudiodecInit=0x%08X", static_cast<unsigned>(ar));
        appendVideoDebugLog(ebuf);
        curl_easy_cleanup(curl);
        return;
    }

    const size_t esAllocSz = SCE_AUDIODEC_ROUND_UP(SCE_AUDIODEC_AAC_MAX_ES_SIZE);
    const size_t pcmAllocSz = SCE_AUDIODEC_ROUND_UP(SCE_AUDIODEC_AAC_MAX_SAMPLES * 2 * 2);
    auto* esBuf = static_cast<uint8_t*>(memalign(SCE_AUDIODEC_ALIGNMENT_SIZE, esAllocSz));
    auto* pcmBuf = static_cast<int16_t*>(memalign(SCE_AUDIODEC_ALIGNMENT_SIZE, pcmAllocSz));
    auto* silenceBuf = static_cast<int16_t*>(memalign(SCE_AUDIODEC_ALIGNMENT_SIZE, pcmAllocSz));
    if (!esBuf || !pcmBuf || !silenceBuf) {
        free(esBuf); free(pcmBuf); free(silenceBuf);
        sceAudiodecTermLibrary(SCE_AUDIODEC_TYPE_AAC);
        curl_easy_cleanup(curl);
        return;
    }
    std::memset(silenceBuf, 0, pcmAllocSz);

    SceAudiodecInfo aacInfo{};
    aacInfo.size = sizeof(aacInfo.aac);
    aacInfo.aac.isAdts = 0; // Raw AAC-LC Access Units straight from MP4 mdat!
    aacInfo.aac.ch = 2;
    aacInfo.aac.samplingRate = sampleRate;
    aacInfo.aac.isSbr = 0;

    SceAudiodecCtrl aCtrl{};
    aCtrl.size = sizeof(aCtrl);
    aCtrl.pEs = esBuf;
    aCtrl.maxEsSize = SCE_AUDIODEC_AAC_MAX_ES_SIZE;
    aCtrl.pPcm = pcmBuf;
    aCtrl.maxPcmSize = SCE_AUDIODEC_AAC_MAX_SAMPLES * 2 * 2;
    aCtrl.wordLength = SCE_AUDIODEC_WORD_LENGTH_16BITS;
    aCtrl.pInfo = &aacInfo;

    ar = sceAudiodecCreateDecoder(&aCtrl, SCE_AUDIODEC_TYPE_AAC);
    if (ar < 0) {
        char ebuf[64];
        sceClibSnprintf(ebuf, sizeof(ebuf), "sceAudiodecCreate=0x%08X", static_cast<unsigned>(ar));
        appendVideoDebugLog(ebuf);
        free(esBuf); free(pcmBuf); free(silenceBuf);
        sceAudiodecTermLibrary(SCE_AUDIODEC_TYPE_AAC);
        curl_easy_cleanup(curl);
        return;
    }

    // On PS Vita, SCE_AUDIO_OUT_PORT_TYPE_MAIN requires 48000 Hz (44100 Hz returns 0x80260005),
    // and supports multiple concurrent ports without colliding with AudioBgm's BGM port!
    constexpr int kOutRate = 48000;
    constexpr int kOutGrain = 1024;
    int audioPort = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, kOutGrain, kOutRate, SCE_AUDIO_OUT_MODE_STEREO);
    if (audioPort >= 0) {
        int vols[2] = {SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB};
        sceAudioOutSetVolume(audioPort,
                             static_cast<SceAudioOutChannelFlag>(SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH),
                             vols);
    }

    appendVideoDebugLog("SceAudiodec AAC-LC HW stereo OK (in=" + std::to_string(sampleRate) +
                        "Hz -> out=48000Hz port=" + std::to_string(audioPort) + ")");

    std::vector<uint8_t> moofBuf;
    std::vector<FragSample> samples;
    std::vector<int16_t> outRing(kOutGrain * 2, 0);
    size_t outRingPos = 0;
    double resampPhase = 0.0;
    const double resampStep = static_cast<double>(sampleRate) / static_cast<double>(kOutRate);
    uint64_t boxPos = afterMoovPos;
    uint64_t firstMoofPos = 0;
    uint64_t accSamples = 0;
    uint32_t seenResetGen = audioResetGen_.load();

    audioActive_.store(audioPort >= 0);

    while (!stopRequested_.load() && audioPort >= 0) {
        uint32_t curGen = audioResetGen_.load();
        if (curGen != seenResetGen && firstMoofPos > 0) {
            seenResetGen = curGen;
            boxPos = firstMoofPos;
            accSamples = 0;
            outRingPos = 0;
            resampPhase = 0.0;
            audioClockMs_.store(0);
            sceAudiodecClearContext(&aCtrl);
        }

        if (boxPos + 8 > totalSize) {
            if (firstMoofPos == 0) break;
            boxPos = firstMoofPos;
            accSamples = 0;
            outRingPos = 0;
            resampPhase = 0.0;
            audioClockMs_.store(0);
            sceAudiodecClearContext(&aCtrl);
            continue;
        }

        uint8_t bhdr[16];
        if (!readAudExact(boxPos, bhdr, 8)) break;
        uint64_t boxSz = rdBE32(bhdr);
        uint32_t boxTyp = rdBE32(bhdr + 4);
        size_t hdrLen = 8;
        if (boxSz == 1) {
            if (!readAudExact(boxPos + 8, bhdr + 8, 8)) break;
            boxSz = rdBE64(bhdr + 8);
            hdrLen = 16;
        } else if (boxSz == 0) {
            boxSz = totalSize - boxPos;
        }
        if (boxSz < hdrLen || boxPos + boxSz > totalSize) break;

        if (boxTyp == mp4Tag('m','o','o','f') && boxSz <= 512 * 1024) {
            if (firstMoofPos == 0) firstMoofPos = boxPos;
            moofBuf.resize(static_cast<size_t>(boxSz));
            if (!readAudExact(boxPos, moofBuf.data(), moofBuf.size())) break;

            parseMp4MoofSamples(moofBuf.data(), moofBuf.size(), boxPos, audTrack, samples);

            for (const auto& s : samples) {
                if (stopRequested_.load()) break;
                if (audioResetGen_.load() != seenResetGen) break;

                while (paused_.load() && !stopRequested_.load()) {
                    sceKernelDelayThread(20 * 1000);
                }
                if (stopRequested_.load()) break;

                if (s.size == 0 || s.size > SCE_AUDIODEC_AAC_MAX_ES_SIZE) continue;
                if (!readAudExact(s.fileOffset, esBuf, s.size)) {
                    stopRequested_ = true;
                    break;
                }

                aCtrl.inputEsSize = s.size;
                int decR = sceAudiodecDecode(&aCtrl);
                if (decR >= 0 && aCtrl.outputPcmSize >= 4) {
                    const uint32_t inFrames = aCtrl.outputPcmSize / 4U; // stereo 16-bit = 4 bytes/frame
                    const bool audible = audioEnabled_.load();
                    if (sampleRate == kOutRate && inFrames == kOutGrain) {
                        sceAudioOutOutput(audioPort, audible ? static_cast<const void*>(pcmBuf)
                                                             : static_cast<const void*>(silenceBuf));
                        accSamples += kOutGrain;
                        audioClockMs_.store((accSamples * 1000ULL) / kOutRate);
                    } else {
                        while (resampPhase < static_cast<double>(inFrames)) {
                            const uint32_t idx0 = static_cast<uint32_t>(resampPhase);
                            const uint32_t idx1 = (idx0 + 1U < inFrames) ? (idx0 + 1U) : idx0;
                            const double frac = resampPhase - static_cast<double>(idx0);
                            if (audible) {
                                const float l0 = static_cast<float>(pcmBuf[idx0 * 2 + 0]);
                                const float l1 = static_cast<float>(pcmBuf[idx1 * 2 + 0]);
                                const float r0 = static_cast<float>(pcmBuf[idx0 * 2 + 1]);
                                const float r1 = static_cast<float>(pcmBuf[idx1 * 2 + 1]);
                                outRing[outRingPos * 2 + 0] = static_cast<int16_t>(l0 + (l1 - l0) * frac);
                                outRing[outRingPos * 2 + 1] = static_cast<int16_t>(r0 + (r1 - r0) * frac);
                            } else {
                                outRing[outRingPos * 2 + 0] = 0;
                                outRing[outRingPos * 2 + 1] = 0;
                            }
                            ++outRingPos;
                            resampPhase += resampStep;
                            if (outRingPos == kOutGrain) {
                                sceAudioOutOutput(audioPort, outRing.data());
                                outRingPos = 0;
                                accSamples += kOutGrain;
                                audioClockMs_.store((accSamples * 1000ULL) / kOutRate);
                            }
                        }
                        resampPhase -= static_cast<double>(inFrames);
                    }
                }
            }
        }
        boxPos += boxSz;
    }

    audioActive_.store(false);
    if (audioPort >= 0) sceAudioOutReleasePort(audioPort);
    sceAudiodecDeleteDecoder(&aCtrl);
    sceAudiodecTermLibrary(SCE_AUDIODEC_TYPE_AAC);
    free(esBuf);
    free(pcmBuf);
    free(silenceBuf);
    curl_easy_cleanup(curl);
}

void VideoTrailerPlayer::convertNv12ToRgba(const uint8_t* nv12, int srcW, int srcH,
                                           int dstW, int dstH, uint8_t* outRgba) {
    const uint8_t* yPlane = nv12;
    const uint8_t* uvPlane = nv12 + static_cast<size_t>(srcW) * static_cast<size_t>(srcH);

    auto clampU8 = [](int v) -> uint8_t {
        if (v < 0) return 0;
        if (v > 255) return 255;
        return static_cast<uint8_t>(v);
    };

    for (int dy = 0; dy < dstH; ++dy) {
        const int sy = (dy * srcH) / dstH;
        const uint8_t* yRow = yPlane + static_cast<size_t>(sy) * static_cast<size_t>(srcW);
        const uint8_t* uvRow = uvPlane + static_cast<size_t>(sy >> 1) * static_cast<size_t>(srcW);
        uint8_t* dstRow = outRgba + static_cast<size_t>(dy) * static_cast<size_t>(dstW) * 4;

        for (int dx = 0; dx < dstW; ++dx) {
            const int sx = (dx * srcW) / dstW;
            const int Y = static_cast<int>(yRow[sx]) - 16;
            const int uvIdx = (sx & ~1);
            const int U = static_cast<int>(uvRow[uvIdx]) - 128;
            const int V = static_cast<int>(uvRow[uvIdx + 1]) - 128;

            const int C = (Y > 0 ? Y : 0) * 298;
            const int r = (C + 409 * V + 128) >> 8;
            const int g = (C - 100 * U - 208 * V + 128) >> 8;
            const int b = (C + 516 * U + 128) >> 8;

            dstRow[dx * 4 + 0] = clampU8(r);
            dstRow[dx * 4 + 1] = clampU8(g);
            dstRow[dx * 4 + 2] = clampU8(b);
            dstRow[dx * 4 + 3] = 255;
        }
    }
}

void VideoTrailerPlayer::updateOnRenderThread() {
    if (pendingTexRelease_) {
        releaseGlTexture();
    }

    if (state_.load() != VideoTrailerState::Playing) return;

    int dstW = 0;
    int dstH = 0;
    {
        VitaLockGuard fk(frameMutex_);
        if (!pendingFrameReady_ || pendingW_ <= 0 || pendingH_ <= 0 ||
            pendingRgba_.size() < static_cast<size_t>(pendingW_) * static_cast<size_t>(pendingH_) * 4) {
            return;
        }
        rgbaBuf_.swap(pendingRgba_);
        dstW = pendingW_;
        dstH = pendingH_;
        pendingFrameReady_ = false;
    }

    const bool needCreate = (videoTex_ == 0 || texW_ != dstW || texH_ != dstH);
    if (needCreate) {
        if (videoTex_ == 0) {
            glGenTextures(1, &videoTex_);
        }
        glBindTexture(GL_TEXTURE_2D, videoTex_);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, dstW, dstH, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgbaBuf_.data());
        texW_ = dstW;
        texH_ = dstH;
    } else {
        glBindTexture(GL_TEXTURE_2D, videoTex_);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, dstW, dstH, GL_RGBA, GL_UNSIGNED_BYTE, rgbaBuf_.data());
    }
    hasFrame_ = true;
}

} // namespace ps5
