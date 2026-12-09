#pragma once

#include "system/vita_mutex.hpp"
#include <psp2/kernel/threadmgr.h>
#include <atomic>
#include <string>
#include <unordered_map>

namespace ps5 {

class TrailerManager {
public:
    static constexpr const char* kCachePath = "ux0:data/PSVitaHub/trailers_cache.json";
    static constexpr const char* kDebugLogPath = "ux0:data/PSVitaHub/trailer_debug.log";

    TrailerManager() = default;
    ~TrailerManager();

    void init();
    void shutdown();

    // Returns cached YouTube videoId (11 chars) immediately if known, or empty string.
    std::string getCachedVideoId(const std::string& itemId) const;

    // Starts a lightweight async YouTube search if not cached yet.
    void requestTrailerAsync(const std::string& itemId,
                             const std::string& title,
                             const std::string& platformTag);

    void cancelSearch();

    static std::string thumbnailUrl(const std::string& videoId);
    static std::string watchUrl(const std::string& videoId);
    static std::string searchFallbackUrl(const std::string& title, const std::string& platformTag);

private:
    static int workerThreadEntry(SceSize args, void* argp);
    void workerLoop();
    void loadCache();
    void saveCache() const;
    std::string searchYouTubeVideoId(const std::string& query, unsigned generation) const;

    mutable VitaMutex mutex_;
    std::unordered_map<std::string, std::string> cache_; // itemId -> videoId (or "" for negative cache)
    std::string pendingItemId_;
    std::string pendingQuery_;
    bool hasPending_ = false;
    std::atomic<unsigned> searchGeneration_{0};

    SceUID threadId_ = -1;
    std::atomic<bool> running_{false};
};

} // namespace ps5
