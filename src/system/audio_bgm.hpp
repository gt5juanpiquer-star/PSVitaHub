#pragma once

#include <psp2/kernel/threadmgr.h>
#include <atomic>

namespace ps5 {

class AudioBgm {
public:
    AudioBgm() = default;
    ~AudioBgm();

    void start(const char* oggPath = "app0:assets/audio/bgm_ambient.ogg");
    void shutdown();

    bool isMuted() const { return muted_.load(); }
    void setMuted(bool m) { muted_.store(m); }
    void toggleMute() { muted_.store(!muted_.load()); }

private:
    static int audioThreadEntry(SceSize args, void* argp);
    void audioLoop();

    const char* path_ = "app0:assets/audio/bgm_ambient.ogg";
    SceUID threadId_ = -1;
    std::atomic<bool> running_{false};
    std::atomic<bool> muted_{false};
};

} // namespace ps5
