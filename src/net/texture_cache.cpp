#include "net/texture_cache.hpp"
#include "common/vita_file_replace.hpp"
#include "system/boot_log.hpp"

#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_PSD
#define STBI_NO_TGA
#define STBI_NO_HDR
#define STBI_NO_PIC
#define STBI_NO_PNM
#include "stb_image.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <memory>
#include <new>

namespace ps5 {

namespace {

size_t curlWriteVecCb(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* vec = static_cast<std::vector<uint8_t>*>(userdata);
    const size_t total = size * nmemb;
    // Cap single cover/banner download at 4 MB to protect Vita RAM
    if (!vec || vec->size() + total > 4 * 1024 * 1024) return 0;
    const auto* bytes = static_cast<const uint8_t*>(ptr);
    vec->insert(vec->end(), bytes, bytes + total);
    return total;
}

void stbiWriteToVec(void* context, void* data, int size) {
    auto* vec = static_cast<std::vector<uint8_t>*>(context);
    if (vec && data && size > 0) {
        const auto* bytes = static_cast<const uint8_t*>(data);
        vec->insert(vec->end(), bytes, bytes + size);
    }
}

} // namespace

TextureCache::~TextureCache() {
    shutdown();
}

void TextureCache::curlShareLockCb(CURL* handle, curl_lock_data data, curl_lock_access access, void* userptr) {
    (void)handle;
    (void)access;
    auto* self = static_cast<TextureCache*>(userptr);
    if (!self) return;
    const int idx = static_cast<int>(data);
    if (idx >= 0 && idx < CURL_LOCK_DATA_LAST) {
        self->shareMutexes_[idx].lock();
    }
}

void TextureCache::curlShareUnlockCb(CURL* handle, curl_lock_data data, void* userptr) {
    (void)handle;
    auto* self = static_cast<TextureCache*>(userptr);
    if (!self) return;
    const int idx = static_cast<int>(data);
    if (idx >= 0 && idx < CURL_LOCK_DATA_LAST) {
        self->shareMutexes_[idx].unlock();
    }
}

void TextureCache::init() {
    if (running_) return;

    sceIoMkdir("ux0:data/PSVitaHub", 0777);
    sceIoMkdir(kDiskCacheDir, 0777);
    if (!loadDiskCacheIndex()) {
        scanExistingDiskCache();
        {
            VitaLockGuard lock(queueMutex_);
            indexDirty_ = true;
        }
        saveDiskCacheIndexUnlocked();
    }

    // Determine safe GPU texture budget capped strictly at 64 MB using real available VitaGL pools
    const size_t freeGpu = vglMemFree(VGL_MEM_VRAM) + vglMemFree(VGL_MEM_RAM);
    if (freeGpu > 24 * 1024 * 1024) {
        const size_t safeCap = (freeGpu - 16 * 1024 * 1024);
        effectiveMaxVramBytes_ = std::min(kMaxVramBytes, std::max<size_t>(32 * 1024 * 1024, safeCap));
    } else {
        effectiveMaxVramBytes_ = kMaxVramBytes;
    }
    BootLog::logf("TextureCache::init: workers=%d maxVRAM=%uMB (freeGPU=%uMB) ramRGBA=%uMB maxUploadQ=%u",
                  kWorkerCount,
                  static_cast<unsigned>(effectiveMaxVramBytes_ / (1024 * 1024)),
                  static_cast<unsigned>(freeGpu / (1024 * 1024)),
                  static_cast<unsigned>(kMaxRamRgbaBytes / (1024 * 1024)),
                  static_cast<unsigned>(kMaxUploadQueue));

    // Shared Keep-Alive pool across all 3 workers (DNS + TCP connections + TLS sessions)
    curlShare_ = curl_share_init();
    if (curlShare_) {
        curl_share_setopt(curlShare_, CURLSHOPT_LOCKFUNC, curlShareLockCb);
        curl_share_setopt(curlShare_, CURLSHOPT_UNLOCKFUNC, curlShareUnlockCb);
        curl_share_setopt(curlShare_, CURLSHOPT_USERDATA, this);
        curl_share_setopt(curlShare_, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
        curl_share_setopt(curlShare_, CURLSHOPT_SHARE, CURL_LOCK_DATA_CONNECT);
        curl_share_setopt(curlShare_, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
    }

    running_ = true;
    // Isolate texture decode/disk workers off CPU 0 (dedicated to 60 FPS UI + input loop)
    // and run them at lower priorities so menu navigation NEVER stutters!
    static const int kWorkerPriorities[kWorkerCount] = { 0xA8, 0xB0, 0xBE };
    static const int kWorkerAffinities[kWorkerCount] = {
        SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2,
        SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2,
        SCE_KERNEL_CPU_MASK_USER_2
    };
    for (int i = 0; i < kWorkerCount; ++i) {
        workerContexts_[i].self = this;
        workerContexts_[i].workerIndex = i;
        char tName[24];
        sceClibSnprintf(tName, sizeof(tName), "VitaHubTex%d", i);
        WorkerContext* ctx = &workerContexts_[i];
        workerThreadIds_[i] = sceKernelCreateThread(
            tName,
            workerThreadEntry,
            kWorkerPriorities[i],
            0x20000, // 128 KB stack per worker (safe for TLS handshakes + stb_image)
            0,
            kWorkerAffinities[i],
            nullptr
        );
        if (workerThreadIds_[i] >= 0) {
            sceKernelStartThread(workerThreadIds_[i], sizeof(ctx), &ctx);
        }
    }
}

void TextureCache::shutdown() {
    running_ = false;
    for (int i = 0; i < kWorkerCount; ++i) {
        if (workerThreadIds_[i] >= 0) {
            sceKernelWaitThreadEnd(workerThreadIds_[i], nullptr, nullptr);
            sceKernelDeleteThread(workerThreadIds_[i]);
            workerThreadIds_[i] = -1;
        }
    }

    if (curlShare_) {
        curl_share_cleanup(curlShare_);
        curlShare_ = nullptr;
    }

    bool needFinalSave = false;
    {
        VitaLockGuard lock(queueMutex_);
        needFinalSave = indexDirty_;
    }
    if (needFinalSave) {
        saveDiskCacheIndexUnlocked();
    }

    for (auto& kv : textures_) {
        if (kv.second.texId != 0) {
            glDeleteTextures(1, &kv.second.texId);
        }
    }
    textures_.clear();
    totalVramBytes_ = 0;

    ramRgbaCache_.clear();
    totalRamRgbaBytes_ = 0;
}

std::string TextureCache::sanitizeKey(const std::string& key) {
    std::string out;
    out.reserve(key.size());
    for (unsigned char c : key) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
    }
    if (out.size() > 64) out.resize(64);
    return out;
}

GLuint TextureCache::uploadRgbaToGpu(const std::string& key, int w, int h, const uint8_t* rgba,
                                     Color domPrimary, Color domSecondary) {
    if (!rgba || w <= 0 || h <= 0) return 0;

    // Avoid duplicate GPU texture if already present
    auto existing = textures_.find(key);
    if (existing != textures_.end()) {
        existing->second.lastUsedFrame = frameCounter_;
        return existing->second.texId;
    }

    GLuint texId = 0;
    glGenTextures(1, &texId);
    if (texId == 0) return 0;

    glBindTexture(GL_TEXTURE_2D, texId);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);

    CachedTexture ct;
    ct.texId = texId;
    ct.width = w;
    ct.height = h;
    ct.vramBytes = static_cast<size_t>(w * h * 4);
    ct.lastUsedFrame = frameCounter_;
    ct.dominantPrimary = domPrimary;
    ct.dominantSecondary = domSecondary;
    ct.hasDominant = true;

    totalVramBytes_ += ct.vramBytes;
    textures_[key] = ct;
    return texId;
}

void TextureCache::storeInRamRgbaCache(const std::string& key, int w, int h,
                                       std::vector<uint8_t>&& rgba,
                                       Color domPrimary, Color domSecondary) {
    if (rgba.empty() || w <= 0 || h <= 0) return;
    const size_t bytes = rgba.size();
    if (bytes > kMaxRamRgbaBytes / 2) return;

    try {
        auto it = ramRgbaCache_.find(key);
        if (it != ramRgbaCache_.end()) {
            it->second.lastUsedFrame = frameCounter_;
            return;
        }

        // Evict oldest RAM RGBA entries if above secondary RAM budget
        while (totalRamRgbaBytes_ + bytes > kMaxRamRgbaBytes && !ramRgbaCache_.empty()) {
            auto oldest = ramRgbaCache_.end();
            uint64_t oldestFrame = UINT64_MAX;
            for (auto iter = ramRgbaCache_.begin(); iter != ramRgbaCache_.end(); ++iter) {
                if (iter->second.lastUsedFrame < oldestFrame) {
                    oldestFrame = iter->second.lastUsedFrame;
                    oldest = iter;
                }
            }
            if (oldest == ramRgbaCache_.end()) break;
            const size_t sz = oldest->second.rgba.size();
            totalRamRgbaBytes_ = (totalRamRgbaBytes_ >= sz) ? (totalRamRgbaBytes_ - sz) : 0;
            ramRgbaCache_.erase(oldest);
        }

        RamCachedRgba entry;
        entry.width = w;
        entry.height = h;
        entry.rgba = std::move(rgba);
        entry.domPrimary = domPrimary;
        entry.domSecondary = domSecondary;
        entry.lastUsedFrame = frameCounter_;
        totalRamRgbaBytes_ += bytes;
        ramRgbaCache_.emplace(key, std::move(entry));
    } catch (const std::bad_alloc&) {
        ramRgbaCache_.clear();
        totalRamRgbaBytes_ = 0;
    }
}

GLuint TextureCache::requestTexture(const std::string& cacheKey,
                                    const std::string& url,
                                    bool isCoverSquare,
                                    Color* outDominantPrimary,
                                    Color* outDominantSecondary) {
    if (cacheKey.empty() || url.empty()) return 0;

    // 1) Fast path: already resident in GPU VRAM (140 MB budget = 560+ covers!)
    auto it = textures_.find(cacheKey);
    if (it != textures_.end()) {
        it->second.lastUsedFrame = frameCounter_;
        if (it->second.hasDominant) {
            if (outDominantPrimary) *outDominantPrimary = it->second.dominantPrimary;
            if (outDominantSecondary) *outDominantSecondary = it->second.dominantSecondary;
        }
        return it->second.texId;
    }

    if (!foregroundTextures_.empty() && !foregroundTextures_.count(cacheKey)) return 0;

    // 2) Instant secondary RAM RGBA cache hit (0 ms network, 0 ms CPU decode; max 1 GPU upload/frame)
    auto ramIt = ramRgbaCache_.find(cacheKey);
    if (ramIt != ramRgbaCache_.end() && uploadsThisFrame_ < 2) {
        ramIt->second.lastUsedFrame = frameCounter_;
        GLuint texId = uploadRgbaToGpu(cacheKey,
                                       ramIt->second.width,
                                       ramIt->second.height,
                                       ramIt->second.rgba.data(),
                                       ramIt->second.domPrimary,
                                       ramIt->second.domSecondary);
        if (texId != 0) {
            ++uploadsThisFrame_;
            if (outDominantPrimary) *outDominantPrimary = ramIt->second.domPrimary;
            if (outDominantSecondary) *outDominantSecondary = ramIt->second.domSecondary;
            return texId;
        }
    }

    if (!canRetryTexture(cacheKey) || pendingHigh_.count(cacheKey)) {
        return 0;
    }

    pendingHigh_.insert(cacheKey);
    {
        VitaLockGuard lock(queueMutex_);
        if (pendingPrefetch_.erase(cacheKey)) {
            const auto queued = std::find_if(prefetchQueue_.begin(), prefetchQueue_.end(),
                [&](const DownloadJob& job) { return job.key == cacheKey; });
            if (queued == prefetchQueue_.end()) {
                pendingPrefetch_.insert(cacheKey);
                pendingHigh_.erase(cacheKey);
                return 0;
            }
            prefetchQueue_.erase(queued);
        }
        if (highPriorityQueue_.size() >= 64) {
            pendingHigh_.erase(highPriorityQueue_.back().key);
            highPriorityQueue_.pop_back();
        }
        highPriorityQueue_.push_front({cacheKey, url, isCoverSquare});
    }
    return 0;
}

bool TextureCache::loadDiskCacheIndex() {
    SceUID fd = sceIoOpen(kDiskIndexPath, SCE_O_RDONLY, 0);
    if (fd < 0) return false;
    SceIoStat st{};
    if (sceIoGetstat(kDiskIndexPath, &st) < 0 || st.st_size < 12 || st.st_size > 2 * 1024 * 1024) {
        sceIoClose(fd);
        return false;
    }
    std::vector<uint8_t> buf(static_cast<size_t>(st.st_size));
    int rd = sceIoRead(fd, buf.data(), static_cast<SceSize>(buf.size()));
    sceIoClose(fd);
    if (rd != static_cast<int>(buf.size()) || std::memcmp(buf.data(), "VHCI", 4) != 0) {
        return false;
    }

    uint32_t ver = 0, cnt = 0;
    std::memcpy(&ver, buf.data() + 4, 4);
    std::memcpy(&cnt, buf.data() + 8, 4);
    if (ver != 1 || cnt > 60000) return false;

    std::unordered_set<std::string> loaded;
    loaded.reserve(cnt + 64);
    size_t pos = 12;
    for (uint32_t i = 0; i < cnt && pos + 2 <= buf.size(); ++i) {
        uint16_t len = 0;
        std::memcpy(&len, buf.data() + pos, 2);
        pos += 2;
        if (len == 0 || len > 128 || pos + len > buf.size()) break;
        loaded.emplace(reinterpret_cast<const char*>(buf.data() + pos), len);
        pos += len;
    }

    VitaLockGuard lock(queueMutex_);
    diskCachedKeys_.swap(loaded);
    indexDirty_ = false;
    indexUnsavedCount_ = 0;
    BootLog::logf("TextureCache: loaded fast index.bin (%u cached covers)",
                  static_cast<unsigned>(diskCachedKeys_.size()));
    return true;
}

void TextureCache::notifyUserInteraction() {
    lastInteractionUs_.store(sceKernelGetProcessTimeWide(), std::memory_order_relaxed);
}

bool TextureCache::isUserInteractingRecently() const {
    const uint64_t last = lastInteractionUs_.load(std::memory_order_relaxed);
    if (last == 0) return false;
    const uint64_t now = sceKernelGetProcessTimeWide();
    return (now >= last) && ((now - last) < 1500000ULL); // 1.5s quiet window after any button/touch input
}

bool TextureCache::canRetryTexture(const std::string& key) {
    auto retry = retryAfterFrame_.find(key);
    if (retry == retryAfterFrame_.end()) return true;
    if (retry->second > frameCounter_) return false;
    retryAfterFrame_.erase(retry);
    return true;
}

void TextureCache::saveDiskCacheIndexUnlocked() {
    VitaLockGuard fileLock(indexFileMutex_);
    // Snapshot keys in < 0.2ms under lock, then perform ALL serialization + SD2Vita I/O lock-free!
    std::vector<std::string> snapshot;
    {
        VitaLockGuard lock(queueMutex_);
        if (!indexDirty_) return;
        snapshot.reserve(diskCachedKeys_.size());
        for (const auto& k : diskCachedKeys_) {
            if (!k.empty() && k.size() <= 128) snapshot.push_back(k);
        }
        indexDirty_ = false;
        indexUnsavedCount_ = 0;
    }

    std::vector<uint8_t> out;
    out.reserve(12 + snapshot.size() * 24);
    out.insert(out.end(), {'V', 'H', 'C', 'I'});
    uint32_t ver = 1;
    uint32_t cnt = static_cast<uint32_t>(snapshot.size());
    out.resize(12);
    std::memcpy(out.data() + 4, &ver, 4);
    std::memcpy(out.data() + 8, &cnt, 4);

    for (const auto& k : snapshot) {
        uint16_t len = static_cast<uint16_t>(k.size());
        size_t off = out.size();
        out.resize(off + 2 + len);
        std::memcpy(out.data() + off, &len, 2);
        std::memcpy(out.data() + off + 2, k.data(), len);
    }

    const std::string tmpPath = std::string(kDiskIndexPath) + ".tmp";
    SceUID fd = sceIoOpen(tmpPath.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd >= 0) {
        const int written = sceIoWrite(fd, out.data(), static_cast<SceSize>(out.size()));
        const int closed = sceIoClose(fd);
        if (written == static_cast<int>(out.size()) && closed >= 0 &&
            replaceVitaFile(tmpPath, kDiskIndexPath)) return;
        sceIoRemove(tmpPath.c_str());
    }
    VitaLockGuard lock(queueMutex_);
    indexDirty_ = true;
}

void TextureCache::scanExistingDiskCache() {
    std::unordered_set<std::string> found;
    SceUID dfd = sceIoDopen(kDiskCacheDir);
    if (dfd >= 0) {
        SceIoDirent ent{};
        while (sceIoDread(dfd, &ent) > 0) {
            if (ent.d_name[0] == '.' || SCE_S_ISDIR(ent.d_stat.st_mode)) continue;
            std::string fn(ent.d_name);
            size_t dot = fn.rfind('.');
            if (dot != std::string::npos && dot > 0) {
                std::string ext = fn.substr(dot);
                if (ext == ".jpg" || ext == ".png") {
                    found.insert(fn.substr(0, dot));
                }
            }
        }
        sceIoDclose(dfd);
    }
    VitaLockGuard lock(queueMutex_);
    diskCachedKeys_.swap(found);
}

void TextureCache::seedBackgroundCatalogPrefetch(const std::vector<std::pair<std::string, std::string>>& items,
                                                 bool forceRefresh) {
    if (forceRefresh) {
        retryAfterFrame_.clear();
        sceIoRemove(kDiskIndexPath);
    }

    VitaLockGuard lock(queueMutex_);
    if (forceRefresh) {
        diskCachedKeys_.clear();
        indexDirty_ = true;
        indexUnsavedCount_ = 0;
    }
    bgCatalogQueue_.clear();
    std::unordered_set<std::string> queuedKeys;
    queuedKeys.reserve(items.size());
    for (const auto& kv : items) {
        if (kv.first.empty() || kv.second.empty()) continue;
        const std::string sk = sanitizeKey(kv.first);
        if (!forceRefresh && diskCachedKeys_.count(sk) > 0) continue;
        if (!queuedKeys.insert(sk).second) continue;
        bgCatalogQueue_.push_back({kv.first, kv.second, true, forceRefresh});
    }

    const size_t total = bgCatalogQueue_.size();
    bgPrefetchTotal_.store(total);
    bgPrefetchDone_.store(0);
    bgPrefetchForce_.store(forceRefresh);
    bgPrefetchPaused_.store(false);
    bgPrefetchActive_.store(total > 0);

    BootLog::logf("TextureCache: background JPEG disk pre-cache (force=%d) queued %u covers (%u already indexed)",
                  forceRefresh ? 1 : 0,
                  static_cast<unsigned>(total),
                  static_cast<unsigned>(diskCachedKeys_.size()));
}

void TextureCache::setBackgroundPrefetchPaused(bool paused) {
    bgPrefetchPaused_.store(paused);
}

void TextureCache::toggleBackgroundPrefetchPaused() {
    bgPrefetchPaused_.store(!bgPrefetchPaused_.load());
}

CoverPrefetchProgress TextureCache::getBackgroundPrefetchProgress() const {
    CoverPrefetchProgress p;
    p.active = bgPrefetchActive_.load();
    p.paused = bgPrefetchPaused_.load();
    p.forceMode = bgPrefetchForce_.load();
    p.total = bgPrefetchTotal_.load();
    p.completed = std::min(bgPrefetchDone_.load(), p.total);
    if (p.total > 0) {
        p.percent = static_cast<int>((p.completed * 100ULL) / p.total);
        if (p.percent > 100) p.percent = 100;
    } else {
        p.percent = 100;
    }
    return p;
}

void TextureCache::setForegroundTextures(std::unordered_set<std::string> keys) {
    VitaLockGuard lock(queueMutex_);
    foregroundTextures_.swap(keys);
    if (foregroundTextures_.empty()) return;

    ++foregroundGeneration_;
    for (auto it = uploadQueue_.begin(); it != uploadQueue_.end();) {
        if (foregroundTextures_.count(it->key)) {
            ++it;
        } else {
            pendingHigh_.erase(it->key);
            pendingPrefetch_.erase(it->key);
            it = uploadQueue_.erase(it);
        }
    }
}

void TextureCache::addForegroundTexture(const std::string& key) {
    VitaLockGuard lock(queueMutex_);
    foregroundTextures_.insert(key);
}

void TextureCache::prefetchTexture(const std::string& cacheKey,
                                   const std::string& url,
                                   bool isCoverSquare) {
    if (cacheKey.empty() || url.empty()) return;

    // Already in VRAM or secondary RAM RGBA cache -> touch LRU and return immediately
    auto it = textures_.find(cacheKey);
    if (it != textures_.end()) {
        it->second.lastUsedFrame = frameCounter_;
        return;
    }
    auto ramIt = ramRgbaCache_.find(cacheKey);
    if (ramIt != ramRgbaCache_.end()) {
        ramIt->second.lastUsedFrame = frameCounter_;
        return;
    }

    if (!canRetryTexture(cacheKey) || pendingHigh_.count(cacheKey) || pendingPrefetch_.count(cacheKey)) {
        return;
    }

    VitaLockGuard lock(queueMutex_);
    if (prefetchQueue_.size() >= 180 && !foregroundTextures_.count(cacheKey)) {
        return;
    }
    pendingPrefetch_.insert(cacheKey);
    prefetchQueue_.push_back({cacheKey, url, isCoverSquare});
}

void TextureCache::processUploads(int maxPerFrame) {
    ++frameCounter_;
    uploadsThisFrame_ = 0;

    for (int i = 0; i < maxPerFrame; ++i) {
        ReadyImage img;
        {
            VitaLockGuard lock(queueMutex_);
            if (uploadQueue_.empty()) break;
            img = std::move(uploadQueue_.front());
            uploadQueue_.pop_front();
        }

        if (img.rgba.empty() || img.width <= 0 || img.height <= 0) {
            retryAfterFrame_[img.key] = frameCounter_ + 300;
            pendingHigh_.erase(img.key);
            pendingPrefetch_.erase(img.key);
            continue;
        }

        // Upload straight to OpenGL GPU VRAM with GL_LINEAR + GL_CLAMP_TO_EDGE
        try {
            uploadRgbaToGpu(img.key, img.width, img.height, img.rgba.data(),
                            img.domPrimary, img.domSecondary);

            // Move decoded RGBA into compact secondary RAM cache (zero copy!)
            storeInRamRgbaCache(img.key, img.width, img.height, std::move(img.rgba),
                                img.domPrimary, img.domSecondary);
        } catch (const std::bad_alloc&) {
            ramRgbaCache_.clear();
            totalRamRgbaBytes_ = 0;
        }

        pendingHigh_.erase(img.key);
        pendingPrefetch_.erase(img.key);
    }

    evictLruIfNeeded();
}

void TextureCache::evictLruIfNeeded() {
    while (totalVramBytes_ > effectiveMaxVramBytes_ && textures_.size() > 32) {
        auto oldestIt = textures_.end();
        uint64_t oldestFrame = UINT64_MAX;
        for (auto it = textures_.begin(); it != textures_.end(); ++it) {
            if (it->second.lastUsedFrame < oldestFrame) {
                oldestFrame = it->second.lastUsedFrame;
                oldestIt = it;
            }
        }
        if (oldestIt == textures_.end()) break;
        if (oldestIt->second.texId != 0) {
            glDeleteTextures(1, &oldestIt->second.texId);
        }
        if (totalVramBytes_ >= oldestIt->second.vramBytes) {
            totalVramBytes_ -= oldestIt->second.vramBytes;
        } else {
            totalVramBytes_ = 0;
        }
        textures_.erase(oldestIt);
    }
}

int TextureCache::workerThreadEntry(SceSize args, void* argp) {
    (void)args;
    if (!argp) return 0;
    auto* ctx = *static_cast<WorkerContext**>(argp);
    if (ctx && ctx->self) {
        ctx->self->workerLoop(ctx->workerIndex);
    }
    return 0;
}

void TextureCache::workerLoop(int workerIndex) {
    TransferContext transfer{this};

    // One persistent CURL handle per worker reusing Keep-Alive TLS connections via CURLSH
    CURL* curl = curl_easy_init();
    if (curl) {
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "PSVitaHub/1.0");
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 4L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 16L);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &transfer);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
            +[](void* flag, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
                const auto& transfer = *static_cast<const TransferContext*>(flag);
                return transfer.cache->running_.load() && !transfer.interrupted() ? 0 : 1;
            });
        curl_easy_setopt(curl, CURLOPT_CAINFO, "app0:assets/certs/roots.pem");
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
        curl_easy_setopt(curl, CURLOPT_FORBID_REUSE, 0L);
        curl_easy_setopt(curl, CURLOPT_DNS_CACHE_TIMEOUT, 300L);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteVecCb);
        if (curlShare_) {
            curl_easy_setopt(curl, CURLOPT_SHARE, curlShare_);
        }
    }

    while (running_) {
        DownloadJob job;
        bool hasJob = false;
        bool isHigh = false;
        bool isDiskOnlyBg = false;
        {
            VitaLockGuard lock(queueMutex_);
            transfer.foregroundGeneration = foregroundGeneration_.load();
            const bool foregroundOnly = !foregroundTextures_.empty();
            auto takeTexture = [&](std::deque<DownloadJob>& queue) {
                if (uploadQueue_.size() >= kMaxUploadQueue) return false;
                auto next = queue.begin();
                if (foregroundOnly) {
                    next = std::find_if(next, queue.end(), [&](const DownloadJob& candidate) {
                        return foregroundTextures_.count(candidate.key) != 0;
                    });
                }
                if (next == queue.end()) return false;
                job = std::move(*next);
                queue.erase(next);
                return true;
            };
            isHigh = takeTexture(highPriorityQueue_);
            if (isHigh || takeTexture(prefetchQueue_)) {
                hasJob = true;
            } else if (!foregroundOnly && highPriorityQueue_.empty() && prefetchQueue_.empty() &&
                       !bgCatalogQueue_.empty() && workerIndex == 2 &&
                       !bgPrefetchPaused_.load() && !isUserInteractingRecently()) {
                // Dedicated lowest-priority background disk pre-cacher on CPU 2 ONLY:
                // automatically yields for 1.5s whenever user navigates so 60 FPS input has 0% contention!
                job = std::move(bgCatalogQueue_.front());
                bgCatalogQueue_.pop_front();
                hasJob = true;
                isDiskOnlyBg = true;
            }
        }

        if (!hasJob) {
            sceKernelDelayThread(24 * 1000); // 24 ms idle / backpressure sleep
            continue;
        }

        ReadyImage img;
        bool ok = false;
        try {
            ok = loadFromCacheOrDownload(curl, job, img, isDiskOnlyBg, transfer);
        } catch (...) {
            ok = false;
        }
        {
            VitaLockGuard lock(queueMutex_);
            if (transfer.interrupted()) {
                auto& queue = isDiskOnlyBg ? bgCatalogQueue_ : (isHigh ? highPriorityQueue_ : prefetchQueue_);
                queue.push_front(std::move(job));
                continue;
            }

            if (!isDiskOnlyBg) {
                if (!ok) img.key = job.key; // Clear the pending mark on the UI thread.
                if (isHigh) {
                    uploadQueue_.push_front(std::move(img));
                } else {
                    uploadQueue_.push_back(std::move(img));
                }
                continue;
            }
        }
        {
            const size_t doneNow = bgPrefetchDone_.fetch_add(1) + 1;
            const size_t totNow = bgPrefetchTotal_.load();
            bool shouldSaveNow = false;
            if (doneNow >= totNow) {
                VitaLockGuard lock(queueMutex_);
                if (bgCatalogQueue_.empty()) {
                    bgPrefetchActive_.store(false);
                    shouldSaveNow = indexDirty_;
                }
            }
            if (shouldSaveNow) {
                saveDiskCacheIndexUnlocked();
            }
            // Gentle 55ms yield on CPU 2 so SD2Vita & main UI stay locked at 60 FPS
            sceKernelDelayThread(55 * 1000);
        }
    }

    if (curl) {
        curl_easy_cleanup(curl);
    }
}

