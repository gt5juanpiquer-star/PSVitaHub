#include "common/version.hpp"
#include "net/catalog_manager.hpp"
#include "net/texture_cache.hpp"
#include "system/audio_bgm.hpp"
#include "system/bgdl_manager.hpp"
#include "system/boot_log.hpp"
#include "system/i18n.hpp"
#include "system/self_updater.hpp"
#include "system/vita_mutex.hpp"
#include "ui/ps5_renderer.hpp"
#include "ui/screens.hpp"

#include <curl/curl.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <psp2/apputil.h>
#include <psp2/common_dialog.h>
#include <psp2/ctrl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/rng.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/net/http.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/power.h>
#include <psp2/sysmodule.h>
#include <psp2/touch.h>

#include <cstring>
#include <exception>
#include <memory>
#include <vector>

// Generous 64 MB user heap (VitaGL still has ~145+ MB free RAM) alongside trimmed SAX catalog & bounded TextureCache
extern "C" {
unsigned int _newlib_heap_size_user = 64 * 1024 * 1024;
int sceLibcHeapSize = 64 * 1024 * 1024;

// Suppress libvitaGL's compiled-in 3D splashscreen (linked via -Wl,--wrap=invoke_splashscreen)
// so PS Vita Hub displays its own branded 960x544 splash_psvitahub.png from the very first frame.
void __wrap_invoke_splashscreen(void) {}

// Keep segment 0 (.text/.rodata) clear of the 64 KB segment-1 boundary so vita-elf-create
// always has >4 KB headroom to append SCE module metadata.
__attribute__((used, section(".rodata")))
const unsigned char psvitahub_velf_seg0_pad[8192] = { 0x50, 0x53, 0x56, 0x48 };
}

namespace {

static std::vector<uint8_t> gNetMemory;
static std::vector<std::unique_ptr<ps5::VitaMutex>> gOpenSslLocks;

void openSslLockCallback(int mode, int type, const char* file, int line) {
    (void)file;
    (void)line;
    if (type < 0 || static_cast<size_t>(type) >= gOpenSslLocks.size() ||
        !gOpenSslLocks[static_cast<size_t>(type)]) {
        return;
    }
    if (mode & CRYPTO_LOCK) {
        gOpenSslLocks[static_cast<size_t>(type)]->lock();
    } else {
        gOpenSslLocks[static_cast<size_t>(type)]->unlock();
    }
}

unsigned long openSslThreadIdCallback(void) {
    return static_cast<unsigned long>(sceKernelGetThreadId());
}

void openSslThreadIdExCallback(CRYPTO_THREADID* id) {
    CRYPTO_THREADID_set_numeric(id, static_cast<unsigned long>(sceKernelGetThreadId()));
}

// Hardware RNG method for OpenSSL 1.0.2 using PS Vita's kernel sceKernelGetRandomNumber().
// Completely bypasses OpenSSL 1.0.2i's broken software md_rand.c:327 assertion
// ("md_c[1] == md_count[1]" in ssleay_rand_add) under concurrent HTTPS worker threads!
void vitaRandSeed(const void* buf, int num) { (void)buf; (void)num; }
void vitaRandCleanup(void) {}
void vitaRandAdd(const void* buf, int num, double entropy) { (void)buf; (void)num; (void)entropy; }
int vitaRandStatus(void) { return 1; }
int vitaRandBytes(unsigned char* buf, int num) {
    if (!buf || num <= 0) return 1;
    int off = 0;
    while (off < num) {
        int chunk = (num - off > 64) ? 64 : (num - off);
        if (sceKernelGetRandomNumber(buf + off, static_cast<SceSize>(chunk)) < 0) {
            return 0;
        }
        off += chunk;
    }
    return 1;
}

static const RAND_METHOD gVitaHwRandMethod = {
    vitaRandSeed,
    vitaRandBytes,
    vitaRandCleanup,
    vitaRandAdd,
    vitaRandBytes,
    vitaRandStatus
};

void initOpenSslThreadSafety() {
    const int nLocks = CRYPTO_num_locks();
    if (nLocks > 0) {
        gOpenSslLocks.clear();
        gOpenSslLocks.reserve(static_cast<size_t>(nLocks));
        for (int i = 0; i < nLocks; ++i) {
            gOpenSslLocks.push_back(std::make_unique<ps5::VitaMutex>());
        }
        CRYPTO_THREADID_set_callback(openSslThreadIdExCallback);
        CRYPTO_set_id_callback(openSslThreadIdCallback);
        CRYPTO_set_locking_callback(openSslLockCallback);
    }
    RAND_set_rand_method(&gVitaHwRandMethod);
}

void shutdownOpenSslThreadSafety() {
    CRYPTO_set_locking_callback(nullptr);
    CRYPTO_set_id_callback(nullptr);
    CRYPTO_THREADID_set_callback(nullptr);
    gOpenSslLocks.clear();
}

bool fileExists(const char* path) {
    SceIoStat st{};
    return sceIoGetstat(path, &st) >= 0;
}

void initBaseVitaServices() {
    ps5::BootLog::reset();
    ps5::BootLog::logf("initBaseVitaServices: begin (heap=64MB)");

    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);
    ps5::BootLog::logf("Clocks configured (444/222/222/166)");

