#pragma once

#include "net/catalog_manager.hpp"
#include "system/vita_mutex.hpp"
#include <psp2/kernel/threadmgr.h>
#include <atomic>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ps5 {

enum class DownloadMode : int {
    FullPackage = 0, // Game + Data Files (if any)
    BaseOnly = 1     // Only VPK / PKG executable
};

enum class TaskState : int {
    Queued = 0,
    DownloadingNativeBgdl = 1,
    DownloadingCurl = 2,
    ExtractingData = 3,
    InstallingLiveArea = 4,
    Completed = 5,
    Failed = 6,
    Preparing = 7
};

struct DownloadTaskInfo {
    std::string id;           // Game ID or native bgdl folder ID
    std::string taskId;       // Exact queue task_id (e.g. "gtasa", "gtasa_data")
    std::string bgdlFolder;   // Exact hex folder inside ux0:bgdl/t/<bgdlFolder>/
    std::string title;
    std::string titleId;
    std::string platformTag;
    std::string sizeLabel;
    std::string statusText;
    std::string speedLabel;
    uint32_t nativeBgdlId = 0;
    uint64_t downloadedBytes = 0;
    uint64_t totalBytes = 0;
    int progressPct = 0;
    TaskState state = TaskState::Queued;
    bool isNativeBgdl = false;
};

class BgdlManager {
public:
    static constexpr const char* kTempDir = "ux0:data/PSVitaHub/tmp";
    static constexpr const char* kVpkStageDir = "ux0:data/psvitahub_vpk";
    static constexpr const char* kBgdlRifPath = "ux0:bgdl/work.bin";

    BgdlManager() = default;
    ~BgdlManager();

    void init();
    void shutdown();

    struct DownloadFailureInfo {
        std::string title;
        std::string titleId;
        std::string source;
        std::string vpkUrl;
        std::string dataUrl;
        std::string errorType;
        std::string errorDetail;
    };

    // Enqueue a game download synchronously (called from worker thread) or non-blocking from 60 FPS UI thread
    bool enqueueDownload(const CatalogEntry& entry, DownloadMode mode, std::string& outToastMessage);
    bool enqueueDownloadAsync(const CatalogEntry& entry, DownloadMode mode, std::string& outImmediateMsg);
    bool popAsyncNotification(std::string& outMsg);
    bool popDownloadFailure(DownloadFailureInfo& outFailure);
    static void appendDownloadErrorLog(const std::string& title,
                                       const std::string& titleId,
                                       const std::string& url,
                                       long httpCode,
                                       const std::string& detail);

    // Cancel an active or queued download (aborts proxy, deletes ux0:bgdl/t/<id>/ & queue JSON)
    bool cancelTask(const std::string& idOrTaskId, std::string& outToastMessage);

    // History management & failed ux0:bgdl/t/ auto-cleanup
    int clearHistory(std::string& outToastMessage);
    bool removeHistoryEntry(const std::string& idOrTaskId, std::string& outToastMessage);
    void cleanupFailedBgdlTasks();

    // Uninstall an installed Vita/Port/PSP/PS1 title via scePromoterUtilityDeletePkg (+ Port ux0:data/ folder)
    bool uninstallTitle(const CatalogEntry& entry, std::string& outMessage);
    bool enqueueUninstallAsync(const CatalogEntry& entry, std::string& outImmediateMsg);
    uint32_t installedCacheVersion() const { return installedCacheVersion_.load(); }

    // Regenerate NoNpDrm work.bin license directly from zRIF index into ux0:app/<TITLEID>/sce_sys/package/work.bin
    bool regenerateZrifLicense(const CatalogEntry& entry, std::string& outMessage);

    // Periodically polls ux0:bgdl/t/ (d0.pdb) and atomic ux0:data/PSVitaHub/queue/*.json
    void pollNativeBgdlTasks();
    void requestImmediatePoll() { pollNow_.store(true, std::memory_order_relaxed); }
    uint64_t getCachedUx0FreeBytes() const { return cachedUx0FreeBytes_.load(std::memory_order_relaxed); }

    // True when local HTTP proxy (127.0.0.1:19850) is alive (either permanent SceShell daemon or temp fallback)
    bool isDaemonProxyAlive() const { return daemonProxyAlive_; }
    bool isUsingPermanentDaemonProxy() const { return externalDaemonProxy_; }
    // True when psvitahub_daemon.suprx has written a fresh heartbeat in ux0:data/PSVitaHub/daemon_alive.txt
    static bool isDaemonWatcherAlive();

    // Thread-safe snapshot for the PS5 Downloads Drawer and Game Hub progress bar
    std::vector<DownloadTaskInfo> getTasksSnapshot() const;
    bool findTaskForGame(const std::string& gameId, DownloadTaskInfo& out) const;
    bool hasActiveDownloads() const;
    float overallActiveProgress() const;

