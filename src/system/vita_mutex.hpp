#pragma once

#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/threadmgr/lw_mutex.h>

namespace ps5 {

// Native PS Vita kernel lightweight mutex (SceKernelLwMutexWork).
// Unlike VitaSDK's libstdc++ std::mutex (which compiles to a no-op when pthread_create is not linked),
// VitaMutex provides guaranteed hardware-backed mutual exclusion across all sceKernelCreateThread workers.
class VitaMutex {
public:
    VitaMutex() {
        sceKernelCreateLwMutex(&work_, "VitaHubMtx", 0, 0, nullptr);
    }

    ~VitaMutex() {
        sceKernelDeleteLwMutex(&work_);
    }

    VitaMutex(const VitaMutex&) = delete;
    VitaMutex& operator=(const VitaMutex&) = delete;

    void lock() {
        sceKernelLockLwMutex(&work_, 1, nullptr);
    }

    void unlock() {
        sceKernelUnlockLwMutex(&work_, 1);
    }

private:
    SceKernelLwMutexWork work_{};
};

class VitaLockGuard {
public:
    explicit VitaLockGuard(VitaMutex& m) : mutex_(m) {
        mutex_.lock();
    }
    ~VitaLockGuard() {
        mutex_.unlock();
    }

    VitaLockGuard(const VitaLockGuard&) = delete;
    VitaLockGuard& operator=(const VitaLockGuard&) = delete;

private:
    VitaMutex& mutex_;
};

} // namespace ps5
