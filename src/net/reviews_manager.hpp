#pragma once

#include "system/vita_mutex.hpp"
#include <psp2/kernel/threadmgr.h>
#include <atomic>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace ps5 {

// Default Cloudflare Workers + D1 global reviews API (active out-of-the-box for all users)
#ifndef DEFAULT_REVIEWS_API_URL
#define DEFAULT_REVIEWS_API_URL "https://psvitahub-reviews.psvitahub-api.workers.dev"
#endif

struct ReviewComment {
    int64_t id = 0;
    std::string nickname;
    int rating = 5;
    std::string lang;
    std::string comment;
    int64_t createdAt = 0;
};

struct ItemReviewsData {
    std::string itemId;
    float avgRating = 0.0f;
    int voteCount = 0;
    int histogram[5] = {0, 0, 0, 0, 0}; // [0]=1★ .. [4]=5★
    bool loaded = false;
    bool loading = false;
    std::vector<ReviewComment> comments;
};

struct ReviewSubmitStatus {
    bool pending = false;
    bool done = false;
    bool ok = false;
    std::string message;
    std::string itemId;
};

class ReviewsManager {
public:
    static constexpr const char* kCacheDir = "ux0:data/PSVitaHub/reviews_cache";
    static constexpr const char* kProfilePath = "ux0:data/PSVitaHub/user_profile.txt";

    ReviewsManager() = default;
    ~ReviewsManager();

    void init();
    void shutdown();

    std::string getDeviceHash() const { return deviceHash_; }
    std::string getNickname() const;
    void setNickname(const std::string& nick);

    ItemReviewsData getCachedReviews(const std::string& itemId, const std::string& lang, size_t maxComments) const;
    void fetchReviewsAsync(const std::string& itemId, const std::string& langFilter = "all");
    void cancelFetch();
    bool submitReviewAsync(const std::string& itemId,
                           int rating,
                           const std::string& lang,
                           const std::string& comment);
    ReviewSubmitStatus pollSubmitStatus();

private:
    static int workerThreadEntry(SceSize args, void* argp);
    void workerLoop();
    void initDeviceHash();
    void loadProfile();
    void saveProfileLocked() const;
    void loadItemCacheFromDisk(const std::string& itemId, const std::string& lang, unsigned generation);
    void saveItemCacheToDisk(const std::string& key, const std::string& rawJson) const;
    bool parseReviewsJson(const std::string& itemId, const std::string& rawJson, ItemReviewsData& out) const;

    mutable VitaMutex mutex_;
    std::string apiBaseUrl_ = DEFAULT_REVIEWS_API_URL;
    std::string deviceHash_;
    std::string nickname_ = "VitaPlayer";

    std::unordered_map<std::string, ItemReviewsData> cache_;

    // Async fetch queue (latest requested item wins)
    void cancelFetchLocked();
    std::atomic<unsigned> fetchGeneration_{0};
    bool hasPendingFetch_ = false;
    std::string fetchItemId_;
    std::string fetchLang_ = "all";

    // Async submit job
    bool hasPendingSubmit_ = false;
    std::string submitItemId_;
    int submitRating_ = 5;
    std::string submitLang_ = "es";
    std::string submitComment_;
    ReviewSubmitStatus submitStatus_;

    SceUID threadId_ = -1;
    std::atomic<bool> running_{false};
};

} // namespace ps5