    // Storage & zero-I/O RAM-cached installed app inspection (refreshInstalledCache scans ux0:/ur0: once)
    struct StorageCheckResult {
        bool sufficient = true;
        uint64_t requiredBytes = 0;
        uint64_t freeBytes = 0;
    };
    static StorageCheckResult checkUx0SpaceForEntry(const CatalogEntry& entry, DownloadMode mode);
    static uint64_t getUx0FreeBytes();
    static uint64_t getUx0TotalBytes();
    void refreshInstalledCache();
    bool isTitleInstalledCached(const CatalogEntry& entry) const;
    bool getInstalledVersionCached(const CatalogEntry& entry, std::string& outVer) const;
    bool hasUpdateAvailableCached(const CatalogEntry& entry, std::string& outInstalledVer) const;
    static bool isVersionNewer(const std::string& catalogVer, const std::string& installedVer);
    static bool isTitleInstalled(const CatalogEntry& entry);

    // Low-level zRIF -> work.bin decoding (exposed for tests/regeneration)
    static bool lookupZrif(const std::string& contentId, const std::string& titleId, std::string& outZrif);
    static bool decodeZrifToBytes(const std::string& zrif, std::vector<uint8_t>& outBytes, std::string& outErr);
    static bool createSyntheticPspRif(const std::string& contentId, std::vector<uint8_t>& outBytes);

private:
    struct InternalJob {
        CatalogEntry entry;
        DownloadMode mode = DownloadMode::FullPackage;
    };

    // Native SceShellSvc IPMI SceDownload injection (PKGj/FAPS compatible)
    bool initNativeShellDownload();
    bool enqueueNativeBgdl(const std::string& title,
                           const std::string& url,
                           const std::string& rifPath,
                           const std::string& iconPath,
                           int bgdlType,
                           uint32_t& outBgdlId,
                           std::string& outErr);

    // Background post-BGDL installer & async enqueue worker thread
    static int workerThreadEntry(SceSize args, void* argp);
    void handoffReadyPackages(uint64_t freeBytes);
    std::string prepareNativeRif(const std::string& zrif, const std::string& contentId,
                                 const std::string& titleId, bool pspOrPs1);
    void workerLoop();
    void processAsyncEnqueueJob(const InternalJob& job);
    void installPluginJob(const CatalogEntry& entry);
    void pushAsyncNotification(const std::string& msg);
    void finalizeReadyBgdlTasks();

    // Minizip extraction & Vita Promoter installation (post-BGDL only, zero in-app curl downloads)
    bool extractZipMinizip(const std::string& zipPath,
                           const std::string& destDir,
                           const std::string& taskId,
                           const std::string& stageLabel,
                           int basePct,
                           int spanPct,
                           std::string& outErr);
    bool buildFakeHeadBin(const std::string& packageDir, std::string& outErr);
    bool promoteVpkDirectory(const std::string& stagedDir, std::string& outErr);

    void updateTaskState(const std::string& taskId, TaskState st, int pct,
                         const std::string& statusText, const std::string& speedLabel = "");

    // Read Sony's ux0:bgdl/t/<id>/d0.pdb binary metadata
    static bool parseBgdlPdb(const std::string& pdbPath, DownloadTaskInfo& outTask);

    mutable VitaMutex mutex_;
    std::vector<DownloadTaskInfo> managedTasks_;
    std::vector<DownloadTaskInfo> nativeBgdlTasks_;
    std::unordered_set<std::string> cancelledIds_;
    std::deque<InternalJob> pendingEnqueueQueue_;
    std::deque<CatalogEntry> pendingUninstallQueue_;
    std::deque<std::string> asyncNotifications_;
    std::deque<DownloadFailureInfo> asyncFailures_;
    std::unordered_map<std::string, int> finalizeRetries_;
    std::atomic<uint32_t> installedCacheVersion_{0};
    std::atomic<uint64_t> cachedUx0FreeBytes_{0};
    std::atomic<bool> pollNow_{false};

    // RAM-only installed cache (0 disk I/O per frame!)
    mutable VitaMutex installedMutex_;
    std::unordered_set<std::string> installedAppIds_;
    std::unordered_map<std::string, std::string> installedAppVersions_;
    std::unordered_set<std::string> installedPspIds_;
    std::unordered_set<std::string> installedDataDirs_;
    std::unordered_set<std::string> installedPlugins_;

    bool isTaskCancelled(const std::string& idOrTaskId) const;
    bool probeDaemonProxyHandshake();
    bool bindLocalProxySocket();

    SceUID workerThreadId_ = -1;
    SceUID proxyThreadId_ = -1;
    int proxyListenSock_ = -1;
    std::atomic<bool> running_{false};
    bool nativeBgdlReady_ = false;
    bool daemonProxyAlive_ = false;
    bool externalDaemonProxy_ = false;
    std::atomic<int> connectedDaemonVersion_{0};
    void* nativeDownloadClass_ = nullptr;

    static int proxyThreadEntry(SceSize args, void* argp);
    static int proxyClientThreadEntry(SceSize args, void* argp);
    void proxyServerLoop();
    void handleProxyClient(int clientSock);
    static bool resolveUpstreamMetadata(const std::string& url,
                                        std::string& outEffectiveUrl,
                                        uint64_t& outContentLength,
                                        long* outHttpCode = nullptr);
    bool startDirectVpkFallback(const CatalogEntry& entry,
                                const std::string& resolvedUrl,
                                uint64_t expectedBytes,
                                std::string& outToastMessage);
    void loadQueueJsonTasks(std::vector<DownloadTaskInfo>& outTasks,
                            std::unordered_set<std::string>& cancelledNativeTasks);
    std::unordered_map<std::string, unsigned> missingNativeTaskPolls_;
};

} // namespace ps5