    SceAppUtilInitParam initParam{};
    SceAppUtilBootParam bootParam{};
    int rAppUtil = sceAppUtilInit(&initParam, &bootParam);
    ps5::BootLog::logf("sceAppUtilInit -> 0x%08X", static_cast<unsigned>(rAppUtil));

    // Automatic PS Vita system language detection (Spanish -> ES, others -> EN)
    ps5::I18n::detectSystemLanguage();
    ps5::BootLog::logf("System language detected: %s", ps5::I18n::langCode());

    SceCommonDialogConfigParam cdParam;
    sceCommonDialogConfigParamInit(&cdParam);
    int rCd = sceCommonDialogSetConfigParam(&cdParam);
    ps5::BootLog::logf("sceCommonDialogSetConfigParam -> 0x%08X", static_cast<unsigned>(rCd));

    const bool hasUr0Shacc = fileExists("ur0:data/libshacccg.suprx");
    const bool hasVs0Shacc = fileExists("vs0:sys/external/libshacccg.suprx");
    ps5::BootLog::logf("libshacccg.suprx check: ur0=%d vs0=%d", hasUr0Shacc ? 1 : 0, hasVs0Shacc ? 1 : 0);
    if (!hasUr0Shacc && hasVs0Shacc) {
        SceUID mod = sceKernelLoadStartModule("vs0:sys/external/libshacccg.suprx", 0, nullptr, 0, nullptr, nullptr);
        ps5::BootLog::logf("Preloaded vs0 libshacccg.suprx -> 0x%08X", static_cast<unsigned>(mod));
    }

    int rAvc = sceSysmoduleLoadModule(SCE_SYSMODULE_AVCDEC);
    ps5::BootLog::logf("sceSysmoduleLoadModule(SCE_SYSMODULE_AVCDEC) -> 0x%08X", static_cast<unsigned>(rAvc));

    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    ps5::BootLog::logf("initBaseVitaServices: done");
}

