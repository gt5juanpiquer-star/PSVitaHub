#include "system/audio_bgm.hpp"
#include "system/boot_log.hpp"

#include <psp2/audioout.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#include <cmath>
#include <cstring>
#include <vector>

#define STB_VORBIS_NO_PUSHDATA_API
#include "stb_vorbis.c"

namespace ps5 {

AudioBgm::~AudioBgm() {
    shutdown();
}

void AudioBgm::start(const char* oggPath) {
    if (running_.load()) return;
    if (oggPath && *oggPath) path_ = oggPath;

    running_.store(true);
    AudioBgm* self = this;
    threadId_ = sceKernelCreateThread(
        "VitaHubBgm",
        audioThreadEntry,
        0x10000100,
        0x18000, // 96 KB stack for stb_vorbis decoder
        0,
        0,
        nullptr
    );
    if (threadId_ >= 0) {
        sceKernelStartThread(threadId_, sizeof(self), &self);
    } else {
        running_.store(false);
    }
}

void AudioBgm::shutdown() {
    running_.store(false);
    if (threadId_ >= 0) {
        SceUInt timeout = 1500000;
        sceKernelWaitThreadEnd(threadId_, nullptr, &timeout);
        sceKernelDeleteThread(threadId_);
        threadId_ = -1;
    }
}

int AudioBgm::audioThreadEntry(SceSize args, void* argp) {
    (void)args;
    if (!argp) return 0;
    auto* self = *static_cast<AudioBgm**>(argp);
    if (self) self->audioLoop();
    return 0;
}

void AudioBgm::audioLoop() {
    // Load compact OGG into memory once (~156 KB) for zero SD card I/O during playback
    SceUID fd = sceIoOpen(path_, SCE_O_RDONLY, 0);
    if (fd < 0) {
        BootLog::logf("AudioBgm: cannot open %s (0x%08X)", path_, static_cast<unsigned>(fd));
        return;
    }
    SceIoStat st{};
    if (sceIoGetstat(path_, &st) < 0 || st.st_size <= 64 || st.st_size > 4 * 1024 * 1024) {
        sceIoClose(fd);
        return;
    }

    std::vector<uint8_t> oggBytes(static_cast<size_t>(st.st_size));
    size_t got = 0;
    while (got < oggBytes.size()) {
        int n = sceIoRead(fd, oggBytes.data() + got, static_cast<SceSize>(oggBytes.size() - got));
        if (n <= 0) break;
        got += static_cast<size_t>(n);
    }
    sceIoClose(fd);
    if (got != oggBytes.size()) return;

    int err = 0;
    stb_vorbis* vorbis = stb_vorbis_open_memory(oggBytes.data(), static_cast<int>(oggBytes.size()), &err, nullptr);
    if (!vorbis) {
        BootLog::logf("AudioBgm: stb_vorbis_open_memory failed (%d)", err);
        return;
    }

    stb_vorbis_info info = stb_vorbis_get_info(vorbis);
    const int sampleRate = (info.sample_rate == 48000) ? 48000 : 44100;
    constexpr int kChunkSamples = 1024;

    // SCE_AUDIO_OUT_PORT_TYPE_BGM automatically pauses/ducks on LiveArea or when launching a game
    int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, kChunkSamples, sampleRate, SCE_AUDIO_OUT_MODE_STEREO);
    if (port < 0) {
        port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, kChunkSamples, sampleRate, SCE_AUDIO_OUT_MODE_STEREO);
    }
    if (port < 0) {
        stb_vorbis_close(vorbis);
        BootLog::logf("AudioBgm: sceAudioOutOpenPort failed (0x%08X)", static_cast<unsigned>(port));
        return;
    }

    int vols[2] = {SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB};
    sceAudioOutSetVolume(port, static_cast<SceAudioOutChannelFlag>(SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH), vols);

    int16_t pcm[kChunkSamples * 2];
    float gain = 0.0f;
    constexpr float kDigitalBoost = 1.0f; // Track is cleanly mastered & normalized to -3 dBFS

    BootLog::logf("AudioBgm: playing %s (%dHz ch=%d port=%d vol=0dB boost=1.0x)", path_, sampleRate, info.channels, port);

    while (running_.load()) {
        const float targetGain = muted_.load() ? 0.0f : 1.0f;
        int samplesRead = stb_vorbis_get_samples_short_interleaved(vorbis, 2, pcm, kChunkSamples * 2);
        if (samplesRead <= 0) {
            stb_vorbis_seek_start(vorbis);
            samplesRead = stb_vorbis_get_samples_short_interleaved(vorbis, 2, pcm, kChunkSamples * 2);
            if (samplesRead <= 0) {
                sceKernelDelayThread(20 * 1000);
                continue;
            }
        }
        if (samplesRead < kChunkSamples) {
            std::memset(pcm + samplesRead * 2, 0, static_cast<size_t>((kChunkSamples - samplesRead) * 2) * sizeof(int16_t));
        }

        // Clean 1.8x digital gain with strict [-32768, 32767] clamping + anti-click fade on startup/mute
        const float step = (targetGain - gain) / static_cast<float>(kChunkSamples);
        for (int i = 0; i < kChunkSamples; ++i) {
            gain += step;
            if (gain < 0.0f) gain = 0.0f;
            if (gain > 1.0f) gain = 1.0f;
            const float mul = gain * kDigitalBoost;
            int32_t l = static_cast<int32_t>(static_cast<float>(pcm[i * 2 + 0]) * mul);
            int32_t r = static_cast<int32_t>(static_cast<float>(pcm[i * 2 + 1]) * mul);
            if (l > 32767) l = 32767; else if (l < -32768) l = -32768;
            if (r > 32767) r = 32767; else if (r < -32768) r = -32768;
            pcm[i * 2 + 0] = static_cast<int16_t>(l);
            pcm[i * 2 + 1] = static_cast<int16_t>(r);
        }

        sceAudioOutOutput(port, pcm);
    }

    sceAudioOutReleasePort(port);
    stb_vorbis_close(vorbis);
}

} // namespace ps5
