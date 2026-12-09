#pragma once

#include "system/vita_mutex.hpp"
#include <psp2/kernel/threadmgr.h>
#include <atomic>
#include <cstdint>
#include <string>

namespace ps5 {

enum class SelfUpdateState : int {
    Idle = 0,
    Checking,
    UpToDate,
    UpdateAvailable,
    Downloading,
    Installing,
    Installed,
    Error
};

struct SelfUpdateStatus {
    SelfUpdateState state = SelfUpdateState::Idle;
    std::string latestVersion;
    std::string releaseNotes;
    std::string downloadUrl;
    uint64_t assetSizeBytes = 0;
    std::string assetDigest;
    int progressPct = 0;
    std::string statusText;
};

class SelfUpdater {
public:
    SelfUpdater() = default;
    ~SelfUpdater();

    void checkAsync();
    bool startInstallAsync();
    void shutdown();

    SelfUpdateStatus status() const;

    static bool isRemoteVersionNewer(const std::string& remoteTag);

private:
    static int checkThreadEntry(SceSize args, void* argp);
    static int installThreadEntry(SceSize args, void* argp);

    void runCheck();
    void runDownloadAndInstall();
    void joinFinishedThreads();

    mutable VitaMutex mutex_;
    SelfUpdateStatus status_;

    SceUID checkThreadId_ = -1;
    SceUID installThreadId_ = -1;
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> checkRunning_{false};
    std::atomic<bool> installRunning_{false};
};

} // namespace ps5