bool TextureCache::downloadToBuffer(CURL* curlHandle, const std::string& url, std::vector<uint8_t>& outBytes) {
    outBytes.clear();
    if (!curlHandle) return false;

    curl_easy_setopt(curlHandle, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curlHandle, CURLOPT_WRITEDATA, &outBytes);

    CURLcode res = curl_easy_perform(curlHandle);
    long httpCode = 0;
    curl_easy_getinfo(curlHandle, CURLINFO_RESPONSE_CODE, &httpCode);

    return (res == CURLE_OK && httpCode >= 200 && httpCode < 300 && outBytes.size() > 64);
}

bool TextureCache::loadFromCacheOrDownload(CURL* curlHandle, const DownloadJob& job, ReadyImage& out, bool diskOnly, const TransferContext& transfer) {
    if (transfer.interrupted()) return false;
    const std::string skey = sanitizeKey(job.key);
    const std::string jpgPath = std::string(kDiskCacheDir) + "/" + skey + ".jpg";
    const std::string legacyPngPath = std::string(kDiskCacheDir) + "/" + skey + ".png";
    std::vector<uint8_t> rawFile;
    bool loadedFromDisk = false;

    auto tryLoadFile = [&](const std::string& p, bool jpeg) -> bool {
        VitaLockGuard fileLock(imageFileMutex_);
        SceUID fd = sceIoOpen(p.c_str(), SCE_O_RDONLY, 0);
        if (fd < 0) return false;
        SceIoStat st{};
        bool ok = false;
        if (sceIoGetstat(p.c_str(), &st) >= 0 && st.st_size > 64 && st.st_size < 2 * 1024 * 1024) {
            rawFile.resize(static_cast<size_t>(st.st_size));
            int n = sceIoRead(fd, rawFile.data(), static_cast<SceSize>(rawFile.size()));
            ok = n == static_cast<int>(rawFile.size());
            if (ok && jpeg) {
                // Older builds could leave a truncated JPEG marked as cached.
                ok = rawFile[rawFile.size() - 2] == 0xff && rawFile.back() == 0xd9;
            }
            if (!ok) rawFile.clear();
        }
        sceIoClose(fd);
        return ok;
    };

    // If disk-only background pre-caching and file is already cached on disk (and not forcing refresh), skip!
    if (diskOnly && !job.forceOverwrite) {
        bool indexed = false;
        {
            VitaLockGuard lock(queueMutex_);
            indexed = (diskCachedKeys_.count(skey) > 0);
        }
        if (indexed) return true;
        if (tryLoadFile(jpgPath, true)) {
            bool triggerSave = false;
            {
                VitaLockGuard lock(queueMutex_);
                diskCachedKeys_.insert(skey);
                indexDirty_ = true;
                if (++indexUnsavedCount_ >= 100) triggerSave = true;
            }
            if (triggerSave) saveDiskCacheIndexUnlocked();
            return true;
        }
    }

    auto download = [&]() {
        bool downloaded = downloadToBuffer(curlHandle, job.url, rawFile);
        // Automatic fallback mirrors for PS1 covers (ps1_<TITLE_ID>) when primary URL returns 404
        if (!downloaded && !transfer.interrupted() && skey.rfind("ps1_", 0) == 0 && skey.size() >= 13) {
            const std::string tid = skey.substr(4);
            std::string clean;
            for (unsigned char c : tid) {
                if (std::isalnum(c)) clean.push_back(static_cast<char>(std::toupper(c)));
            }
            if (clean.size() == 9) {
                const std::string dashId = clean.substr(0, 4) + "-" + clean.substr(4);
                const std::string xlenoreUrl =
                    "https://raw.githubusercontent.com/xlenore/psx-covers/main/covers/default/" + dashId + ".jpg";
                if (xlenoreUrl != job.url) {
                    downloaded = downloadToBuffer(curlHandle, xlenoreUrl, rawFile);
                }
                if (!downloaded && !transfer.interrupted()) {
                    const std::string hexflowUrl =
                        "https://raw.githubusercontent.com/Andiweli/HexFlow-Covers/main/Covers/PSX/" + clean + ".png";
                    if (hexflowUrl != job.url) {
                        downloaded = downloadToBuffer(curlHandle, hexflowUrl, rawFile);
                    }
                }
            }
        }
        return downloaded;
    };

    // Serialize transient CPU image decode + resize to limit memory peaks.
    int targetW = 0;
    int targetH = 0;
    std::vector<uint8_t> finalRgba;
    auto decode = [&]() -> bool {
        VitaLockGuard decodeLock(decodeMutex_);
        if (transfer.interrupted()) return false;

        int infoW = 0, infoH = 0, infoComp = 0;
        if (!stbi_info_from_memory(rawFile.data(), static_cast<int>(rawFile.size()), &infoW, &infoH, &infoComp)) {
            return false;
        }
        // Guard Vita heap against absurdly huge (>2K) images
        if (infoW <= 0 || infoH <= 0 || infoW > 2048 || infoH > 2048 ||
            static_cast<int64_t>(infoW) * static_cast<int64_t>(infoH) > 2100000LL) {
            return false;
        }

        int w = 0, h = 0, comp = 0;
        std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> pixels(
            stbi_load_from_memory(rawFile.data(), static_cast<int>(rawFile.size()), &w, &h, &comp, 4),
            stbi_image_free);
        // Free compressed bytes immediately before allocating resized RGBA
        std::vector<uint8_t>().swap(rawFile);

        if (!pixels || w <= 0 || h <= 0) return false;

        // Resize covers to 256x256 (or banners to max 480x272) for fast VRAM & compact JPEG disk cache
        targetW = w;
        targetH = h;
        if (job.isCoverSquare) {
            targetW = kCoverTargetSize;
            targetH = kCoverTargetSize;
        } else if (w > 480 || h > 272) {
            const float sx = 480.0f / static_cast<float>(w);
            const float sy = 272.0f / static_cast<float>(h);
            const float s = std::min(sx, sy);
            targetW = std::max(64, static_cast<int>(w * s));
            targetH = std::max(64, static_cast<int>(h * s));
        }

        if (targetW != w || targetH != h) {
            finalRgba = resizeRgbaBilinear(pixels.get(), w, h, targetW, targetH);
        } else {
            finalRgba.assign(pixels.get(), pixels.get() + static_cast<size_t>(w * h * 4));
        }
        return true;
    };

    if (!job.forceOverwrite) {
        loadedFromDisk = (tryLoadFile(jpgPath, true) && decode()) ||
                         (!diskOnly && tryLoadFile(legacyPngPath, false) && decode());
    }
    if (!loadedFromDisk && (transfer.interrupted() || !download() || !decode())) return false;

    // 4) Save resized 256x256 optimized JPEG (quality 85%, ~18-25 KB) to SD card cache once
    if (!loadedFromDisk) {
        const size_t pxCount = static_cast<size_t>(targetW) * static_cast<size_t>(targetH);
        std::vector<uint8_t> rgb(pxCount * 3);
        for (size_t i = 0; i < pxCount; ++i) {
            rgb[i * 3 + 0] = finalRgba[i * 4 + 0];
            rgb[i * 3 + 1] = finalRgba[i * 4 + 1];
            rgb[i * 3 + 2] = finalRgba[i * 4 + 2];
        }
        std::vector<uint8_t> encodedJpg;
        encodedJpg.reserve(28 * 1024);
        stbi_write_jpg_to_func(stbiWriteToVec, &encodedJpg, targetW, targetH, 3, rgb.data(), 85);
        if (!encodedJpg.empty()) {
            bool triggerSave = false;
            {
                VitaLockGuard fileLock(imageFileMutex_);
                const std::string staged = jpgPath + ".tmp";
                const SceUID outFd = sceIoOpen(staged.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
                if (outFd >= 0) {
                    const int written = sceIoWrite(outFd, encodedJpg.data(), static_cast<SceSize>(encodedJpg.size()));
                    const int closed = sceIoClose(outFd);
                    if (written == static_cast<int>(encodedJpg.size()) && closed >= 0 &&
                        replaceVitaFile(staged, jpgPath)) {
                        VitaLockGuard lock(queueMutex_);
                        diskCachedKeys_.insert(skey);
                        indexDirty_ = true;
                        triggerSave = ++indexUnsavedCount_ >= 100;
                    } else {
                        sceIoRemove(staged.c_str());
                    }
                }
            }
            if (triggerSave) saveDiskCacheIndexUnlocked();
        }
    }

    if (diskOnly) {
        return true;
    }

    out.key = job.key;
    out.width = targetW;
    out.height = targetH;
    extractDominantColors(finalRgba.data(), targetW, targetH, out.domPrimary, out.domSecondary);
    out.rgba = std::move(finalRgba);
    return true;
}

std::vector<uint8_t> TextureCache::resizeRgbaBilinear(const uint8_t* src, int sw, int sh, int dw, int dh) {
    std::vector<uint8_t> dst(static_cast<size_t>(dw * dh * 4));
    const float scaleX = static_cast<float>(sw) / static_cast<float>(dw);
    const float scaleY = static_cast<float>(sh) / static_cast<float>(dh);

    for (int y = 0; y < dh; ++y) {
        const float fy = (y + 0.5f) * scaleY - 0.5f;
        const int y0 = std::max(0, std::min(sh - 1, static_cast<int>(std::floor(fy))));
        const int y1 = std::min(sh - 1, y0 + 1);
        const float wy = std::max(0.0f, fy - y0);

        for (int x = 0; x < dw; ++x) {
            const float fx = (x + 0.5f) * scaleX - 0.5f;
            const int x0 = std::max(0, std::min(sw - 1, static_cast<int>(std::floor(fx))));
            const int x1 = std::min(sw - 1, x0 + 1);
            const float wx = std::max(0.0f, fx - x0);

            const uint8_t* p00 = src + (y0 * sw + x0) * 4;
            const uint8_t* p10 = src + (y0 * sw + x1) * 4;
            const uint8_t* p01 = src + (y1 * sw + x0) * 4;
            const uint8_t* p11 = src + (y1 * sw + x1) * 4;

            uint8_t* outPx = &dst[static_cast<size_t>((y * dw + x) * 4)];
            for (int c = 0; c < 4; ++c) {
                const float top = p00[c] * (1.0f - wx) + p10[c] * wx;
                const float bot = p01[c] * (1.0f - wx) + p11[c] * wx;
                outPx[c] = static_cast<uint8_t>(std::max(0.0f, std::min(255.0f, top * (1.0f - wy) + bot * wy)));
            }
        }
    }
    return dst;
}

void TextureCache::extractDominantColors(const uint8_t* rgba, int w, int h,
                                         Color& primary, Color& secondary) {
    double sumR = 0, sumG = 0, sumB = 0, weightSum = 0;
    double darkR = 0, darkG = 0, darkB = 0, darkCount = 0;

    const int stepX = std::max(1, w / 24);
    const int stepY = std::max(1, h / 24);
    for (int y = 0; y < h; y += stepY) {
        for (int x = 0; x < w; x += stepX) {
            const uint8_t* p = rgba + (y * w + x) * 4;
            const float r = p[0] / 255.0f;
            const float g = p[1] / 255.0f;
            const float b = p[2] / 255.0f;
            const float mx = std::max({r, g, b});
            const float mn = std::min({r, g, b});
            const float sat = (mx > 0.01f) ? ((mx - mn) / mx) : 0.0f;
            const float lum = 0.299f * r + 0.587f * g + 0.114f * b;

            if (lum > 0.12f && lum < 0.88f) {
                const double wgt = 0.25 + sat * 2.2;
                sumR += r * wgt;
                sumG += g * wgt;
                sumB += b * wgt;
                weightSum += wgt;
            }
            darkR += r * 0.35;
            darkG += g * 0.35;
            darkB += b * 0.35;
            darkCount += 1.0;
        }
    }

    if (weightSum > 0.01) {
        primary = {
            static_cast<float>(sumR / weightSum),
            static_cast<float>(sumG / weightSum),
            static_cast<float>(sumB / weightSum),
            1.0f
        };
    } else {
        primary = Color::hex(0x0070d1);
    }

    if (darkCount > 0.0) {
        secondary = {
            static_cast<float>(std::min(0.35, darkR / darkCount)),
            static_cast<float>(std::min(0.35, darkG / darkCount)),
            static_cast<float>(std::min(0.45, darkB / darkCount + 0.06)),
            1.0f
        };
    } else {
        secondary = Color::hex(0x0a1222);
    }
}

} // namespace ps5