void initDeferredNetworkServices() {
    ps5::BootLog::logf("initDeferredNetworkServices: begin");
    int rNetMod = sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
    int rSslMod = sceSysmoduleLoadModule(SCE_SYSMODULE_SSL);
    int rHttpMod = sceSysmoduleLoadModule(SCE_SYSMODULE_HTTP);
    ps5::BootLog::logf("Sysmodules loaded: NET=0x%08X SSL=0x%08X HTTP=0x%08X",
                       static_cast<unsigned>(rNetMod),
                       static_cast<unsigned>(rSslMod),
                       static_cast<unsigned>(rHttpMod));

    int promLoaded = sceSysmoduleIsLoadedInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL);
    ps5::BootLog::logf("Internal PROMOTER_UTIL status: 0x%08X", static_cast<unsigned>(promLoaded));

    gNetMemory.resize(2 * 1024 * 1024);
    SceNetInitParam netParam{};
    netParam.memory = gNetMemory.data();
    netParam.size = static_cast<int>(gNetMemory.size());
    netParam.flags = 0;
    int rNet = sceNetInit(&netParam);
    int rCtl = sceNetCtlInit();
    ps5::BootLog::logf("sceNetInit=0x%08X sceNetCtlInit=0x%08X",
                       static_cast<unsigned>(rNet), static_cast<unsigned>(rCtl));

    // Register VitaMutex OpenSSL locks + PS Vita hardware RNG BEFORE concurrent libcurl TLS
    initOpenSslThreadSafety();
    ps5::BootLog::logf("OpenSSL VitaMutex locks (%d) + Vita HW RNG enabled", CRYPTO_num_locks());

    CURLcode rCurl = curl_global_init(CURL_GLOBAL_DEFAULT);
    ps5::BootLog::logf("curl_global_init -> %d", static_cast<int>(rCurl));
    ps5::BootLog::logf("initDeferredNetworkServices: done");
}

void shutdownVitaSystemServices() {
    ps5::BootLog::logf("shutdownVitaSystemServices: begin");
    curl_global_cleanup();
    shutdownOpenSslThreadSafety();
    sceNetCtlTerm();
    sceNetTerm();
    sceSysmoduleUnloadModule(SCE_SYSMODULE_HTTP);
    sceSysmoduleUnloadModule(SCE_SYSMODULE_SSL);
    sceSysmoduleUnloadModule(SCE_SYSMODULE_NET);
    sceAppUtilShutdown();
}

struct RepeatTracker {
    float holdTime = 0.0f;
    float nextRepeat = 0.0f;

    bool update(bool active, float dt) {
        if (!active) {
            holdTime = 0.0f;
            nextRepeat = 0.0f;
            return false;
        }
        if (holdTime == 0.0f) {
            holdTime = 0.0001f;
            nextRepeat = 0.28f;
            return true;
        }
        holdTime += dt;
        if (holdTime >= nextRepeat) {
            nextRepeat = holdTime + 0.11f;
            return true;
        }
        return false;
    }
};

} // namespace

