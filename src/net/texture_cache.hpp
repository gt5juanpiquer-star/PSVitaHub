#pragma once

#include "system/vita_mutex.hpp"
#include "ui/ps5_renderer.hpp"
#include <curl/curl.h>
#include <psp2/kernel/threadmgr.h>
#include <vitaGL.h>
#include <atomic>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ps5 {

struct CachedTexture {
    GLuint texId = 0;
    int width = 0;
    int height = 0;
    size_t vramBytes = 0;
    uint64_t lastUsedFrame = 0;
    Color dominantPrimary = Color::hex(0x1e40af);
    Color dominantSecondary = Color::hex(0x0f172a);
    bool hasDominant = false;
};

struct RamCachedRgba {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba;
    Color domPrimary = Color::hex(0x1e40af);
    Color domSecondary = Color::hex(0x0f172a);
    uint64_t lastUsedFrame = 0;
};

struct CoverPrefetchProgress {
    bool active = false;
    bool paused = false;
    bool forceMode = false;
    size_t completed = 0;
    size_t total = 0;
    int percent = 100;
};

class TextureCache {
public:
    static constexpr const char* kDiskCacheDir = "ux0:data/PSVitaHub/cache";
    static constexpr const char* kDiskIndexPath = "ux0:data/PSVitaHub/cache/index.bin";
    // Safe 64 MB GPU texture ceiling (~256 simultaneous 256x256 RGBA covers without sceGxm OOM)
    static constexpr size_t kMaxVramBytes = 64 * 1024 * 1024;
    // Compact 2 MB secondary RAM RGBA cache (move-only, never copied) — SD card cache handles PNGs
    static constexpr size_t kMaxRamRgbaBytes = 2 * 1024 * 1024;
    // Strict backpressure cap on decoded RGBA images awaiting main-thread GPU upload
    static constexpr size_t kMaxUploadQueue = 4;
    static constexpr int kCoverTargetSize = 256;
    static constexpr int kWorkerCount = 3;

    TextureCache() = default;
    ~TextureCache();

    void init();
    void shutdown();

    // Non-blocking query from UI thread (high priority for visible covers & active hero/hub).
    // If texture was evicted from VRAM but exists in secondary RAM RGBA cache, re-uploads instantaneously (0 ms).
    GLuint requestTexture(const std::string& cacheKey,
                          const std::string& url,
                          bool isCoverSquare = true,
                          Color* outDominantPrimary = nullptr,
                          Color* outDominantSecondary = nullptr);

    // Low-priority background prefetch for adjacent rows/columns without starving visible tiles.
    void prefetchTexture(const std::string& cacheKey,
                         const std::string& url,
                         bool isCoverSquare = true);

    // Seed continuous low-priority background disk pre-caching (256x256 JPEG q85) for ALL catalog covers.
    // When forceRefresh is true, invalidates index.bin and refreshes every cover in the catalog.
    void seedBackgroundCatalogPrefetch(const std::vector<std::pair<std::string, std::string>>& items,
                                       bool forceRefresh = false);

    // Live progress & pause/resume control of background cover caching
    CoverPrefetchProgress getBackgroundPrefetchProgress() const;
    void setBackgroundPrefetchPaused(bool paused);
    void toggleBackgroundPrefetchPaused();
    bool isBackgroundPrefetchPaused() const { return bgPrefetchPaused_.load(); }

    // Called by UI/input loop whenever user navigates or touches screen: temporarily yields
    // low-priority background disk pre-caching so 60 FPS scrolling & input have 0% I/O contention.
    void notifyUserInteraction();

    // While a game hub is open, only its own textures may start loading.
    void setForegroundTextures(std::unordered_set<std::string> keys);
    void addForegroundTexture(const std::string& key);

    // Must be called on the main VitaGL thread every frame (uploads up to maxPerFrame textures & enforces LRU)
    void processUploads(int maxPerFrame = 1);

    size_t currentVramBytes() const { return totalVramBytes_; }

private:
    struct DownloadJob {
        std::string key;
        std::string url;
        bool isCoverSquare = true;
        bool forceOverwrite = false;
    };

    struct ReadyImage {
        std::string key;
        int width = 0;
        int height = 0;
        std::vector<uint8_t> rgba;
        Color domPrimary;
        Color domSecondary;
    };

    struct TransferContext {
        const TextureCache* cache;
        unsigned foregroundGeneration = 0;

        bool interrupted() const {
            return foregroundGeneration != cache->foregroundGeneration_.load();
        }
    };

    struct WorkerContext {
        TextureCache* self = nullptr;
        int workerIndex = 0;
    };

    static int workerThreadEntry(SceSize args, void* argp);
    static void curlShareLockCb(CURL* handle, curl_lock_data data, curl_lock_access access, void* userptr);
    static void curlShareUnlockCb(CURL* handle, curl_lock_data data, void* userptr);

    void workerLoop(int workerIndex);
    bool loadFromCacheOrDownload(CURL* curlHandle, const DownloadJob& job, ReadyImage& out, bool diskOnly, const TransferContext& transfer);
    bool downloadToBuffer(CURL* curlHandle, const std::string& url, std::vector<uint8_t>& outBytes);
    void scanExistingDiskCache();
    bool loadDiskCacheIndex();
    void saveDiskCacheIndexUnlocked();
    bool isUserInteractingRecently() const;
    bool canRetryTexture(const std::string& key);

    GLuint uploadRgbaToGpu(const std::string& key, int w, int h, const uint8_t* rgba,
                           Color domPrimary, Color domSecondary);
    void storeInRamRgbaCache(const std::string& key, int w, int h, std::vector<uint8_t>&& rgba,
                             Color domPrimary, Color domSecondary);
    void evictLruIfNeeded();

    static std::string sanitizeKey(const std::string& key);
    static void extractDominantColors(const uint8_t* rgba, int w, int h, Color& primary, Color& secondary);
    static std::vector<uint8_t> resizeRgbaBilinear(const uint8_t* src, int sw, int sh, int dw, int dh);

    std::unordered_map<std::string, CachedTexture> textures_;
    std::unordered_set<std::string> pendingHigh_;
    std::unordered_set<std::string> pendingPrefetch_;
    std::unordered_map<std::string, uint64_t> retryAfterFrame_;

    // Compact secondary RAM RGBA cache (move-only, 2 MB cap)
    std::unordered_map<std::string, RamCachedRgba> ramRgbaCache_;
    size_t totalRamRgbaBytes_ = 0;

    // Serializes transient stbi_load_from_memory decode peaks across the 3 network workers
    VitaMutex decodeMutex_;
    VitaMutex imageFileMutex_;
    VitaMutex indexFileMutex_;

    mutable VitaMutex queueMutex_;
    std::unordered_set<std::string> foregroundTextures_;
    std::atomic<unsigned> foregroundGeneration_{0};
    std::deque<DownloadJob> highPriorityQueue_;
    std::deque<DownloadJob> prefetchQueue_;
    std::deque<DownloadJob> bgCatalogQueue_;
    std::unordered_set<std::string> diskCachedKeys_;
    std::deque<ReadyImage> uploadQueue_;
    bool indexDirty_ = false;
    size_t indexUnsavedCount_ = 0;

    // Live background cover download progress counters
    std::atomic<bool> bgPrefetchActive_{false};
    std::atomic<uint64_t> lastInteractionUs_{0};
    int uploadsThisFrame_ = 0;
    std::atomic<bool> bgPrefetchPaused_{false};
    std::atomic<bool> bgPrefetchForce_{false};
    std::atomic<size_t> bgPrefetchTotal_{0};
    std::atomic<size_t> bgPrefetchDone_{0};

    // Shared Keep-Alive DNS / Connect / SSL session cache across all 3 workers
    CURLSH* curlShare_ = nullptr;
    VitaMutex shareMutexes_[CURL_LOCK_DATA_LAST];

    SceUID workerThreadIds_[kWorkerCount] = {-1, -1, -1};
    WorkerContext workerContexts_[kWorkerCount];
    std::atomic<bool> running_{false};
    uint64_t frameCounter_ = 0;
    size_t totalVramBytes_ = 0;
    size_t effectiveMaxVramBytes_ = kMaxVramBytes;
};

} // namespace ps5