int main(int argc, char* argv[]) {
    (void)argc;
    (void)argv;

    // 1) Minimal base services + VitaGL renderer FIRST
    initBaseVitaServices();

    ps5::BootLog::logf("Creating PS Vita Hub renderer...");
    ps5::PS5Renderer renderer;
    if (!renderer.init()) {
        ps5::BootLog::logf("FATAL: Renderer::init returned false");
        sceAppUtilShutdown();
        sceKernelExitProcess(1);
        return 1;
    }
    ps5::BootLog::logf("Renderer initialized OK");

    // 2) Render 3 clean boot frames BEFORE initializing network, libcurl, or worker threads
    const char* kBootSteps[3] = {
        ps5::I18n::tr("Iniciando PS Vita Hub...", "Starting PS Vita Hub..."),
        ps5::I18n::tr("Preparando motor gráfico...", "Preparing graphics engine..."),
        ps5::I18n::tr("Cargando biblioteca local...", "Loading local library...")
    };
    for (int f = 0; f < 3; ++f) {
        renderer.beginFrame(1.0f / 60.0f);
        renderer.drawBootSplash(0.12f + f * 0.12f, kBootSteps[f], 1.0f);
        renderer.endFrame(false);
    }
    ps5::BootLog::logf("Rendered 3 clean initial frames OK");

    // 3) Deferred network, OpenSSL HW RNG, TextureCache, BgdlManager, AudioBgm, and CatalogManager startup
    initDeferredNetworkServices();

    ps5::CatalogManager catalogs;
    ps5::TextureCache textures;
    ps5::BgdlManager bgdl;
    ps5::AudioBgm bgm;
    ps5::SelfUpdater updater;

    ps5::BootLog::logf("Initializing TextureCache (3 workers, 64 MB VRAM + RAM cache)...");
    textures.init();
    ps5::BootLog::logf("Initializing BgdlManager...");
    bgdl.init();
    ps5::BootLog::logf("Starting ambient PS5 BGM (app0:assets/audio/bgm_ambient.ogg)...");
    bgm.start("app0:assets/audio/bgm_ambient.ogg");
    ps5::BootLog::logf("Starting disk-first CatalogManager load (PS Vita Hub v%s)...", APP_VERSION_STR);
    catalogs.startAsyncSync(false);
    updater.checkAsync();

    renderer.beginFrame(1.0f / 60.0f);
    renderer.drawBootSplash(0.55f, ps5::I18n::tr("Cargando catálogos de PS Vita...", "Loading PS Vita catalogs..."), 1.0f);
    renderer.endFrame(false);

    ps5::BootLog::logf("Initializing PS Vita Hub UI (including taiHEN plugin audit)...");
    ps5::PS5StoreUI ui(renderer, catalogs, textures, bgdl, bgm, updater);
    ui.init();

    // Give the 60 FPS UI + input main thread high scheduling priority over background workers
    sceKernelChangeThreadPriority(0, 0x70);

    // Hold Splash Screen until:
    // 1) All catalog sources (PSVitaAlive + VitaDB + VitaForge) finish loading & deduplicating
    // 2) First 8-10 visible covers are uploaded to TextureCache (zero visual jump on entry!)
    {
        const uint64_t gateStartUs = sceKernelGetProcessTimeWide();
        bool catalogReady = false;
        uint64_t coverStartUs = 0;
        while (true) {
            const uint64_t nowUs = sceKernelGetProcessTimeWide();
            const float elapsedSec = static_cast<float>(nowUs - gateStartUs) / 1000000.0f;
            const ps5::CatalogStatus cst = catalogs.status();

            float splashProg = 0.55f;
            std::string splashMsg = ps5::I18n::tr("Fusionando catálogos (PSVitaAlive + VitaDB + VitaForge)...",
                                                  "Merging catalogs (PSVitaAlive + VitaDB + VitaForge)...");

            if (!catalogReady) {
                splashProg = 0.35f + 0.45f * (static_cast<float>(std::clamp(cst.progressPct, 0, 100)) / 100.0f);
                if (!cst.statusText.empty()) splashMsg = cst.statusText;
                if ((cst.synced && !cst.loading) || elapsedSec >= 12.0f) {
                    catalogReady = true;
                    coverStartUs = nowUs;
                }
            }

            if (catalogReady) {
                textures.processUploads(4);
                int totalCovers = 0;
                const int readyCovers = ui.preloadInitialCovers(10, totalCovers);
                const int targetCovers = std::min(totalCovers, 8);
                const float coverElapsed = static_cast<float>(nowUs - coverStartUs) / 1000000.0f;
                const float frac = (targetCovers > 0)
                    ? std::min(1.0f, static_cast<float>(readyCovers) / static_cast<float>(targetCovers))
                    : 1.0f;
                splashProg = 0.80f + 0.20f * frac;
                splashMsg = ps5::I18n::tr("Cargando portadas iniciales...", "Loading initial covers...");
                if (readyCovers >= targetCovers || coverElapsed >= 2.5f) {
                    ps5::BootLog::logf("Boot gate complete: catalogReady=1 covers=%d/%d (%.2fs)",
                                       readyCovers, totalCovers, elapsedSec);
                    break;
                }
            }

            renderer.beginFrame(1.0f / 60.0f);
            renderer.drawBootSplash(splashProg, splashMsg.c_str(), 1.0f);
            renderer.endFrame(false);
        }
    }

    ps5::BootLog::logf("Entering 60 FPS main loop");

    ps5::InputState input{};
    RepeatTracker repUp, repDown, repLeft, repRight;
    uint64_t prevTimeUs = sceKernelGetProcessTimeWide();
    uint64_t lastCtrlTimeStamp = 0;
    float splashFadeAlpha = 1.0f; // Smooth ~300 ms fade-out from splash into ready home screen

    bool running = true;
    while (running) {
        const uint64_t nowUs = sceKernelGetProcessTimeWide();
        float dt = static_cast<float>(nowUs - prevTimeUs) / 1000000.0f;
        prevTimeUs = nowUs;
        if (dt <= 0.0001f || dt > 0.1f) dt = 1.0f / 60.0f;

        // Read full 16-packet hardware controller ring buffer so quick taps between frames are NEVER dropped!
        SceCtrlData pads[16]{};
        int nPads = sceCtrlPeekBufferPositive(0, pads, 16);
        if (nPads < 1) nPads = 1;

        uint32_t prevBtn = input.buttons;
        uint32_t pressedAccum = 0;
        uint32_t latestBtn = pads[nPads - 1].buttons;
        for (int i = 0; i < nPads; ++i) {
            if (pads[i].timeStamp <= lastCtrlTimeStamp && lastCtrlTimeStamp != 0) continue;
            pressedAccum |= (pads[i].buttons & ~prevBtn);
            prevBtn = pads[i].buttons;
            lastCtrlTimeStamp = pads[i].timeStamp;
        }
        const SceCtrlData& pad = pads[nPads - 1];
        input.prevButtons = input.buttons;
        input.buttons = latestBtn;
        input.pressed = pressedAccum | (input.buttons & ~input.prevButtons);

        const bool stickLeft  = pad.lx < 68;
        const bool stickRight = pad.lx > 188;
        const bool stickUp    = pad.ly < 68;
        const bool stickDown  = pad.ly > 188;

        const bool upTap    = (input.pressed & SCE_CTRL_UP) != 0;
        const bool downTap  = (input.pressed & SCE_CTRL_DOWN) != 0;
        const bool leftTap  = (input.pressed & SCE_CTRL_LEFT) != 0;
        const bool rightTap = (input.pressed & SCE_CTRL_RIGHT) != 0;

        input.navUp    = repUp.update((pad.buttons & SCE_CTRL_UP) || stickUp, dt) || upTap;
        input.navDown  = repDown.update((pad.buttons & SCE_CTRL_DOWN) || stickDown, dt) || downTap;
        input.navLeft  = repLeft.update((pad.buttons & SCE_CTRL_LEFT) || stickLeft, dt) || leftTap;
        input.navRight = repRight.update((pad.buttons & SCE_CTRL_RIGHT) || stickRight, dt) || rightTap;

        if (input.pressed != 0 || input.navUp || input.navDown || input.navLeft || input.navRight) {
            textures.notifyUserInteraction();
        }

        // Front capacitive touch is sampled at full hardware rate inside PS5StoreUI::TouchController
        input.touchTapped = false;

        try {
            // Strict 1-texture-per-frame GPU upload budget keeps scrolling locked at 60 FPS
            textures.processUploads(1);

            renderer.beginFrame(dt);
            ui.update(dt, input);
            ui.render();
            if (splashFadeAlpha > 0.001f) {
                splashFadeAlpha = std::max(0.0f, splashFadeAlpha - dt / 0.30f);
                const float u = 1.0f - splashFadeAlpha;
                const float fade = 1.0f - u * u * u;
                if (fade > 0.005f) {
                    renderer.drawBootSplash(1.0f, ps5::I18n::tr("¡Listo!", "Ready!"), fade);
                }
            }
            renderer.endFrame(ui.isImeDialogActive());
            if (ui.shouldExit()) {
                running = false;
            }
        } catch (const std::exception& ex) {
            ps5::BootLog::logf("Main loop exception caught (recovered): %s", ex.what());
        } catch (...) {
            ps5::BootLog::logf("Main loop unknown exception caught (recovered)");
        }
    }

    ui.shutdownWorkers();
    updater.shutdown();
    bgm.shutdown();
    catalogs.shutdown();
    bgdl.shutdown();
    textures.shutdown();
    renderer.shutdown();
    sceSysmoduleUnloadModule(SCE_SYSMODULE_AVCDEC);
    shutdownVitaSystemServices();

    sceKernelExitProcess(0);
    return 0;
}
