#include "ui/screens.hpp"
#include "common/logger.hpp"
#include "common/version.hpp"
#include "system/i18n.hpp"

#include <iterator>
#include <curl/curl.h>
#include <json.hpp>
#include <psp2/appmgr.h>
#include <psp2/common_dialog.h>
#include <psp2/ime_dialog.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/rtc.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ps5 {

namespace {

constexpr size_t kMaxCatalogViewItems = 300;

struct EmulatorFilter {
    const char* label;
    const char* system;
    const char* emulator;
    uint32_t color;
    uint32_t accent;
};

constexpr EmulatorFilter kEmulatorFilters[] = {
    {"Emus", "", "", 0x005bb5, 0x38bdf8},
    {"ROMs", "all", "", 0x6d28d9, 0xc4b5fd},
    {"GBA", "GBA", "mGBA", 0x4338ca, 0xa5b4fc},
    {"SNES", "SNES", "Snes9x", 0x991b61, 0xf9a8d4},
    {"NES", "NES", "RetroArch", 0x9f1239, 0xfda4af},
    {"N64", "N64", "DaedalusX64", 0x047857, 0x6ee7b7},
    {"Mega Drive", "Mega Drive", "PicoDrive", 0x155e75, 0x67e8f9},
    {"PSP", "PSP", "Adrenaline", 0x1e40af, 0x818cf8},
    {"PS1", "PS1", "Adrenaline", 0x475569, 0xe2e8f0},
};


constexpr float kCategoryCardY = 124.0f;
constexpr float kCategoryCardHeight = 58.0f;
constexpr float kCategoryHeaderBottom = 196.0f;
constexpr float kCategoryGridTop = 216.0f;

constexpr float kTopBarH = 78.0f;
constexpr float kBottomBarH = 44.0f;
constexpr float kBottomSafeMargin = 16.0f;
constexpr float kContentSafeBottom = SCREEN_H - kBottomBarH - kBottomSafeMargin; // 484px

constexpr float kTileSize = 164.0f;
constexpr float kTileGap = 20.0f;
constexpr float kTileRadius = 11.0f;
constexpr float kSidePad = 24.0f;
constexpr float kGridSidePad = 30.0f; // 5*164 + 4*20 + 2*30 = 960px exact fit!
constexpr float kDrawerW = 404.0f;

// 16:9 panoramic "Must See" strip metrics (+20% scaled)
constexpr float kWideCardW = 224.0f;
constexpr float kWideCardH = 126.0f;
constexpr float kWideCardGap = 16.0f;

// Bento mosaic group metrics (1 large 2x2 square + 2 stacked right cards)
constexpr float kBentoLarge = 244.0f;
constexpr float kBentoSmallW = 224.0f;
constexpr float kBentoSmallH = 116.0f;
constexpr float kBentoInnerGap = 12.0f;
constexpr float kBentoGroupGap = 22.0f;
constexpr float kBentoGroupStride = kBentoLarge + kBentoInnerGap + kBentoSmallW + kBentoGroupGap;

constexpr float kHubSlideDuration = 4.0f;
constexpr float kHubCrossfadeDuration = 0.8f;

struct CategoryCardSpec {
    const char* key;
    const char* labelEs;
    const char* labelEn;
    uint32_t c1;
    uint32_t c2;
    uint32_t accent;
};

static const CategoryCardSpec kPlatformCards[4] = {
    {"psvita", "PS Vita", "PS Vita", 0x005bb5, 0x091428, 0x38bdf8},
    {"psp",    "PSP",     "PSP",     0x1e40af, 0x0a1026, 0x818cf8},
    {"ps1",    "PS1",     "PS1",     0x475569, 0x111827, 0xe2e8f0},
    {"ports",  "Ports",   "Ports",   0x0369a1, 0x08192a, 0x22d3ee}
};

static const CategoryCardSpec kGenreCards[] = {
    {"action",     "Acción",      "Action",     0x991b1b, 0x180a10, 0xf87171},
    {"racing",     "Conducción",  "Racing",     0xb45309, 0x1a1108, 0xfbbf24},
    {"rpg",        "RPG",         "RPG",        0x6d28d9, 0x130c26, 0xc4b5fd},
    {"platformer", "Plataformas", "Platformer", 0x047857, 0x071d18, 0x34d399},
    {"indie",      "Indie",       "Indie",      0x0f766e, 0x071d20, 0x5eead4},
    {"adventure",  "Aventura",    "Adventure",  0x1d4ed8, 0x0a1428, 0x93c5fd},
    {"sports",     "Deportes",    "Sports",     0x15803d, 0x0a1a0e, 0x86efac},
    {"puzzle",     "Puzles",      "Puzzle",     0xbe185d, 0x1b0a15, 0xf9a8d4},
    {"fighting",   "Lucha",       "Fighting",   0xc2410c, 0x1d1009, 0xfdba74},
    {"strategy",   "Estrategia",  "Strategy",   0x4338ca, 0x100b23, 0xa5b4fc},
    {"simulation", "Simulación",  "Simulation", 0x0369a1, 0x08192a, 0x7dd3fc},
    {"shooter",    "Disparos",    "Shooter",    0xb91c1c, 0x1a0a0a, 0xfca5a5},
    {"arcade",     "Arcade",      "Arcade",     0xa21caf, 0x1b0b20, 0xf0abfc},
    {"horror",     "Terror",      "Horror",     0x475569, 0x10141b, 0xcbd5e1},
    {"rhythm",     "Ritmo",       "Rhythm",     0x0e7490, 0x081b22, 0x67e8f9},
    {"survival",   "Supervivencia", "Survival", 0x4d7c0f, 0x111b09, 0xbef264}
};

constexpr float kExplorePlatformHeaderY = kTopBarH + 10.0f;
constexpr float kExplorePlatformCardY = kExplorePlatformHeaderY + 26.0f;
constexpr float kExplorePlatformCardHeight = 58.0f;
constexpr float kExploreGenreHeaderY = kExplorePlatformCardY + kExplorePlatformCardHeight + 12.0f;
constexpr float kExploreGenreCardY = kExploreGenreHeaderY + 24.0f;
constexpr float kGenreCardHeight = 58.0f;
constexpr float kGenreCardWidth = 160.0f;
constexpr float kGenreCardGap = 12.0f;
constexpr float kGenreCardStride = kGenreCardWidth + kGenreCardGap;
constexpr float kGenreViewportWidth = SCREEN_W - 2.0f * kSidePad;
constexpr float kGenreMaxScroll = std::size(kGenreCards) * kGenreCardStride - kGenreCardGap - kGenreViewportWidth;
constexpr float kPortsGenreCardY = 151.0f;
constexpr float kPortsHeaderBottom = kPortsGenreCardY + kGenreCardHeight + 12.0f;
constexpr float kPortsGridTop = kPortsHeaderBottom + 16.0f;
constexpr float kExploreResultsHeaderY = kExploreGenreCardY + kGenreCardHeight + 16.0f;
constexpr float kExploreHeaderBottom = kExploreResultsHeaderY + 27.0f;
constexpr float kExploreGridTop = kExploreResultsHeaderY + 30.0f;

float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

float lerpf(float a, float b, float t) {
    return a + (b - a) * t;
}

float expSmoothAlpha(float dt, float speed = 14.0f) {
    return clampf(1.0f - std::exp(-speed * clampf(dt, 0.001f, 0.1f)), 0.0f, 1.0f);
}

// Exact PS5 tactile click feedback:
// 0..70ms contraction 1.0 -> 0.90, 70..150ms bounce 0.90 -> 1.03, 150..220ms settle 1.03 -> 1.0
float computeCtaPulseScale(float animTimer) {
    if (animTimer < 0.0f || animTimer >= 0.22f) return 1.0f;
    if (animTimer < 0.07f) {
        return lerpf(1.0f, 0.90f, animTimer / 0.07f);
    }
    if (animTimer < 0.15f) {
        return lerpf(0.90f, 1.03f, (animTimer - 0.07f) / 0.08f);
    }
    return lerpf(1.03f, 1.0f, (animTimer - 0.15f) / 0.07f);
}

bool hitRect(float px, float py, float x, float y, float w, float h) {
    return px >= x && px <= (x + w) && py >= y && py <= (y + h);
}

void utf8ToUtf16(const std::string& utf8, uint16_t* out, size_t maxChars) {
    size_t j = 0;
    for (size_t i = 0; i < utf8.size() && j + 1 < maxChars; ) {
        unsigned char c = static_cast<unsigned char>(utf8[i]);
        uint32_t cp = 0;
        if (c < 0x80) { cp = c; ++i; }
        else if ((c & 0xE0) == 0xC0 && i + 1 < utf8.size()) {
            cp = ((c & 0x1F) << 6) | (static_cast<unsigned char>(utf8[i + 1]) & 0x3F);
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < utf8.size()) {
            cp = ((c & 0x0F) << 12) | ((static_cast<unsigned char>(utf8[i + 1]) & 0x3F) << 6) |
                 (static_cast<unsigned char>(utf8[i + 2]) & 0x3F);
            i += 3;
        } else { ++i; continue; }
        out[j++] = static_cast<uint16_t>(cp <= 0xFFFF ? cp : '?');
    }
    out[j] = 0;
}

std::string utf16ToUtf8(const uint16_t* in) {
    std::string out;
    if (!in) return out;
    for (size_t i = 0; in[i] != 0; ++i) {
        uint32_t cp = in[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && in[i + 1] >= 0xDC00 && in[i + 1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (in[++i] - 0xDC00);
        } else if (cp >= 0xD800 && cp <= 0xDFFF) {
            cp = 0xFFFD;
        }
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

const char* tabLabel(int idx) {
    switch (idx) {
        case 0: return I18n::tr("Últimos", "Latest");
        case 1: return I18n::tr("Colecciones", "Collections");
        case 2: return "Ports";
        case 3: return I18n::tr("Emuladores", "Emulators");
        case 4: return I18n::tr("Utilidades", "Utilities");
        case 5: return I18n::tr("Explorar", "Browse");
    }
    return "";
}

} // namespace

PS5StoreUI::PS5StoreUI(PS5Renderer& renderer,
                       CatalogManager& catalogs,
                       TextureCache& textures,
                       BgdlManager& bgdl,
                       AudioBgm& bgm,
                       SelfUpdater& updater)
    : renderer_(renderer), catalogs_(catalogs), textures_(textures), bgdl_(bgdl), bgm_(bgm), updater_(updater) {}

void PS5StoreUI::shutdownWorkers() {
    if (reportThreadId_ >= 0) {
        sceKernelWaitThreadEnd(reportThreadId_, nullptr, nullptr);
        sceKernelDeleteThread(reportThreadId_);
        reportThreadId_ = -1;
    }
    videoTrailer_.shutdown();
    reviews_.shutdown();
    trailers_.shutdown();
    storage_.shutdown();
}

void PS5StoreUI::init() {
    touchCtrl_.init();
    trailers_.init();
    reviews_.init();
    refreshActiveConfigPlugins();
    refreshRowsFromCatalog();
    updateSystemInfo(10.0f);

    pluginReport_ = PluginInstaller::auditSystem();
    if (pluginReport_.needsInstallOrUpdate) {
        pluginModalOpen_ = true;
        pluginInstallDone_ = false;
        pluginModalBtnFocus_ = 0;
    }

    // Automatically sync bundled psvitahub_daemon.suprx if newer & detect whether a 1-time reboot is pending
    RebootTracker::clearStaleOnBoot();
    RebootTracker::syncBundledDaemonIfNewer();
    rebootStatus_ = RebootTracker::evaluate();
    if (rebootStatus_.rebootRequired && !pluginModalOpen_) {
        rebootModalOpen_ = true;
        rebootModalFocus_ = 0;
    }

    // First-run Legal Disclaimer acceptance check (ux0:data/PSVitaHub/legal_accepted.flag)
    {
        SceIoStat st{};
        if (sceIoGetstat("ux0:data/PSVitaHub/legal_accepted.flag", &st) < 0) {
            legalModalOpen_ = true;
            legalFirstRunMode_ = true;
        }
    }
}

void PS5StoreUI::refreshActiveConfigPlugins() {
    activeConfigPlugins_ = PluginInstaller::getActiveConfigPlugins();
    if (hubOpen_) refreshHubPluginRequirement();
}

int PS5StoreUI::preloadInitialCovers(int maxCount, int& outTotal) {
    if (catalogs_.status().syncGeneration != lastSyncGen_) {
        lastSyncGen_ = catalogs_.status().syncGeneration;
        refreshRowsFromCatalog();
        rebuildGridForActiveTab();
    } else if (row1Bento_.empty() && row2Vita_.empty()) {
        refreshRowsFromCatalog();
        rebuildGridForActiveTab();
    }

    int total = 0;
    int ready = 0;
    auto checkVec = [&](const std::vector<CatalogEntry>& vec) {
        for (const auto& e : vec) {
            if (total >= maxCount) break;
            if (e.coverUrl.empty()) continue;
            ++total;
            if (textures_.requestTexture(e.coverCacheKey(), e.coverUrl, true) != 0) {
                ++ready;
            }
        }
    };
    checkVec(row1Bento_);
    if (total < maxCount) checkVec(row2Vita_);
    if (total < maxCount) checkVec(row3Ports_);
    outTotal = total;
    return ready;
}

void PS5StoreUI::tryStartDownload(const CatalogEntry& entry, DownloadMode mode, bool inHub) {
    DownloadTaskInfo current;
    if (bgdl_.findTaskForGame(entry.id, current) &&
        current.state != TaskState::Completed && current.state != TaskState::Failed) return;

    std::string message;
    if (bgdl_.enqueueDownloadAsync(entry, mode, message)) {
        triggerDownloadCtaAnimation(entry.id, inHub);
    } else {
        showToast(I18n::tr("Descarga", "Download"), message);
    }
}

void PS5StoreUI::installMissingRequiredPluginsForHub() {
    if (hubEntry_.requiredPlugins.empty()) return;
    int queuedCount = 0;
    std::string firstPluginName;
    for (const auto& req : hubEntry_.requiredPlugins) {
        if (PluginInstaller::isPluginActiveInSet(activeConfigPlugins_, req)) continue;
        CatalogEntry plugEntry;
        if (!catalogs_.findPluginByFilename(req, plugEntry)) continue;
        std::string immMsg;
        if (bgdl_.enqueueDownloadAsync(plugEntry, DownloadMode::FullPackage, immMsg)) {
            if (firstPluginName.empty()) firstPluginName = req;
            ++queuedCount;
        }
    }
    if (queuedCount > 0) {
        showToast(I18n::tr("Plugin requerido", "Required plugin"),
                  firstPluginName + I18n::tr(" instalándose en ur0:tai/ — Reinicia tras completar",
                                             " installing to ur0:tai/ — Reboot after completion"));
    } else {
        showToast(I18n::tr("Plugin requerido", "Required plugin"),
                  I18n::tr("Ya en cola o instalado", "Already queued or installed"));
    }
}

const char* PS5StoreUI::sortModeLabel() const {
    switch (sortMode_) {
        case SortMode::Latest:         return I18n::tr("Recientes", "Latest");
        case SortMode::AlphaAZ:        return "A-Z";
        case SortMode::SizeDesc:       return I18n::tr("Mayor tamaño", "Largest");
        case SortMode::SizeAsc:        return I18n::tr("Menor tamaño", "Smallest");
        case SortMode::InstalledFirst: return I18n::tr("Instalados", "Installed");
    }
    return I18n::tr("Recientes", "Latest");
}

CatalogPage PS5StoreUI::catalogPageQuery(size_t offset) const {
    CatalogPage page;
    page.offset = offset;
    const auto alpha = [](const CatalogEntry& a, const CatalogEntry& b) {
        return std::lexicographical_compare(a.title.begin(), a.title.end(), b.title.begin(), b.title.end(),
            [](unsigned char x, unsigned char y) { return std::tolower(x) < std::tolower(y); });
    };
    switch (sortMode_) {
        case SortMode::Latest:
            page.less = [](const CatalogEntry& a, const CatalogEntry& b) { return a.versionDate > b.versionDate; };
            break;
        case SortMode::AlphaAZ:
            page.less = alpha;
            break;
        case SortMode::SizeDesc:
            page.less = [](const CatalogEntry& a, const CatalogEntry& b) {
                return a.sizeBytes + a.dataFilesSizeBytes > b.sizeBytes + b.dataFilesSizeBytes;
            };
            break;
        case SortMode::SizeAsc:
            page.less = [](const CatalogEntry& a, const CatalogEntry& b) {
                const uint64_t sa = a.sizeBytes + a.dataFilesSizeBytes;
                const uint64_t sb = b.sizeBytes + b.dataFilesSizeBytes;
                return sa != 0 && (sb == 0 || sa < sb);
            };
            break;
        case SortMode::InstalledFirst:
            page.less = [this, alpha, ranks = std::unordered_map<const CatalogEntry*, int>{}]
                        (const CatalogEntry& a, const CatalogEntry& b) mutable {
                const auto rank = [&](const CatalogEntry& entry) {
                    const auto found = ranks.find(&entry);
                    if (found != ranks.end()) return found->second;
                    int value = 2;
                    if (bgdl_.isTitleInstalledCached(entry)) {
                        std::string version;
                        value = bgdl_.hasUpdateAvailableCached(entry, version) ? 0 : 1;
                    }
                    return ranks.emplace(&entry, value).first->second;
                };
                const int ra = rank(a);
                const int rb = rank(b);
                return ra == rb ? alpha(a, b) : ra < rb;
            };
            break;
    }
    return page;
}

void PS5StoreUI::rebuildSearchResults(bool keepPage) {
    if (!keepPage) searchPageOffset_ = 0;
    searchResults_.clear();
    auto page = catalogPageQuery(searchPageOffset_);
    searchResults_ = catalogs_.search(searchQuery_, kMaxCatalogViewItems, &page);
    searchTotal_ = page.total;
    if (searchPageOffset_ != 0 && searchPageOffset_ >= searchTotal_) {
        rebuildSearchResults();
        return;
    }
    searchFocusIdx_ = 0;
    searchScrollY_ = 0.0f;
}

bool PS5StoreUI::changeCatalogPage(bool search, bool forward) {
    size_t& offset = search ? searchPageOffset_ : gridPageOffset_;
    const size_t total = search ? searchTotal_ : gridTotal_;
    if (forward) {
        if (offset + kMaxCatalogViewItems >= total) return false;
        offset += kMaxCatalogViewItems;
    } else {
        if (offset == 0) return false;
        offset -= kMaxCatalogViewItems;
    }
    touchScrollControl_ = false;
    touchCtrl_.cancelInertia();
    if (search) {
        searchSortFocused_ = false;
        rebuildSearchResults(true);
    } else {
        gridToolbarFocused_ = false;
        gridFocusIdx_ = 0;
        gridScrollY_ = 0.0f;
        rebuildGridForActiveTab(true);
    }
    return true;
}

void PS5StoreUI::cycleSortMode() {
    const int next = (static_cast<int>(sortMode_) + 1) % 5;
    sortMode_ = static_cast<SortMode>(next);
    if (searchOpen_) {
        rebuildSearchResults();
        syncInstalledFlags();

        searchFocusIdx_ = 0;
        searchScrollY_ = 0.0f;
    } else if (activeTab_ >= static_cast<int>(TopTab::Ports)) {
        gridFocusIdx_ = 0;
        gridScrollY_ = 0.0f;
        rebuildGridForActiveTab();
    }
    showToast(I18n::tr("Ordenación", "Sorting"),
              std::string(I18n::tr("Ordenado por: ", "Sorted by: ")) + sortModeLabel());
}

void PS5StoreUI::syncInstalledFlags() {
    auto tagEntry = [&](CatalogEntry& e) {
        e.isInstalled = bgdl_.isTitleInstalledCached(e);
        e.hasUpdate = false;
        e.installedVersion.clear();
        if (e.isInstalled) {
            e.hasUpdate = bgdl_.hasUpdateAvailableCached(e, e.installedVersion);
        }
    };
    auto tagVec = [&](std::vector<CatalogEntry>& vec) {
        for (auto& e : vec) tagEntry(e);
    };
    tagVec(row0MustSee_);
    tagVec(row1Bento_);
    tagVec(row2Vita_);
    tagVec(row3Ports_);
    tagVec(row4Utilities_);
    tagVec(row5Classics_);
    tagVec(gridItems_);
    tagVec(searchResults_);
    tagVec(favoriteItems_);
    if (hubOpen_) {
        tagEntry(hubEntry_);
    }
}

void PS5StoreUI::triggerDownloadCtaAnimation(const std::string& gameId, bool inHub) {
    ctaAnimTimer_ = 0.0f;
    ctaConfirmTimer_ = 1.45f;
    ctaAnimGameId_ = gameId;
    ctaAnimInHub_ = inHub;
}

void PS5StoreUI::openSyncMenu() {
    topOptionsOpen_ = false;
    syncMenuOpen_ = !syncMenuOpen_;
    syncMenuIdx_ = 0;
}

void PS5StoreUI::applySyncMenuOption(int idx) {
    syncMenuOpen_ = false;
    if (idx == 0) {
        triggerManualSync(false);
    } else {
        triggerManualSync(true);
    }
}

void PS5StoreUI::triggerManualSync(bool forceCovers) {
    syncDoneFlashTimer_ = 0.0f;
    pendingForceCoverRefresh_ = forceCovers;
    if (forceCovers) {
        // Immediately invalidate local index & launch full cover refresh while checking catalogs
        coverToastShownForBatch_ = false;
        textures_.seedBackgroundCatalogPrefetch(catalogs_.getAllCoverPairs(), true);
        showToast(I18n::tr("Portadas", "Covers"),
                  I18n::tr("Actualizando todas las portadas en segundo plano...",
                           "Refreshing all covers in background..."));
    }
    catalogs_.startAsyncSync(true);
}

void PS5StoreUI::refreshRowsFromCatalog() {
    row0MustSee_ = catalogs_.getRowMustSee(14);
    row2Vita_ = catalogs_.getRowVitaFeatured(60);
    row3Ports_ = catalogs_.getRowPortsAndHomebrew(80);
    row5Classics_ = catalogs_.getRowClassicsPspPs1(60);

    // Combine Utilities + Curated Plugins for Home Row 4
    row4Utilities_.clear();
    auto plugs = catalogs_.getRowPlugins(20);
    auto utils = catalogs_.getRowUtilities(60);
    row4Utilities_.insert(row4Utilities_.end(), plugs.begin(), plugs.end());
    row4Utilities_.insert(row4Utilities_.end(), utils.begin(), utils.end());

    // Build curated asymmetric Bento Mosaic (interleaving Vita + Ports + Plugins, multiples of 3)
    row1Bento_.clear();
    row1Bento_.reserve(18);
    auto pushUnique = [&](const CatalogEntry& e) {
        for (const auto& ex : row1Bento_) {
            if (ex.id == e.id) return;
        }
        row1Bento_.push_back(e);
    };
    for (size_t i = 0; i < 6; ++i) {
        if (i < row3Ports_.size()) pushUnique(row3Ports_[i]);
        if (i < row2Vita_.size()) pushUnique(row2Vita_[i]);
        if (i < plugs.size()) pushUnique(plugs[i]);
    }

    rebuildGridForActiveTab(true);
    if (searchOpen_) {
        rebuildSearchResults(true);
    }
    if (favoritesOpen_) {
        favoriteItems_ = catalogs_.getFavoritesList(120);
    }
    syncInstalledFlags();
    if (searchOpen_) {

    }

    const auto& curRow = getRowVector(focusedRow_);
    if (!curRow.empty() && focusedCol_ >= static_cast<int>(curRow.size())) {
        focusedCol_ = static_cast<int>(curRow.size()) - 1;
    }
}

bool PS5StoreUI::isPortsTab() const {
    return activeTab_ == static_cast<int>(TopTab::Ports);
}

void PS5StoreUI::applyGridFilter(int index) {
    if (isPortsTab()) {
        if (index >= kPortsChipCount) {
            const int genre = index - kPortsChipCount;
            portsGenreIdx_ = portsGenreIdx_ == genre ? -1 : genre;
            portsGenreFocusIdx_ = genre;
            portsSubFilter_ = 0;
        } else {
            portsSubFilter_ = index;
            portsGenreIdx_ = -1;
        }
    } else if (activeTab_ == static_cast<int>(TopTab::Emulators)) {
        emuSubFilter_ = index;
    } else {
        utilitiesSubFilter_ = index;
    }
    gridFocusIdx_ = 0;
    gridScrollY_ = 0.0f;
    rebuildGridForActiveTab();
    syncInstalledFlags();
}

void PS5StoreUI::rebuildGridForActiveTab(bool keepPage) {
    if (!keepPage) gridPageOffset_ = 0;
    gridTotal_ = 0;
    if (activeTab_ < static_cast<int>(TopTab::Ports)) {
        std::vector<CatalogEntry>().swap(gridItems_);
        return;
    }
    gridItems_.clear();
    auto page = catalogPageQuery(gridPageOffset_);
    page.sourceName = activeSourceFilter_;
    if (activeTab_ == static_cast<int>(TopTab::Ports)) {
        if (portsGenreIdx_ >= 0) {
            gridItems_ = catalogs_.getExploreFiltered("ports", kGenreCards[portsGenreIdx_].key,
                                                      kMaxCatalogViewItems, &page);
        } else if (portsSubFilter_ == 0) {
            gridItems_ = catalogs_.getRowPortsAndHomebrew(kMaxCatalogViewItems, &page);
        } else {
            gridItems_ = catalogs_.getByCategoryCard(portsSubFilter_ == 1 ? "ports" : "homebrew",
                                                   kMaxCatalogViewItems, &page);
        }
    } else if (activeTab_ == static_cast<int>(TopTab::Emulators)) {
        if (emuSubFilter_ == 0) {
            gridItems_ = catalogs_.getRowEmulators(kMaxCatalogViewItems, &page);
        } else {
            const auto& filter = kEmulatorFilters[emuSubFilter_];
            gridItems_ = catalogs_.getGamesForEmulator(filter.system, kMaxCatalogViewItems, &page);
        }
    } else if (activeTab_ == static_cast<int>(TopTab::Utilities)) {
        if (utilitiesSubFilter_ >= 3) {
            refreshTaihenManagerData();
            return;
        }
        if (utilitiesSubFilter_ == 0) gridItems_ = catalogs_.getFiltered(7, kMaxCatalogViewItems, &page);
        else if (utilitiesSubFilter_ == 1) gridItems_ = catalogs_.getRowUtilities(kMaxCatalogViewItems, &page);
        else gridItems_ = catalogs_.getRowPlugins(kMaxCatalogViewItems, &page);
    } else if (activeTab_ == static_cast<int>(TopTab::Explore)) {
        const std::string platKey = (explorePlatformIdx_ >= 0 && explorePlatformIdx_ < kPlatformCardCount)
            ? kPlatformCards[explorePlatformIdx_].key : "";
        const std::string genreKey = (exploreGenreIdx_ >= 0 && exploreGenreIdx_ < kGenreCardCount)
            ? kGenreCards[exploreGenreIdx_].key : "";
        gridItems_ = catalogs_.getExploreFiltered(platKey, genreKey, kMaxCatalogViewItems, &page);
    }
    gridTotal_ = page.total;
    if (gridPageOffset_ != 0 && gridPageOffset_ >= gridTotal_) {
        rebuildGridForActiveTab();
        return;
    }
    for (auto& e : gridItems_) {
        e.isInstalled = bgdl_.isTitleInstalledCached(e);
        e.hasUpdate = false;
        e.installedVersion.clear();
        if (e.isInstalled) {
            e.hasUpdate = bgdl_.hasUpdateAvailableCached(e, e.installedVersion);
        }
    }
    if (gridFocusIdx_ >= static_cast<int>(gridItems_.size())) {
        gridFocusIdx_ = std::max(0, static_cast<int>(gridItems_.size()) - 1);
    }
}

const std::vector<CatalogEntry>& PS5StoreUI::getRowVector(int rowIdx) const {
    switch (rowIdx) {
        case 0: return row0MustSee_;
        case 1: return row1Bento_;
        case 2: return row2Vita_;
        case 3: return row3Ports_;
        case 4: return row4Utilities_;
        case 5: return row5Classics_;
        default: return row0MustSee_;
    }
}

const CatalogEntry* PS5StoreUI::getFocusedBrowseEntry() const {
    const auto& r = getRowVector(focusedRow_);
    if (r.empty()) return nullptr;
    const int idx = std::max(0, std::min(focusedCol_, static_cast<int>(r.size()) - 1));
    return &r[static_cast<size_t>(idx)];
}

void PS5StoreUI::updateSystemInfo(float dt) {
    // 100% non-blocking: zero sceIoDevctl / zero SD2Vita directory scans on the 60 FPS UI thread!
    sysPollAccum_ += dt;
    if (sysPollAccum_ >= 1.5f) {
        sysPollAccum_ = 0.0f;
        SceDateTime time{};
        if (sceRtcGetCurrentClockLocalTime(&time) >= 0) {
            char clk[16];
            sceClibSnprintf(clk, sizeof(clk), "%02u:%02u",
                            static_cast<unsigned>(time.hour),
                            static_cast<unsigned>(time.minute));
            clockText_ = clk;
        }
        const uint64_t freeB = bgdl_.getCachedUx0FreeBytes();
        ux0FreeText_ = (freeB > 0) ? CatalogManager::formatBytes(freeB) : "ux0:";
    }
}

void PS5StoreUI::openNativeImeKeyboard(ImeMode mode) {
    if (imeActive_) return;
    imeMode_ = mode;

    SceImeDialogParam param;
    sceImeDialogParamInit(&param);
    if (mode == ImeMode::ReviewComment) {
        utf8ToUtf16(I18n::tr("Escribir comentario (max 280)", "Write comment (max 280)"), imeTitleBuf_, 64);
        utf8ToUtf16(reviewDraftComment_, imeInputBuf_, 285);
        param.type = SCE_IME_TYPE_DEFAULT;
        param.maxTextLength = 280;
    } else if (mode == ImeMode::ReportSteps) {
        utf8ToUtf16(I18n::tr("¿Qué hiciste antes del fallo?", "What did you do before the error?"), imeTitleBuf_, 64);
        utf8ToUtf16(reportSteps_, imeInputBuf_, 285);
        param.type = SCE_IME_TYPE_DEFAULT;
        param.maxTextLength = 280;
    } else if (mode == ImeMode::Nickname) {
        utf8ToUtf16(I18n::tr("Tu apodo en PS Vita Hub", "Your PS Vita Hub nickname"), imeTitleBuf_, 64);
        utf8ToUtf16(reviews_.getNickname(), imeInputBuf_, 32);
        param.type = SCE_IME_TYPE_BASIC_LATIN;
        param.maxTextLength = 24;
    } else {
        utf8ToUtf16(I18n::tr("Buscar en PS Vita Hub", "Search PS Vita Hub"), imeTitleBuf_, 64);
        utf8ToUtf16(searchQuery_, imeInputBuf_, 128);
        param.type = SCE_IME_TYPE_BASIC_LATIN;
        param.maxTextLength = 64;
    }

    param.supportedLanguages = 0;
    param.languagesForced = SCE_FALSE;
    param.option = 0;
    param.title = imeTitleBuf_;
    param.initialText = imeInputBuf_;
    param.inputTextBuffer = imeInputBuf_;

    int imeRes = sceImeDialogInit(&param);
    if (imeRes >= 0) {
        imeActive_ = true;
    } else {
        char ebuf[64];
        sceClibSnprintf(ebuf, sizeof(ebuf), "sceImeDialogInit=0x%08X", static_cast<unsigned>(imeRes));
        showToast(I18n::tr("Teclado IME", "IME Keyboard"), ebuf);
    }
}

void PS5StoreUI::updateImeDialog() {
    if (!imeActive_) return;
    SceCommonDialogStatus st = sceImeDialogGetStatus();
    if (st == SCE_COMMON_DIALOG_STATUS_FINISHED) {
        SceImeDialogResult res{};
        const int result = sceImeDialogGetResult(&res);
        sceImeDialogTerm();
        imeActive_ = false;
        if (result >= 0 && res.button == SCE_IME_DIALOG_BUTTON_ENTER) {
            std::string entered = utf16ToUtf8(imeInputBuf_);
            if (imeMode_ == ImeMode::ReviewComment) {
                reviewDraftComment_ = entered;
            } else if (imeMode_ == ImeMode::ReportSteps) {
                reportSteps_ = entered;
            } else if (imeMode_ == ImeMode::Nickname) {
                reviews_.setNickname(entered);
                showToast(I18n::tr("Apodo guardado", "Nickname saved"), reviews_.getNickname());
            } else {
                searchQuery_ = entered;
                rebuildSearchResults();
                syncInstalledFlags();

                searchFocusIdx_ = 0;
                searchScrollY_ = 0.0f;
            }
        }
    }
}

void PS5StoreUI::launchInstalledGame(const CatalogEntry& entry) {
    auto fileExistsLocal = [](const std::string& p) {
        SceIoStat st{};
        return sceIoGetstat(p.c_str(), &st) >= 0;
    };

    if (!entry.titleId.empty() && fileExistsLocal("ux0:app/" + entry.titleId + "/eboot.bin")) {
        std::string uri = "psgm:play?titleid=" + entry.titleId;
        sceAppMgrLaunchAppByUri(0xFFFFF, uri.c_str());
        return;
    }

    if (entry.platform == PlatformKind::PSP || entry.platform == PlatformKind::PS1) {
        showToast(I18n::tr("Lanzando Adrenaline...", "Launching Adrenaline..."),
                  entry.installPathLabel());
        sceAppMgrLaunchAppByUri(0xFFFFF, "psgm:play?titleid=PSPEMUCFW");
        return;
    }

    if (!entry.titleId.empty()) {
        std::string uri = "psgm:play?titleid=" + entry.titleId;
        sceAppMgrLaunchAppByUri(0xFFFFF, uri.c_str());
    } else {
        showToast(I18n::tr("No se pudo lanzar", "Cannot launch"),
                  I18n::tr("Title ID no disponible para este título.", "Title ID unavailable for this title."));
    }
}

void PS5StoreUI::launchOfficialTrailer() {
    // Always open native in-app SceAvPlayer pop-up modal (never leave PS Vita Hub to external browser)
    hubTrailerFullscreen_ = true;
    hubSectionIdx_ = 1;
    hubMediaFocusIdx_ = 0;
    videoTrailer_.setAudioEnabled(true);
    videoTrailer_.setPaused(false);
    VideoTrailerState st = videoTrailer_.state();
    if (!hubVideoStartedForId_ || st == VideoTrailerState::Idle || st == VideoTrailerState::Unavailable) {
        hubVideoStartedForId_ = true;
        videoTrailer_.startForGame(hubEntry_.id, hubEntry_.title, hubEntry_.platformTag(), hubTrailerVideoId_);
    }
}

void PS5StoreUI::openReviewsModal() {
    reviewsModalOpen_ = true;
    reviews_.fetchReviewsAsync(hubEntry_.id, reviewsLangFilter_);
}

void PS5StoreUI::refreshHubPluginRequirement() {
    hubHasMissingInstallablePlugin_ = false;
    hubFirstMissingPlugin_.clear();
    for (const auto& req : hubEntry_.requiredPlugins) {
        if (!PluginInstaller::isPluginActiveInSet(activeConfigPlugins_, req)) {
            CatalogEntry tmpPlug;
            if (catalogs_.findPluginByFilename(req, tmpPlug)) {
                hubHasMissingInstallablePlugin_ = true;
                hubFirstMissingPlugin_ = req;
                break;
            }
        }
    }

}

void PS5StoreUI::refreshTaihenManagerData() {
    configuredPlugins_ = PluginInstaller::listConfiguredPlugins();
    configBackups_ = PluginInstaller::listConfigBackups();
    taihenFocusIdx_ = 0;
    taihenScrollY_ = 0.0f;
}

void PS5StoreUI::showToast(const std::string& title, const std::string& body) {
    toastTitle_ = title;
    toastBody_ = body;
    toastTimer_ = 3.0f;
}

void PS5StoreUI::selectTopTab(int idx) {
    topOptionsOpen_ = false;
    touchScrollControl_ = false;
    touchCtrl_.cancelInertia();
    touchDragHomeRow_ = -1;
    activeTab_ = (idx + kTopTabCount) % kTopTabCount;
    if (activeTab_ < static_cast<int>(TopTab::Ports)) {
        std::vector<CatalogEntry>().swap(gridItems_);
    }
    if (activeTab_ == static_cast<int>(TopTab::Latest)) {
        focusedRow_ = 0;
        focusedCol_ = 0;
    } else if (activeTab_ == static_cast<int>(TopTab::Collections)) {
        focusedRow_ = 1;
        focusedCol_ = 0;
    } else {
        gridToolbarFocused_ = false;
        gridToolbarIdx_ = 0;
        if (activeTab_ == static_cast<int>(TopTab::Emulators)) {
            gridToolbarFocused_ = true;
            gridToolbarIdx_ = emuSubFilter_;
        }
        exploreFocusZone_ = (activeTab_ == static_cast<int>(TopTab::Explore)) ? 0 : 3;
        gridFocusIdx_ = 0;
        gridScrollY_ = 0.0f;
        rebuildGridForActiveTab();
        syncInstalledFlags();
    }
}

void PS5StoreUI::openGameHub(const CatalogEntry& entry) {
    topOptionsOpen_ = false;
    touchScrollControl_ = false;
    touchCtrl_.cancelInertia();
    touchDragHomeRow_ = -1;
    hubEntry_ = entry;
    refreshHubPluginRequirement();
    hubEntry_.isInstalled = bgdl_.isTitleInstalledCached(hubEntry_);
    hubEntry_.hasUpdate = hubEntry_.isInstalled &&
                          bgdl_.hasUpdateAvailableCached(hubEntry_, hubEntry_.installedVersion);
    hubOpen_ = true;
    hubAnim_ = 0.0f;
    hubButtonFocus_ = 0;
    hubMenuOpen_ = false;
    hubMenuIdx_ = 0;
    uninstallModalOpen_ = false;
    selectedMode_ = DownloadMode::FullPackage;

    // Limit artwork requests to the game hub while it is open.
    hubGalleryUrls_.clear();
    auto addUniqueSlide = [&](const std::string& url) {
        if (url.empty() || hubGalleryUrls_.size() >= 6) return;
        for (const auto& ex : hubGalleryUrls_) {
            if (ex == url) return;
        }
        hubGalleryUrls_.push_back(url);
    };
    for (const auto& s : hubEntry_.screenshotUrls) addUniqueSlide(s);
    addUniqueSlide(hubEntry_.backdropUrl);
    trailers_.cancelSearch();
    hubTrailerVideoId_ = trailers_.getCachedVideoId(hubEntry_.id);
    std::unordered_set<std::string> foregroundKeys{hubEntry_.coverCacheKey()};
    if (!hubTrailerVideoId_.empty()) foregroundKeys.insert("yt_" + hubTrailerVideoId_);
    for (size_t i = 0; i < hubGalleryUrls_.size(); ++i) {
        foregroundKeys.insert(hubEntry_.id + "_gal_" + std::to_string(i));
    }
    catalogs_.setGameHubOpen(true);
    textures_.setForegroundTextures(std::move(foregroundKeys));
    textures_.requestTexture(hubEntry_.coverCacheKey(), hubEntry_.coverUrl);
    for (size_t i = 0; i < hubGalleryUrls_.size(); ++i) {
        textures_.prefetchTexture(hubEntry_.id + "_gal_" + std::to_string(i), hubGalleryUrls_[i], false);
    }
    hubSlideIdx_ = 0;
    hubPrevSlideIdx_ = -1;
    hubSlideTimer_ = 0.0f;
    hubCrossfadeTimer_ = 0.0f;
    hubKenBurnsTime_ = 0.0f;

    // Request official YouTube trailer & global Cloudflare reviews asynchronously
    hubScrollY_ = 0.0f;
    hubTargetScrollY_ = 0.0f;
    hubSectionIdx_ = 0;
    hubMediaFocusIdx_ = 0;
    hubFullscreenMediaIdx_ = -1;
    hubLastFullscreenMediaIdx_ = -1;
    hubTrailerModalAnim_ = 0.0f;
    hubTrailerPendingStop_ = false;
    hubImgModalAnim_ = 0.0f;
    reviewsModalAnim_ = 0.0f;
    hubDescScrollY_ = 0.0f;
    reviewsLangFilter_ = "all";
    reviewsModalOpen_ = false;
    reviewDraftComment_.clear();
    reviewDraftStars_ = 5;
    hubTrailerFullscreen_ = false;
    hubVideoStartedForId_ = false;
    videoTrailer_.requestStop();
    if (hubEntry_.platform != PlatformKind::Plugin && hubEntry_.platform != PlatformKind::Rom &&
        hubTrailerVideoId_.empty()) {
        trailers_.requestTrailerAsync(hubEntry_.id, hubEntry_.title, hubEntry_.platformTag());
    }
    reviews_.fetchReviewsAsync(hubEntry_.id, "all");
}

void PS5StoreUI::advanceHubSlide(int delta) {
    const int n = static_cast<int>(hubGalleryUrls_.size());
    if (n <= 1) return;
    hubPrevSlideIdx_ = hubSlideIdx_;
    hubSlideIdx_ = (hubSlideIdx_ + delta % n + n) % n;
    hubSlideTimer_ = 0.0f;
    hubCrossfadeTimer_ = kHubCrossfadeDuration;
}

void PS5StoreUI::closeGameHub() {
    hubOpen_ = false;
    reviews_.cancelFetch();
    trailers_.cancelSearch();
    catalogs_.setGameHubOpen(false);
    textures_.setForegroundTextures({});
    hubMenuOpen_ = false;
    hubTrailerFullscreen_ = false;
    bgm_.setSuppressed(false);
    videoTrailer_.requestStop();
}

void PS5StoreUI::openContextMenu() {
    hubMenuOpen_ = !hubMenuOpen_;
    hubMenuIdx_ = 0;
}

void PS5StoreUI::applyContextMenuOption(int idx) {
    hubMenuIdx_ = idx;
    hubMenuOpen_ = false;
    if (idx == 0) {
        openReviewsModal();
    } else if (idx == 1) {
        selectedMode_ = DownloadMode::FullPackage;
        showToast(I18n::tr("Paquete completo", "Full package"),
                  I18n::tr("Juego + Data Files seleccionados", "Game + Data Files selected"));
    } else if (idx == 2) {
        selectedMode_ = DownloadMode::BaseOnly;
        showToast(I18n::tr("Solo ejecutable", "Base package only"),
                  I18n::tr("Solo VPK / PKG base seleccionado", "Base VPK / PKG only selected"));
    } else if (idx == 3) {
        if (hubEntry_.isInstalled && hubEntry_.platform != PlatformKind::Plugin) {
            uninstallModalOpen_ = true;
            uninstallModalFocus_ = 1;
        } else {
            std::string msg;
            bgdl_.regenerateZrifLicense(hubEntry_, msg);
            showToast(I18n::tr("Licencia NoNpDrm", "NoNpDrm License"), msg);
        }
    } else if (idx == 4 && hubEntry_.variants.size() > 1) {
        variantModalOpen_ = true;
        variantModalIdx_ = hubEntry_.activeVariantIdx;
    } else if ((idx == 5 && hubEntry_.variants.size() > 1) || (idx == 4 && hubEntry_.variants.size() <= 1)) {
        openReportModalForEntry(hubEntry_);
    }
}

void PS5StoreUI::openReportModalForEntry(const CatalogEntry& entry, const std::string& preDetail) {
    reportDraft_ = {};
    reportDraft_.title = entry.title.empty() ? "PS Vita Hub" : entry.title;
    reportDraft_.titleId = entry.titleId.empty() ? entry.id : entry.titleId;
    reportDraft_.source = entry.id;
    reportDraft_.errorDetail = preDetail;
    reportModalIdx_ = 0;
    reportConfirming_ = false;
    reportModalOpen_ = true;
}

static std::string publicReportCode(const std::string& detail) {
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    for (size_t i = 0; i + 6 < detail.size(); ++i) {
        if (detail.compare(i, 5, "HTTP ") == 0 && i + 8 <= detail.size() &&
            digit(detail[i + 5]) && digit(detail[i + 6]) && digit(detail[i + 7])) return detail.substr(i, 8);
        if (detail[i] != 'C' || detail[i + 1] < '1' || detail[i + 1] > '3' || detail[i + 2] != '-') continue;
        size_t end = i + 3;
        while (end < detail.size() && digit(detail[end]) && end < i + 8) ++end;
        if (end >= i + 6 && end + 1 < detail.size() && detail[end] == '-' && digit(detail[end + 1])) {
            return detail.substr(i, end + 2 - i);
        }
    }
    return {};
}

void PS5StoreUI::reviewPublicReport(const BgdlManager::DownloadFailureInfo& payload) {
    reportDraft_ = payload;
    reportSteps_.clear();
    reportCode_ = publicReportCode(payload.errorDetail);
    reportState_.clear();
    reportProgress_ = -1;
    DownloadTaskInfo task;
    if ((!payload.source.empty() && bgdl_.findTaskForGame(payload.source, task)) ||
        (!payload.titleId.empty() && bgdl_.findTaskForGame(payload.titleId, task))) {
        reportProgress_ = task.progressPct;
        switch (task.state) {
            case TaskState::Queued: reportState_ = "queued"; break;
            case TaskState::Preparing: reportState_ = "preparing"; break;
            case TaskState::DownloadingNativeBgdl:
            case TaskState::DownloadingCurl: reportState_ = "downloading"; break;
            case TaskState::ExtractingData: reportState_ = "extracting"; break;
            case TaskState::InstallingLiveArea: reportState_ = "installing"; break;
            case TaskState::Completed: reportState_ = "completed"; break;
            case TaskState::Failed: reportState_ = "failed"; break;
        }
        if (reportCode_.empty()) reportCode_ = publicReportCode(task.statusText);
    }
    reportFocus_ = 0;
    reportConfirming_ = true;
    reportModalOpen_ = true;
}

void PS5StoreUI::submitErrorReportAsync() {
    if (reportThreadId_ >= 0) return;
    struct ReportJob {
        std::string body;
        std::atomic<int>* result;
    };
    const nlohmann::json payload = {
        {"public_consent", true},
        {"app_version", APP_VERSION_STR},
        {"title", reportDraft_.title},
        {"title_id", reportDraft_.titleId},
        {"error_type", reportDraft_.errorType},
        {"steps", reportSteps_},
        {"error_code", reportCode_},
        {"download_state", reportState_},
        {"progress_pct", reportProgress_}
    };
    auto* job = new ReportJob{payload.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), &reportResult_};
    auto threadFn = +[](SceSize args, void* argp) -> int {
        if (args < sizeof(ReportJob*) || !argp) return 0;
        std::unique_ptr<ReportJob> work(*static_cast<ReportJob**>(argp));
        int result = -2;
        if (CURL* curl = curl_easy_init()) {
            const std::string endpoint = std::string(DEFAULT_REVIEWS_API_URL) + "/api/report/public";
            curl_slist* headers = curl_slist_append(nullptr, "Content-Type: application/json");
            std::string response;
            auto write = +[](char* data, size_t size, size_t count, void* out) -> size_t {
                auto& text = *static_cast<std::string*>(out);
                const size_t length = size * count;
                if (length > 4096 - text.size()) return 0;
                text.append(data, length);
                return length;
            };
            curl_easy_setopt(curl, CURLOPT_URL, endpoint.c_str());
            curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
            curl_easy_setopt(curl, CURLOPT_POST, 1L);
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, work->body.c_str());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(work->body.size()));
            curl_easy_setopt(curl, CURLOPT_CAINFO, "app0:assets/certs/roots.pem");
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
            curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 6L);
            curl_easy_setopt(curl, CURLOPT_TIMEOUT, 14L);
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
            long status = 0;
            if (curl_easy_perform(curl) == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
            curl_slist_free_all(headers);
            curl_easy_cleanup(curl);
            const auto body = nlohmann::json::parse(response, nullptr, false);
            if (body.is_object()) {
                const auto ok = body.find("ok");
                const auto issue = body.find("issue_number");
                if (status == 201 && ok != body.end() && ok->is_boolean() && ok->get<bool>() &&
                    issue != body.end() && issue->is_number_integer()) result = issue->get<int>();
                else if (status == 503) result = -3;
                else if (status == 429) result = -4;
            }
        }
        work->result->store(result > 0 ? result : std::min(result, -2));
        return 0;
    };

    reportResult_.store(-1);
    reportThreadId_ = sceKernelCreateThread("PSVH_ErrReport", threadFn, 0x10000100, 64 * 1024, 0, 0, nullptr);
    if (reportThreadId_ < 0 || sceKernelStartThread(reportThreadId_, sizeof(job), &job) < 0) {
        if (reportThreadId_ >= 0) sceKernelDeleteThread(reportThreadId_);
        reportThreadId_ = -1;
        delete job;
        showToast(I18n::tr("Reporte", "Report"), I18n::tr("No se pudo iniciar el envío", "Could not start sending"));
        return;
    }
    reportModalOpen_ = false;
    showToast(I18n::tr("Reporte", "Report"), I18n::tr("Enviando a GitHub…", "Sending to GitHub…"));
}

void PS5StoreUI::pollErrorReport() {
    if (reportThreadId_ < 0) return;
    const int result = reportResult_.load();
    if (result == -1) return;
    sceKernelWaitThreadEnd(reportThreadId_, nullptr, nullptr);
    sceKernelDeleteThread(reportThreadId_);
    reportThreadId_ = -1;
    if (result > 0) {
        showToast(I18n::tr("Incidencia publicada", "Issue published"), "PSVitaHub #" + std::to_string(result));
    } else {
        const char* message = result == -3 ? I18n::tr("Los reportes públicos aún no están configurados", "Public reports are not configured yet")
            : result == -4 ? I18n::tr("Límite de reportes alcanzado", "Report limit reached")
                           : I18n::tr("GitHub no confirmó la publicación", "GitHub did not confirm the report");
        showToast(I18n::tr("Reporte", "Report"), message);
    }
}

void PS5StoreUI::applyTopOptionsMenuItem(int idx) {
    topOptionsOpen_ = false;
    if (idx == 0) {
        bgm_.toggleMute();
        showToast(I18n::tr("Música ambiente", "Ambient music"),
                  bgm_.isMuted()
                      ? I18n::tr("Música silenciada", "Background music muted")
                      : I18n::tr("Música ambiente activada", "Ambient music enabled"));
    } else if (idx == 1) {
        I18n::toggle();
        showToast(I18n::tr("Idioma", "Language"),
                  I18n::tr("Español activado", "English enabled"));
    } else if (idx == 2) {
        openSyncMenu();
    } else if (idx == 3) {
        pluginReport_ = PluginInstaller::auditSystem();
        pluginInstallDone_ = false;
        pluginModalBtnFocus_ = 0;
        pluginModalOpen_ = true;
    } else if (idx == 4) {
        sourcesModalOpen_ = true;
        sourcesModalFocus_ = 0;
    } else if (idx == 5) {
        SelfUpdateStatus ust = updater_.status();
        if (ust.state == SelfUpdateState::UpdateAvailable) {
            if (updater_.startInstallAsync()) {
                showToast(I18n::tr("Actualización", "Update"),
                          I18n::tr("Descargando ", "Downloading ") + ust.latestVersion + "...");
            }
        } else {
            updater_.checkAsync();
            showToast("PS Vita Hub v" APP_VERSION_STR,
                      I18n::tr("Buscando actualizaciones en GitHub...", "Checking GitHub for updates..."));
        }
    } else if (idx == 6) {
        storageOpen_ = true;
        storageFocusIdx_ = 0;
        storage_.startScanAsync();
    } else if (idx == 7) {
        creditsModalOpen_ = true;
    } else if (idx == 8) {
        legalModalOpen_ = true;
        legalFirstRunMode_ = false;
    } else if (idx == 9) {
        toggleFavoritesOverlay(1);
    } else if (idx == 10) {
        openReportModalForEntry(hubOpen_ ? hubEntry_ : CatalogEntry{});
    }
}

void PS5StoreUI::openSearchOverlay(bool launchKeyboard) {
    topOptionsOpen_ = false;
    touchScrollControl_ = false;
    touchCtrl_.cancelInertia();
    favoritesOpen_ = false;
    searchOpen_ = true;
    drawerOpen_ = false;
    rebuildSearchResults();
    syncInstalledFlags();

    searchFocusIdx_ = 0;
    searchSortFocused_ = false;
    searchScrollY_ = 0.0f;
    if (launchKeyboard) {
        openNativeImeKeyboard();
    }
}

void PS5StoreUI::closeSearchOverlay() {
    searchOpen_ = false;
    std::vector<CatalogEntry>().swap(searchResults_);
}

void PS5StoreUI::toggleFavoritesOverlay(int forceState) {
    topOptionsOpen_ = false;
    if (forceState == 0) favoritesOpen_ = false;
    else if (forceState == 1) favoritesOpen_ = true;
    else favoritesOpen_ = !favoritesOpen_;

    if (favoritesOpen_) {
        touchScrollControl_ = false;
        touchCtrl_.cancelInertia();
        if (hubOpen_) closeGameHub();
        searchOpen_ = false;
        drawerOpen_ = false;
        favoriteItems_ = catalogs_.getFavoritesList(200);
        syncInstalledFlags();
        favFocusIdx_ = 0;
        favScrollY_ = 0.0f;
    }
}

void PS5StoreUI::toggleDownloadsDrawer(int forceState) {
    topOptionsOpen_ = false;
    if (forceState == 0) drawerOpen_ = false;
    else if (forceState == 1) drawerOpen_ = true;
    else drawerOpen_ = !drawerOpen_;
    if (drawerOpen_) {
        touchScrollControl_ = false;
        touchCtrl_.cancelInertia();
        bgdl_.requestImmediatePoll();
        drawerScrollY_ = 0.0f;
        drawerFocusIdx_ = 0;
    }
}

void PS5StoreUI::handleBackAction() {
    if (hubTrailerFullscreen_) {
        hubTrailerFullscreen_ = false;
        hubTrailerPendingStop_ = true;
        bgm_.setSuppressed(false);
        videoTrailer_.setAudioEnabled(false);
        hubSectionIdx_ = 1;
        hubMediaFocusIdx_ = 0;
        return;
    }
    if (syncMenuOpen_) { syncMenuOpen_ = false; return; }
    if (uninstallModalOpen_) { uninstallModalOpen_ = false; return; }
    if (pluginModalOpen_) { pluginModalOpen_ = false; return; }
    if (variantModalOpen_) { variantModalOpen_ = false; return; }
    if (storageOpen_) { storageOpen_ = false; return; }
    if (reportModalOpen_) { reportModalOpen_ = false; return; }
    if (dlErrorModalOpen_) { dlErrorModalOpen_ = false; return; }
    if (legalModalOpen_) {
        if (legalFirstRunMode_) { exitRequested_ = true; }
        else { legalModalOpen_ = false; }
        return;
    }
    if (creditsModalOpen_) { creditsModalOpen_ = false; return; }
    if (sourcesModalOpen_) { sourcesModalOpen_ = false; return; }
    if (topOptionsOpen_) { topOptionsOpen_ = false; return; }
    if (favoritesOpen_) { favoritesOpen_ = false; return; }
    if (searchOpen_) { closeSearchOverlay(); return; }
    if (drawerOpen_) { toggleDownloadsDrawer(0); return; }
    if (hubOpen_) {
        if (hubMenuOpen_) { hubMenuOpen_ = false; return; }
        closeGameHub();
        return;
    }
    if (isPortsTab() && portsGenreIdx_ >= 0) {
        gridToolbarFocused_ = true;
        gridToolbarIdx_ = kPortsChipCount + portsGenreIdx_;
        applyGridFilter(gridToolbarIdx_);
        revealGenre(portsGenreScrollX_, portsGenreFocusIdx_);
        return;
    }
    if (activeTab_ != 0) {
        selectTopTab(0);
    }
}

void PS5StoreUI::handleTouchTap(float tx, float ty) {
    // 0) First-run Plugin Setup Modal touch
    if (pluginModalOpen_) {
        if (pluginPrimaryRect_.contains(tx, ty)) {
            if (!pluginInstallDone_) {
                pluginResult_ = PluginInstaller::installMissingPlugins(pluginReport_);
                pluginInstallDone_ = pluginResult_.ok;
                if (!pluginResult_.ok) {
                    showToast(I18n::tr("Error de plugins", "Plugin error"), pluginResult_.errorMessage);
                } else {
                    pluginModalBtnFocus_ = 0;
                    pluginReport_ = PluginInstaller::auditSystem();
                }
            } else {
                PluginInstaller::requestSafeReboot();
            }
            return;
        }
        if (pluginSecondaryRect_.contains(tx, ty)) {
            pluginModalOpen_ = false;
            return;
        }
        return;
    }

    // 0b) Uninstall Confirmation Modal touch (non-blocking worker uninstall!)
    if (uninstallModalOpen_) {
        if (uninstallConfirmRect_.contains(tx, ty)) {
            uninstallModalOpen_ = false;
            std::string msg;
            bgdl_.enqueueUninstallAsync(hubEntry_, msg);
            hubEntry_.isInstalled = false;
            hubEntry_.hasUpdate = false;
            hubButtonFocus_ = 0;
            showToast(I18n::tr("Desinstalación", "Uninstall"), msg);
            return;
        }
        if (uninstallCancelRect_.contains(tx, ty)) {
            uninstallModalOpen_ = false;
            return;
        }
        return;
    }

    // 0b1) Insufficient ux0: space modal touch
    if (lowSpaceModalOpen_) {
        lowSpaceModalOpen_ = false;
        return;
    }

    // 0b1b) Reboot Required Modal touch
    if (rebootModalOpen_) {
        if (rebootNowRect_.contains(tx, ty)) {
            PluginInstaller::requestSafeReboot();
            return;
        }
        if (rebootLaterRect_.contains(tx, ty)) {
            rebootModalOpen_ = false;
            return;
        }
        return;
    }

    // Floating bottom-right Reboot Pending pill touch
    if (rebootStatus_.rebootRequired && !pluginModalOpen_ && rebootBadgeRect_.contains(tx, ty)) {
        rebootModalOpen_ = true;
        rebootModalFocus_ = 0;
        return;
    }

    // 0b2) START Sync Menu Modal touch
    if (syncMenuOpen_) {
        for (int i = 0; i < 2; ++i) {
            if (syncMenuRects_[i].contains(tx, ty)) {
                applySyncMenuOption(i);
                return;
            }
        }
        syncMenuOpen_ = false;
        return;
    }

    // 0c) Top-bar Options popover touch
    if (storageOpen_) {
        if (storageCloseRect_.contains(tx, ty)) { storageOpen_ = false; return; }
        if (storageCleanJunkRect_.contains(tx, ty)) {
            std::string sum;
            storage_.cleanJunkAndTemps(sum);
            showToast(I18n::tr("Limpieza completada", "Cleanup complete"), sum);
            storage_.startScanAsync();
            return;
        }
        if (storageClearCacheRect_.contains(tx, ty)) {
            std::string sum;
            storage_.clearCoverCache(sum);
            showToast(I18n::tr("Caché vaciada", "Cache cleared"), sum);
            storage_.startScanAsync();
            return;
        }
        StorageReport rep = storage_.snapshot();
        for (const auto& dh : storageDelHits_) {
            if (dh.rect.contains(tx, ty) && dh.idx >= 0 &&
                dh.idx < static_cast<int>(rep.largestItems.size())) {
                const auto& item = rep.largestItems[static_cast<size_t>(dh.idx)];
                std::string sum;
                if (item.isAppBubble) {
                    CatalogEntry tmp;
                    tmp.id = item.id;
                    tmp.titleId = item.id;
                    tmp.title = item.title;
                    tmp.platform = PlatformKind::PSVita;
                    bgdl_.enqueueUninstallAsync(tmp, sum);
                    showToast(I18n::tr("Desinstalando...", "Uninstalling..."), item.title);
                } else {
                    storage_.deleteItem(item, sum);
                    showToast(I18n::tr("Almacenamiento", "Storage"), sum);
                }
                storage_.startScanAsync();
                return;
            }
        }
        return;
    }

    if (reportModalOpen_) {
        static const char* const kReportTypes[5] = {
            "Error al descargar VPK",
            "Error al descargar Data Files",
            "Fallo al actualizar/instalar",
            "Tráiler no carga",
            "Otro fallo"
        };
        if (reportCloseRect_.contains(tx, ty)) { reportModalOpen_ = false; return; }
        if (reportConfirming_) {
            if (reportStepsRect_.contains(tx, ty)) openNativeImeKeyboard(ImeMode::ReportSteps);
            else if (reportSendRect_.contains(tx, ty)) submitErrorReportAsync();
            return;
        }
        for (int i = 0; i < 5; ++i) {
            if (reportOptionRects_[i].contains(tx, ty)) {
                reportDraft_.errorType = kReportTypes[i];
                reviewPublicReport(reportDraft_);
                return;
            }
        }
        return;
    }

    if (dlErrorModalOpen_) {
        if (dlErrorReportRect_.contains(tx, ty)) {
            dlErrorModalOpen_ = false;
            reviewPublicReport(dlErrorInfo_);
        } else if (dlErrorCloseRect_.contains(tx, ty)) {
            dlErrorModalOpen_ = false;
        }
        return;
    }

    if (legalModalOpen_) {
        if (legalAcceptRect_.contains(tx, ty)) {
            if (legalFirstRunMode_) {
                sceIoMkdir("ux0:data/PSVitaHub", 0777);
                SceUID fd = sceIoOpen("ux0:data/PSVitaHub/legal_accepted.flag", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
                if (fd >= 0) {
                    const char* ok = "accepted=1\n";
                    sceIoWrite(fd, ok, 11);
                    sceIoClose(fd);
                }
            }
            legalModalOpen_ = false;
            legalFirstRunMode_ = false;
        } else if (legalFirstRunMode_ && legalExitRect_.contains(tx, ty)) {
            exitRequested_ = true;
        }
        return;
    }

    if (creditsModalOpen_) {
        if (creditsCloseRect_.contains(tx, ty)) creditsModalOpen_ = false;
        return;
    }

    if (sourcesModalOpen_) {
        if (sourcesCloseRect_.contains(tx, ty)) { sourcesModalOpen_ = false; return; }
        static const char* const kSrcKeys[4] = {"", "PSVitaAlive", "VitaDB", "VitaForge"};
        static const char* const kSrcLabels[4] = {"Todas", "PSVitaAlive", "VitaDB", "VitaForge"};
        for (int i = 0; i < 4; ++i) {
            if (sourcesFilterRects_[i].contains(tx, ty)) {
                activeSourceFilter_ = kSrcKeys[i];
                sourcesModalOpen_ = false;
                if (!activeSourceFilter_.empty() && activeTab_ < static_cast<int>(TopTab::Ports)) {
                    activeTab_ = static_cast<int>(TopTab::Ports);
                }
                rebuildGridForActiveTab();
                gridFocusIdx_ = 0;
                gridScrollY_ = 0.0f;
                showToast(I18n::tr("Filtro de fuente", "Source filter"),
                          std::string(I18n::tr("Mostrando: ", "Showing: ")) + kSrcLabels[i]);
                return;
            }
        }
        if (sourcesReloadVdbRect_.contains(tx, ty)) {
            catalogs_.forceReloadVitaDb();
            showToast("VitaDB", I18n::tr("Forzando recarga de VitaDB...", "Forcing VitaDB reload..."));
            return;
        }
        return;
    }

    if (topOptionsOpen_) {
        for (int i = 0; i < kTopOptionsCount; ++i) {
            if (topOptionsItemRects_[i].contains(tx, ty)) {
                applyTopOptionsMenuItem(i);
                return;
            }
        }
        topOptionsOpen_ = false;
        return;
    }

    // 1) Downloads Drawer touch
    if (drawerOpen_) {
        const float dx = SCREEN_W - kDrawerW;
        if (tx < dx || drawerCloseRect_.contains(tx, ty)) {
            toggleDownloadsDrawer(0);
            return;
        }
        if (drawerClearHistRect_.contains(tx, ty)) {
            std::string msg;
            bgdl_.clearHistory(msg);
            showToast(I18n::tr("Historial", "History"), msg);
            return;
        }
        if (drawerCoverPauseRect_.contains(tx, ty)) {
            textures_.toggleBackgroundPrefetchPaused();
            showToast(I18n::tr("Caché de portadas", "Cover Art Cache"),
                      textures_.isBackgroundPrefetchPaused()
                          ? I18n::tr("Descarga de portadas en pausa", "Cover download paused")
                          : I18n::tr("Descarga de portadas reanudada", "Cover download resumed"));
            return;
        }
        if (drawerCoverRefreshRect_.contains(tx, ty)) {
            coverToastShownForBatch_ = false;
            textures_.seedBackgroundCatalogPrefetch(catalogs_.getAllCoverPairs(), true);
            showToast(I18n::tr("Caché de portadas", "Cover Art Cache"),
                      I18n::tr("Refrescando todas las portadas...", "Refreshing all covers..."));
            return;
        }
        for (const auto& hit : drawerActionHits_) {
            if (hit.rect.contains(tx, ty)) {
                std::string msg;
                if (hit.isCancel) {
                    if (bgdl_.cancelTask(hit.taskKey, msg)) {
                        showToast(I18n::tr("Descarga cancelada", "Download cancelled"), msg);
                    }
                } else {
                    if (bgdl_.removeHistoryEntry(hit.taskKey, msg)) {
                        showToast(I18n::tr("Historial", "History"), msg);
                    }
                }
                return;
            }
        }
        return;
    }

    // 2) Favorites Overlay touch
    if (favoritesOpen_) {
        if (favCloseRect_.contains(tx, ty)) {
            toggleFavoritesOverlay(0);
            return;
        }
        const int cols = 5;
        const float cellW = kTileSize + kTileGap;
        const float cellH = kTileSize + 24.0f;
        const float gridY0 = 96.0f - favScrollY_;
        for (size_t i = 0; i < favoriteItems_.size(); ++i) {
            int r = static_cast<int>(i) / cols;
            int c = static_cast<int>(i) % cols;
            float cx = kGridSidePad + c * cellW;
            float cy = gridY0 + r * cellH;
            if (cy + kTileSize < 84.0f || cy > SCREEN_H - kBottomBarH) continue;
            if (hitRect(tx, ty, cx, cy, kTileSize, kTileSize)) {
                toggleFavoritesOverlay(0);
                openGameHub(favoriteItems_[i]);
                return;
            }
        }
        return;
    }

    // 3) Search Overlay touch
    if (searchOpen_) {
        if (catalogPrevRect_.contains(tx, ty) && changeCatalogPage(true, false)) return;
        if (catalogNextRect_.contains(tx, ty) && changeCatalogPage(true, true)) return;
        if (hitRect(tx, ty, kSidePad, 18.0f, 760.0f, 48.0f)) {
            openNativeImeKeyboard();
            return;
        }
        if (hitRect(tx, ty, 800.0f, 18.0f, 134.0f, 48.0f)) {
            closeSearchOverlay();
            return;
        }
        if (searchSortPillRect_.contains(tx, ty)) {
            cycleSortMode();
            return;
        }
        const int cols = 5;
        const float cellW = kTileSize + kTileGap;
        const float cellH = kTileSize + 24.0f;
        const float gridY0 = 112.0f - searchScrollY_;
        for (size_t i = 0; i < searchResults_.size(); ++i) {
            int r = static_cast<int>(i) / cols;
            int c = static_cast<int>(i) % cols;
            float cx = kGridSidePad + c * cellW;
            float cy = gridY0 + r * cellH;
            if (cy + kTileSize < 96.0f || cy > SCREEN_H - kBottomBarH) continue;
            if (hitRect(tx, ty, cx, cy, kTileSize, kTileSize)) {
                CatalogEntry chosen = searchResults_[i];
                closeSearchOverlay();
                openGameHub(chosen);
                return;
            }
        }
        return;
    }

    // 4) Game Hub touch
    if (hubOpen_) {
        if (reviewsModalOpen_) {
            if (reviewCloseRect_.contains(tx, ty)) { reviewsModalOpen_ = false; return; }
            for (int s = 0; s < 5; ++s) {
                if (reviewStarRects_[s].contains(tx, ty)) {
                    reviewDraftStars_ = s + 1;
                    return;
                }
            }
            if (reviewLangToggleRect_.contains(tx, ty)) {
                const char* myLang = I18n::isSpanish() ? "es" : "en";
                reviewsLangFilter_ = reviewsLangFilter_ == myLang ? "all" : myLang;
                reviews_.fetchReviewsAsync(hubEntry_.id, reviewsLangFilter_);
                return;
            }
            if (reviewNickRect_.contains(tx, ty)) {
                openNativeImeKeyboard(ImeMode::Nickname);
                return;
            }
            if (reviewWriteRect_.contains(tx, ty)) {
                openNativeImeKeyboard(ImeMode::ReviewComment);
                return;
            }
            if (reviewSubmitRect_.contains(tx, ty)) {
                const char* myLang = I18n::isSpanish() ? "es" : "en";
                if (!reviews_.submitReviewAsync(hubEntry_.id, reviewDraftStars_, myLang, reviewDraftComment_)) return;
                showToast(I18n::tr("Enviando...", "Submitting..."),
                          I18n::tr("Publicando valoración en la comunidad", "Posting community review"));
                return;
            }
            return;
        }
        if (variantModalOpen_) {
            if (variantCloseRect_.contains(tx, ty)) { variantModalOpen_ = false; return; }
            for (size_t vi = 0; vi < variantRowRects_.size() && vi < hubEntry_.variants.size(); ++vi) {
                if (variantRowRects_[vi].contains(tx, ty)) {
                    hubEntry_.applyVariant(static_cast<int>(vi));
                    variantModalOpen_ = false;
                    showToast(I18n::tr("Versión seleccionada", "Version selected"),
                              "v" + hubEntry_.version + " (" + hubEntry_.sourceName + ")");
                    return;
                }
            }
            return;
        }
        if (hubTrailerFullscreen_) {
            const float modalW = 740.0f;
            const float modalH = 416.0f;
            const float modalX = (SCREEN_W - modalW) * 0.5f;
            const float modalY = (SCREEN_H - modalH) * 0.5f;
            UiRect modalBox{modalX, modalY, modalW, modalH};
            UiRect closeBtn{modalX + modalW - 44.0f, modalY + 6.0f, 36.0f, 32.0f};
            if (!modalBox.contains(tx, ty) || closeBtn.contains(tx, ty)) {
                hubTrailerFullscreen_ = false;
                hubTrailerPendingStop_ = true;
                bgm_.setSuppressed(false);
                videoTrailer_.setAudioEnabled(false);
                hubSectionIdx_ = 1;
                hubMediaFocusIdx_ = 0;
            } else if (videoTrailer_.hasFrame()) {
                videoTrailer_.togglePause();
            } else if (videoTrailer_.state() == VideoTrailerState::Unavailable) {
                videoTrailer_.startForGame(hubEntry_.id, hubEntry_.title, hubEntry_.platformTag(), hubTrailerVideoId_);
            }
            return;
        }
        if (hubFullscreenMediaIdx_ >= 0) {
            hubFullscreenMediaIdx_ = -1;
            return;
        }
        if (hubBackRect_.contains(tx, ty)) { closeGameHub(); return; }
        if (hubDownloadsRect_.contains(tx, ty)) { toggleDownloadsDrawer(1); return; }
        if (hubTrailerRect_.contains(tx, ty)) { launchOfficialTrailer(); return; }
        if (hubReviewsRect_.contains(tx, ty)) { openReviewsModal(); return; }
        static const char* const kLangCodes[4] = {"all", "es", "en", "fr"};
        for (int li = 0; li < 4; ++li) {
            if (hubLangFilterRects_[li].contains(tx, ty)) {
                reviewsLangFilter_ = kLangCodes[li];
                reviews_.fetchReviewsAsync(hubEntry_.id, reviewsLangFilter_);
                return;
            }
        }
        for (size_t mi = 0; mi < hubMediaCardRects_.size(); ++mi) {
            if (hubMediaCardRects_[mi].contains(tx, ty)) {
                // Position 0 is ALWAYS the Official Trailer / Search Trailer card
                if (mi == 0) {
                    launchOfficialTrailer();
                } else {
                    const int galIdx = static_cast<int>(mi - 1);
                    if (galIdx >= 0 && galIdx < static_cast<int>(hubGalleryUrls_.size())) {
                        hubFullscreenMediaIdx_ = galIdx;
                    }
                }
                return;
            }
        }
        if (hubMenuOpen_) {
            const int menuCnt = (hubEntry_.variants.size() > 1) ? 6 : 5;
            for (int i = 0; i < menuCnt; ++i) {
                if (hubMenuRects_[i].contains(tx, ty)) {
                    applyContextMenuOption(i);
                    return;
                }
            }
            hubMenuOpen_ = false;
            return;
        }
        if (hubMoreRect_.contains(tx, ty)) {
            hubButtonFocus_ = 1;
            openContextMenu();
            return;
        }
        if (hubCtaRect_.contains(tx, ty)) {
            hubButtonFocus_ = 0;
            DownloadTaskInfo dlInfo;
            const bool isDownloading = bgdl_.findTaskForGame(hubEntry_.id, dlInfo) &&
                                       dlInfo.state != TaskState::Completed &&
                                       dlInfo.state != TaskState::Failed;
            const bool canPlayNow = hubEntry_.isInstalled && !isDownloading && !hubEntry_.hasUpdate &&
                                    hubEntry_.platform != PlatformKind::Plugin &&
                                    hubEntry_.platform != PlatformKind::Rom;
            if (canPlayNow) {
                launchInstalledGame(hubEntry_);
            } else {
                tryStartDownload(hubEntry_, selectedMode_, true);
            }
            return;
        }
        if (hubHasMissingInstallablePlugin_ && hubInstallReqPluginRect_.contains(tx, ty)) {
            installMissingRequiredPluginsForHub();
            return;
        }
        if (hubUninstallRect_.contains(tx, ty)) {
            uninstallModalOpen_ = true;
            uninstallModalFocus_ = 1;
            return;
        }
        if (hubFavRect_.contains(tx, ty)) {
            hubButtonFocus_ = 2;
            catalogs_.toggleFavorite(hubEntry_.id);
            showToast(I18n::tr("Favoritos", "Favorites"),
                      catalogs_.isFavorite(hubEntry_.id)
                          ? I18n::tr("Añadido a favoritos", "Added to favorites")
                          : I18n::tr("Eliminado de favoritos", "Removed from favorites"));
            return;
        }
        if (hubCancelRect_.contains(tx, ty)) {
            std::string msg;
            if (bgdl_.cancelTask(hubEntry_.id, msg)) {
                showToast(I18n::tr("Descarga cancelada", "Download cancelled"), msg);
                hubButtonFocus_ = 0;
            }
            return;
        }
        if (hubProgRect_.contains(tx, ty)) {
            toggleDownloadsDrawer(1);
            return;
        }
        return;
    }

    // 4b) Footer bar touch ([START] Sync / [SELECT] Options)
    if (ty >= SCREEN_H - kBottomBarH) {
        if (footerSyncRect_.contains(tx, ty)) {
            openSyncMenu();
            return;
        }
        if (footerOptRect_.contains(tx, ty)) {
            topOptionsOpen_ = !topOptionsOpen_;
            topOptionsIdx_ = 0;
            return;
        }
        return;
    }

    // 4c) Floating Cover Art Toast tap -> opens Downloads Drawer immediately
    if (coverToastPhase_ == CoverToastPhase::Visible && coverToastRect_.contains(tx, ty)) {
        coverToastPhase_ = CoverToastPhase::FoldOut;
        coverToastTimer_ = 0.0f;
        toggleDownloadsDrawer(1);
        return;
    }

    // 5) Top Bar touch
    if (ty <= kTopBarH + 4.0f) {
        for (int i = 0; i < kTopTabCount; ++i) {
            if (topTabRects_[i].contains(tx, ty)) {
                selectTopTab(i);
                return;
            }
        }
        if (topSearchRect_.contains(tx, ty)) { openSearchOverlay(true); return; }
        if (topFavRect_.contains(tx, ty)) { toggleFavoritesOverlay(); return; }
        if (topDownloadsRect_.contains(tx, ty)) { toggleDownloadsDrawer(); return; }
        if (topOptionsRect_.contains(tx, ty)) {
            topOptionsOpen_ = !topOptionsOpen_;
            topOptionsIdx_ = 0;
            return;
        }
        return;
    }

    // 6) Grid Tabs touch (Ports / Utilities / Explore)
    if (activeTab_ >= static_cast<int>(TopTab::Ports)) {
        if (catalogPrevRect_.contains(tx, ty) && changeCatalogPage(false, false)) return;
        if (catalogNextRect_.contains(tx, ty) && changeCatalogPage(false, true)) return;
        if (sortPillRect_.contains(tx, ty)) {
            cycleSortMode();
            return;
        }
        const bool isExplore = (activeTab_ == static_cast<int>(TopTab::Explore));
        if (isExplore) {
            if (ty >= kTopBarH && ty <= SCREEN_H - kBottomBarH) {
                for (int i = 0; i < kPlatformCardCount; ++i) {
                    if (platformCardRects_[i].contains(tx, ty)) {
                        explorePlatformIdx_ = (explorePlatformIdx_ == i) ? -1 : i;
                        explorePlatFocusIdx_ = i;
                        exploreFocusZone_ = 0;
                        gridFocusIdx_ = 0;
                        gridScrollY_ = 0.0f;
                        rebuildGridForActiveTab();
                        syncInstalledFlags();
                        return;
                    }
                }
                for (int i = 0; i < kGenreCardCount; ++i) {
                    if (genreCardRects_[i].contains(tx, ty)) {
                        exploreGenreIdx_ = (exploreGenreIdx_ == i) ? -1 : i;
                        exploreGenreFocusIdx_ = i;
                        exploreFocusZone_ = 1;
                        gridFocusIdx_ = 0;
                        gridScrollY_ = 0.0f;
                        rebuildGridForActiveTab();
                        syncInstalledFlags();
                        return;
                    }
                }
            }
        } else {
            for (int i = 0; i < gridChipCount_; ++i) {
                if (gridChipRects_[i].contains(tx, ty)) {
                    gridToolbarIdx_ = i;
                    if (isPortsTab() && i >= kPortsChipCount) gridToolbarFocused_ = true;
                    applyGridFilter(i);
                    return;
                }
            }
            // Touch inside Utilities -> taiHEN Manager (subFilter 3) or Backups (subFilter 4)
            if (activeTab_ == static_cast<int>(TopTab::Utilities) && utilitiesSubFilter_ == 3) {
                for (const auto& rh : taihenRowHits_) {
                    if (rh.toggleRect.contains(tx, ty) && rh.idx >= 0 &&
                        rh.idx < static_cast<int>(configuredPlugins_.size())) {
                        auto r = PluginInstaller::togglePluginAtLine(configuredPlugins_[static_cast<size_t>(rh.idx)].lineIndex);
                        showToast("taiHEN", r.ok ? r.summary : r.errorMessage);
                        refreshActiveConfigPlugins();
                        refreshTaihenManagerData();
                        rebootStatus_ = RebootTracker::evaluate();
                        return;
                    }
                    if (rh.deleteRect.contains(tx, ty) && rh.idx >= 0 &&
                        rh.idx < static_cast<int>(configuredPlugins_.size())) {
                        auto r = PluginInstaller::uninstallPluginAtLine(configuredPlugins_[static_cast<size_t>(rh.idx)].lineIndex, false);
                        showToast("taiHEN", r.ok ? r.summary : r.errorMessage);
                        refreshActiveConfigPlugins();
                        refreshTaihenManagerData();
                        rebootStatus_ = RebootTracker::evaluate();
                        return;
                    }
                }
                return;
            }
            if (activeTab_ == static_cast<int>(TopTab::Utilities) && utilitiesSubFilter_ == 4) {
                if (backupCreateRect_.contains(tx, ty)) {
                    auto r = PluginInstaller::createConfigBackup();
                    showToast(I18n::tr("Copia de seguridad", "Backup"), r.ok ? r.summary : r.errorMessage);
                    refreshTaihenManagerData();
                    return;
                }
                for (const auto& rh : taihenRowHits_) {
                    if (rh.toggleRect.contains(tx, ty) && rh.idx >= 0 &&
                        rh.idx < static_cast<int>(configBackups_.size())) {
                        auto r = PluginInstaller::restoreConfigBackup(configBackups_[static_cast<size_t>(rh.idx)].fullPath);
                        showToast(I18n::tr("Restaurar backup", "Restore backup"), r.ok ? r.summary : r.errorMessage);
                        refreshActiveConfigPlugins();
                        refreshTaihenManagerData();
                        rebootStatus_ = RebootTracker::evaluate();
                        return;
                    }
                }
                return;
            }
        }

        const int cols = 5;
        const float cellW = kTileSize + kTileGap;
        const float cellH = kTileSize + 24.0f;
        const bool isEmulators = activeTab_ == static_cast<int>(TopTab::Emulators);
        const float gridTop = isExplore ? kExploreGridTop :
                (isPortsTab() ? kPortsGridTop : (isEmulators ? kCategoryGridTop : 148.0f));
        const float clipTop = isExplore ? kExploreHeaderBottom :
            (isPortsTab() ? kPortsHeaderBottom : (isEmulators ? kCategoryHeaderBottom : 128.0f));
        const float gridY0 = gridTop - gridScrollY_;
        if (ty >= clipTop && ty <= SCREEN_H - kBottomBarH) {
            for (size_t i = 0; i < gridItems_.size(); ++i) {
                int r = static_cast<int>(i) / cols;
                int c = static_cast<int>(i) % cols;
                float cx = kGridSidePad + c * cellW;
                float cy = gridY0 + r * cellH;
                if (cy + kTileSize < clipTop || cy > SCREEN_H - kBottomBarH) continue;
                if (hitRect(tx, ty, cx, cy, kTileSize, kTileSize)) {
                    gridToolbarFocused_ = false;
                    gridFocusIdx_ = static_cast<int>(i);
                    exploreFocusZone_ = 3;
                    openGameHub(gridItems_[i]);
                    return;
                }
            }
        }
        return;
    }

    // 7) Home Browse View touch
    if (heroCtaRect_.contains(tx, ty)) {
        if (const CatalogEntry* focused = getFocusedBrowseEntry()) {
            tryStartDownload(*focused, DownloadMode::FullPackage, false);
        }
        return;
    }
    if (heroMoreRect_.contains(tx, ty)) {
        if (const CatalogEntry* focused = getFocusedBrowseEntry()) {
            openGameHub(*focused);
        }
        return;
    }

    for (const auto& hit : browseCardHits_) {
        if (hit.rect.contains(tx, ty)) {
            const auto& items = getRowVector(hit.row);
            if (hit.col >= 0 && hit.col < static_cast<int>(items.size())) {
                focusedRow_ = hit.row;
                focusedCol_ = hit.col;
                openGameHub(items[static_cast<size_t>(hit.col)]);
            }
            return;
        }
    }
}

int PS5StoreUI::findHomeRowAtY(float screenY) const {
    const float contentY = screenY + browseScrollY_;
    static constexpr float kRowMinY[kHomeRowCount] = {256.0f, 448.0f, 758.0f, 988.0f, 1218.0f, 1448.0f};
    static constexpr float kRowMaxY[kHomeRowCount] = {444.0f, 754.0f, 984.0f, 1214.0f, 1444.0f, 1700.0f};
    for (int r = 0; r < kHomeRowCount; ++r) {
        if (contentY >= kRowMinY[r] && contentY <= kRowMaxY[r]) {
            return r;
        }
    }
    return -1;
}

float PS5StoreUI::computeHomeRowMaxScrollX(int row) const {
    if (row < 0 || row >= kHomeRowCount) return 0.0f;
    const auto& items = getRowVector(row);
    if (items.empty()) return 0.0f;
    const float visibleW = SCREEN_W - kSidePad * 2.0f;
    if (row == 0) {
        return std::max(0.0f, items.size() * (kWideCardW + kWideCardGap) - kWideCardGap - visibleW);
    }
    if (row == 1) {
        const int totalGroups = static_cast<int>((items.size() + 2) / 3);
        return std::max(0.0f, totalGroups * kBentoGroupStride - kBentoGroupGap - visibleW);
    }
    return std::max(0.0f, items.size() * (kTileSize + kTileGap) - kTileGap - visibleW);
}

void PS5StoreUI::handleTouchGestures(float dt) {
    const bool allowTouch = (bootSplashAlpha_ < 0.35f) && !imeActive_;
    const TouchFrame tf = touchCtrl_.update(dt, allowTouch);

    if (tf.justPressed || tf.isDown || tf.tapped) {
        textures_.notifyUserInteraction();
    }

    if (tf.tapped) {
        handleTouchTap(tf.x, tf.y);
        return;
    }

    // Modal popups only accept taps (no background drag)
    if (pluginModalOpen_ || rebootModalOpen_ || uninstallModalOpen_ || lowSpaceModalOpen_ ||
        syncMenuOpen_ || topOptionsOpen_ || creditsModalOpen_ || legalModalOpen_ || storageOpen_ ||
        variantModalOpen_ || reviewsModalOpen_ || hubFullscreenMediaIdx_ >= 0) {
        touchCtrl_.notifyOverscrollActive(false);
        return;
    }

    const bool dragH = (tf.state == TouchState::DraggingH);
    const bool dragV = (tf.state == TouchState::DraggingV);
    const bool inertH = (tf.state == TouchState::Inertia && tf.activeAxis == TouchAxis::Horizontal);
    const bool inertV = (tf.state == TouchState::Inertia && tf.activeAxis == TouchAxis::Vertical);
    const float cellH = kTileSize + 24.0f;

    // 0) Game Hub vertical 1:1 drag + kinetic scroll across all 5 PS5 sections
    if (hubOpen_) {
        if (dragV || inertV) {
            constexpr float kMaxHubScroll = 860.0f;
            touchScrollControl_ = true;
            const bool over = TouchController::applyScrollPhysics(
                hubScrollY_, 0.0f, kMaxHubScroll, dragV, tf.dragDeltaY, touchCtrl_.inertiaVelY(), dt);
            hubTargetScrollY_ = hubScrollY_;
            touchCtrl_.notifyOverscrollActive(over);
        } else {
            touchCtrl_.notifyOverscrollActive(false);
        }
        return;
    }

    // 1) Downloads Drawer vertical 1:1 drag + kinetic scroll + rubber-banding
    if (drawerOpen_) {
        if ((dragV || inertV) && tf.startX >= SCREEN_W - kDrawerW) {
            const auto tasks = bgdl_.getTasksSnapshot();
            const float maxScroll = std::max(0.0f, static_cast<float>(tasks.size()) * 114.0f - (SCREEN_H - 134.0f));
            touchScrollControl_ = true;
            const bool over = TouchController::applyScrollPhysics(
                drawerScrollY_, 0.0f, maxScroll, dragV, tf.dragDeltaY, touchCtrl_.inertiaVelY(), dt);
            touchCtrl_.notifyOverscrollActive(over);
        } else {
            touchCtrl_.notifyOverscrollActive(false);
        }
        return;
    }

    // 2) Favorites Overlay vertical 1:1 drag + kinetic scroll
    if (favoritesOpen_) {
        if (dragV || inertV) {
            const int totalRows = static_cast<int>((favoriteItems_.size() + 4) / 5);
            const float maxScroll = std::max(0.0f, 96.0f + totalRows * cellH - kContentSafeBottom);
            touchScrollControl_ = true;
            const bool over = TouchController::applyScrollPhysics(
                favScrollY_, 0.0f, maxScroll, dragV, tf.dragDeltaY, touchCtrl_.inertiaVelY(), dt);
            touchCtrl_.notifyOverscrollActive(over);
        } else {
            touchCtrl_.notifyOverscrollActive(false);
        }
        return;
    }

    // 3) Search Overlay vertical 1:1 drag + kinetic scroll
    if (searchOpen_) {
        if (dragV || inertV) {
            const int totalRows = static_cast<int>((searchResults_.size() + 4) / 5);
            const float maxScroll = std::max(0.0f, 112.0f + totalRows * cellH - kContentSafeBottom);
            touchScrollControl_ = true;
            const bool over = TouchController::applyScrollPhysics(
                searchScrollY_, 0.0f, maxScroll, dragV, tf.dragDeltaY, touchCtrl_.inertiaVelY(), dt);
            touchCtrl_.notifyOverscrollActive(over);
        } else {
            touchCtrl_.notifyOverscrollActive(false);
        }
        return;
    }

    // 4) Game Hub: horizontal swipe switches Ken Burns gallery slides
    if (hubOpen_) {
        if (tf.justReleased && tf.activeAxis == TouchAxis::Horizontal) {
            const float dx = tf.x - tf.startX;
            if (dx <= -36.0f) advanceHubSlide(+1);
            else if (dx >= 36.0f) advanceHubSlide(-1);
            touchCtrl_.cancelInertia();
        }
        touchCtrl_.notifyOverscrollActive(false);
        return;
    }

    // 5) Grid Tabs (Ports / Utilities / Explore): vertical 1:1 drag + kinetic scroll + rubber-banding
    if (activeTab_ >= static_cast<int>(TopTab::Ports)) {
        const bool isExplore = activeTab_ == static_cast<int>(TopTab::Explore);
        const float genreY = isExplore ? kExploreGenreCardY : kPortsGenreCardY;
        if ((isExplore || isPortsTab()) && (dragH || inertH) &&
            tf.startY >= genreY && tf.startY < genreY + kGenreCardHeight) {
            float& scrollX = isExplore ? exploreGenreScrollX_ : portsGenreScrollX_;
            const bool over = TouchController::applyScrollPhysics(
                scrollX, 0.0f, kGenreMaxScroll, dragH, tf.dragDeltaX, touchCtrl_.inertiaVelX(), dt);
            touchCtrl_.notifyOverscrollActive(over);
        } else if (dragV || inertV) {
            const bool isEmulators = activeTab_ == static_cast<int>(TopTab::Emulators);
            const float gridTop = isExplore ? kExploreGridTop :
                (isPortsTab() ? kPortsGridTop : (isEmulators ? kCategoryGridTop : 148.0f));
            const int totalRows = static_cast<int>((gridItems_.size() + 4) / 5);
            const float maxScroll = std::max(0.0f, gridTop + totalRows * cellH - kContentSafeBottom);
            touchScrollControl_ = true;
            const bool over = TouchController::applyScrollPhysics(
                gridScrollY_, 0.0f, maxScroll, dragV, tf.dragDeltaY, touchCtrl_.inertiaVelY(), dt);
            touchCtrl_.notifyOverscrollActive(over);
        } else {
            touchCtrl_.notifyOverscrollActive(false);
        }
        return;
    }

    // 6) Home Browse (Latest / Collections):
    //    - Horizontal drag tracks the exact carousel under the finger 1:1 + kinetic scroll + rubber-band
    //    - Vertical drag tracks the page vertically 1:1 + kinetic scroll + rubber-band
    if (tf.justPressed) {
        touchDragHomeRow_ = findHomeRowAtY(tf.startY);
    }

    if (dragH || inertH) {
        int r = (touchDragHomeRow_ >= 0 && touchDragHomeRow_ < kHomeRowCount) ? touchDragHomeRow_ : focusedRow_;
        if (r >= 0 && r < kHomeRowCount) {
            touchScrollControl_ = true;
            focusedRow_ = r;
            const float maxX = computeHomeRowMaxScrollX(r);
            const bool over = TouchController::applyScrollPhysics(
                rowScrollX_[r], 0.0f, maxX, dragH, tf.dragDeltaX, touchCtrl_.inertiaVelX(), dt);
            touchCtrl_.notifyOverscrollActive(over);
        }
    } else if (dragV || inertV) {
        touchScrollControl_ = true;
        const float maxY = std::max(0.0f, (1492.0f + kTileSize + 24.0f) - kContentSafeBottom);
        const bool over = TouchController::applyScrollPhysics(
            browseScrollY_, 0.0f, maxY, dragV, tf.dragDeltaY, touchCtrl_.inertiaVelY(), dt);
        touchCtrl_.notifyOverscrollActive(over);
    } else {
        touchCtrl_.notifyOverscrollActive(false);
    }
}

void PS5StoreUI::handleInput(const InputState& input) {
    if (imeActive_) return;

    // Any hardware button / D-Pad / stick input cleanly hands scroll control back from touch inertia
    if (input.pressed != 0 || input.navUp || input.navDown || input.navLeft || input.navRight) {
        touchScrollControl_ = false;
        touchCtrl_.cancelInertia();
    }

    if (input.touchTapped) {
        handleTouchTap(input.touchX, input.touchY);
        return;
    }

    // 0) Armored Plugin Setup Modal
    if (pluginModalOpen_) {
        if (input.pressed & SCE_CTRL_CIRCLE) { pluginModalOpen_ = false; return; }
        if (input.navLeft) pluginModalBtnFocus_ = 0;
        if (input.navRight) pluginModalBtnFocus_ = 1;
        if (input.pressed & SCE_CTRL_CROSS) {
            if (pluginModalBtnFocus_ == 0) {
                if (!pluginInstallDone_) {
                    pluginResult_ = PluginInstaller::installMissingPlugins(pluginReport_);
                    pluginInstallDone_ = pluginResult_.ok;
                    if (!pluginResult_.ok) {
                        showToast(I18n::tr("Error de plugins", "Plugin error"), pluginResult_.errorMessage);
                    } else {
                        pluginModalBtnFocus_ = 0;
                        pluginReport_ = PluginInstaller::auditSystem();
                        refreshActiveConfigPlugins();
                    }
                } else {
                    PluginInstaller::requestSafeReboot();
                }
            } else {
                pluginModalOpen_ = false;
            }
        }
        return;
    }

    // 0b) Uninstall Confirmation Modal (non-blocking worker uninstall!)
    if (uninstallModalOpen_) {
        if (input.pressed & SCE_CTRL_CIRCLE) { uninstallModalOpen_ = false; return; }
        if (input.navLeft) uninstallModalFocus_ = 0;
        if (input.navRight) uninstallModalFocus_ = 1;
        if (input.pressed & SCE_CTRL_CROSS) {
            uninstallModalOpen_ = false;
            if (uninstallModalFocus_ == 0) {
                std::string msg;
                bgdl_.enqueueUninstallAsync(hubEntry_, msg);
                hubEntry_.isInstalled = false;
                hubEntry_.hasUpdate = false;
                hubButtonFocus_ = 0;
                showToast(I18n::tr("Desinstalación", "Uninstall"), msg);
            }
        }
        return;
    }

    // 0b2) START Sync Menu Modal
    if (syncMenuOpen_) {
        if (input.pressed & (SCE_CTRL_CIRCLE | SCE_CTRL_START)) { syncMenuOpen_ = false; return; }
        if (input.navUp || input.navDown) syncMenuIdx_ = (syncMenuIdx_ + 1) % 2;
        if (input.pressed & SCE_CTRL_CROSS) {
            applySyncMenuOption(syncMenuIdx_);
        }
        return;
    }

    // 0b1) Insufficient ux0: space modal
    if (lowSpaceModalOpen_) {
        if (input.pressed & (SCE_CTRL_CROSS | SCE_CTRL_CIRCLE)) {
            lowSpaceModalOpen_ = false;
        }
        return;
    }

    // 0b1b) Reboot Required Modal (D-Pad + Cross/Circle)
    if (rebootModalOpen_) {
        if (input.pressed & SCE_CTRL_CIRCLE) { rebootModalOpen_ = false; return; }
        if (input.navLeft) rebootModalFocus_ = 0;
        if (input.navRight) rebootModalFocus_ = 1;
        if (input.pressed & SCE_CTRL_CROSS) {
            if (rebootModalFocus_ == 0) {
                PluginInstaller::requestSafeReboot();
            } else {
                rebootModalOpen_ = false;
            }
        }
        return;
    }

    // 0c) Top-bar Options popover (•••)
    if (storageOpen_) {
        if (input.pressed & SCE_CTRL_CIRCLE) { storageOpen_ = false; return; }
        StorageReport rep = storage_.snapshot();
        const int maxIdx = 1 + static_cast<int>(rep.largestItems.size());
        if (input.navUp && storageFocusIdx_ > 0) --storageFocusIdx_;
        if (input.navDown && storageFocusIdx_ < maxIdx) ++storageFocusIdx_;
        if (input.navLeft && storageFocusIdx_ == 1) storageFocusIdx_ = 0;
        if (input.navRight && storageFocusIdx_ == 0) storageFocusIdx_ = 1;
        if (input.pressed & SCE_CTRL_CROSS) {
            if (storageFocusIdx_ == 0) {
                std::string sum;
                storage_.cleanJunkAndTemps(sum);
                showToast(I18n::tr("Limpieza completada", "Cleanup complete"), sum);
                storage_.startScanAsync();
            } else if (storageFocusIdx_ == 1) {
                std::string sum;
                storage_.clearCoverCache(sum);
                showToast(I18n::tr("Caché vaciada", "Cache cleared"), sum);
                storage_.startScanAsync();
            } else {
                const int itemIdx = storageFocusIdx_ - 2;
                if (itemIdx >= 0 && itemIdx < static_cast<int>(rep.largestItems.size())) {
                    const auto& item = rep.largestItems[static_cast<size_t>(itemIdx)];
                    std::string sum;
                    if (item.isAppBubble) {
                        CatalogEntry tmp;
                        tmp.id = item.id;
                        tmp.titleId = item.id;
                        tmp.title = item.title;
                        tmp.platform = PlatformKind::PSVita;
                        bgdl_.enqueueUninstallAsync(tmp, sum);
                        showToast(I18n::tr("Desinstalando...", "Uninstalling..."), item.title);
                    } else {
                        storage_.deleteItem(item, sum);
                        showToast(I18n::tr("Almacenamiento", "Storage"), sum);
                    }
                    storage_.startScanAsync();
                }
            }
        }
        return;
    }

    if (reportModalOpen_) {
        static const char* const kReportTypes[5] = {
            "Error al descargar VPK",
            "Error al descargar Data Files",
            "Fallo al actualizar/instalar",
            "Tráiler no carga",
            "Otro fallo"
        };
        if (input.pressed & SCE_CTRL_CIRCLE) { reportModalOpen_ = false; return; }
        if (reportConfirming_) {
            if (input.navUp || input.navLeft) reportFocus_ = 0;
            if (input.navDown || input.navRight) reportFocus_ = 1;
            if (input.pressed & SCE_CTRL_CROSS) {
                if (reportFocus_ == 0) openNativeImeKeyboard(ImeMode::ReportSteps);
                else submitErrorReportAsync();
            }
            return;
        }
        if (input.navUp) reportModalIdx_ = (reportModalIdx_ + 4) % 5;
        if (input.navDown) reportModalIdx_ = (reportModalIdx_ + 1) % 5;
        if (input.pressed & SCE_CTRL_CROSS) {
            reportDraft_.errorType = kReportTypes[reportModalIdx_];
            reviewPublicReport(reportDraft_);
        }
        return;
    }

    if (dlErrorModalOpen_) {
        if (input.pressed & SCE_CTRL_CIRCLE) {
            dlErrorModalOpen_ = false;
        } else if (input.pressed & SCE_CTRL_CROSS) {
            dlErrorModalOpen_ = false;
            reviewPublicReport(dlErrorInfo_);
        }
        return;
    }

    if (legalModalOpen_) {
        if (input.pressed & SCE_CTRL_CROSS) {
            if (legalFirstRunMode_) {
                sceIoMkdir("ux0:data/PSVitaHub", 0777);
                SceUID fd = sceIoOpen("ux0:data/PSVitaHub/legal_accepted.flag", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
                if (fd >= 0) {
                    const char* ok = "accepted=1\n";
                    sceIoWrite(fd, ok, 11);
                    sceIoClose(fd);
                }
            }
            legalModalOpen_ = false;
            legalFirstRunMode_ = false;
        } else if (input.pressed & SCE_CTRL_CIRCLE) {
            if (legalFirstRunMode_) {
                exitRequested_ = true;
            } else {
                legalModalOpen_ = false;
            }
        }
        return;
    }

    if (creditsModalOpen_) {
        if (input.pressed & (SCE_CTRL_CIRCLE | SCE_CTRL_CROSS)) { creditsModalOpen_ = false; }
        return;
    }

    if (sourcesModalOpen_) {
        if (input.pressed & SCE_CTRL_CIRCLE) { sourcesModalOpen_ = false; return; }
        if (input.navLeft || input.navUp) sourcesModalFocus_ = (sourcesModalFocus_ + 4) % 5;
        if (input.navRight || input.navDown) sourcesModalFocus_ = (sourcesModalFocus_ + 1) % 5;
        if (input.pressed & SCE_CTRL_CROSS) {
            if (sourcesModalFocus_ < 4) {
                static const char* const kSrcKeys[4] = {"", "PSVitaAlive", "VitaDB", "VitaForge"};
                static const char* const kSrcLabels[4] = {"Todas", "PSVitaAlive", "VitaDB", "VitaForge"};
                activeSourceFilter_ = kSrcKeys[sourcesModalFocus_];
                sourcesModalOpen_ = false;
                if (!activeSourceFilter_.empty() && activeTab_ < static_cast<int>(TopTab::Ports)) {
                    activeTab_ = static_cast<int>(TopTab::Ports);
                }
                rebuildGridForActiveTab();
                gridFocusIdx_ = 0;
                gridScrollY_ = 0.0f;
                showToast(I18n::tr("Filtro de fuente", "Source filter"),
                          std::string(I18n::tr("Mostrando: ", "Showing: ")) + kSrcLabels[sourcesModalFocus_]);
            } else {
                catalogs_.forceReloadVitaDb();
                showToast("VitaDB", I18n::tr("Forzando recarga de VitaDB...", "Forcing VitaDB reload..."));
            }
        }
        return;
    }

    if (topOptionsOpen_) {
        if (input.pressed & SCE_CTRL_CIRCLE) { topOptionsOpen_ = false; return; }
        if (input.navUp) topOptionsIdx_ = (topOptionsIdx_ + kTopOptionsCount - 1) % kTopOptionsCount;
        if (input.navDown) topOptionsIdx_ = (topOptionsIdx_ + 1) % kTopOptionsCount;
        if (input.pressed & SCE_CTRL_CROSS) {
            applyTopOptionsMenuItem(topOptionsIdx_);
        }
        return;
    }

    // Global shortcuts
    if (input.pressed & SCE_CTRL_CIRCLE) { handleBackAction(); return; }
    if ((input.pressed & SCE_CTRL_SQUARE) && !searchOpen_) { toggleDownloadsDrawer(); return; }
    if (input.pressed & SCE_CTRL_TRIANGLE) {
        if (searchOpen_) openNativeImeKeyboard();
        else openSearchOverlay(true);
        return;
    }

    // 1) Downloads Drawer
    if (drawerOpen_) {
        if (input.pressed & SCE_CTRL_START) {
            std::string msg;
            bgdl_.clearHistory(msg);
            showToast(I18n::tr("Historial", "History"), msg);
            return;
        }
        const auto tasks = bgdl_.getTasksSnapshot();
        const int count = static_cast<int>(tasks.size());
        if (count > 0) {
            if (input.navDown && drawerFocusIdx_ + 1 < count) ++drawerFocusIdx_;
            if (input.navUp && drawerFocusIdx_ > 0) --drawerFocusIdx_;
            drawerFocusIdx_ = std::max(0, std::min(drawerFocusIdx_, count - 1));
            drawerScrollY_ = std::max(0.0f, drawerFocusIdx_ * 112.0f - 140.0f);
            if (input.pressed & SCE_CTRL_CROSS) {
                const auto& t = tasks[static_cast<size_t>(drawerFocusIdx_)];
                std::string msg;
                const std::string key = !t.taskId.empty() ? t.taskId : t.id;
                if (t.state != TaskState::Completed && t.state != TaskState::Failed) {
                    if (bgdl_.cancelTask(key, msg)) {
                        showToast(I18n::tr("Descarga cancelada", "Download cancelled"), msg);
                    }
                } else {
                    if (bgdl_.removeHistoryEntry(key, msg)) {
                        showToast(I18n::tr("Historial", "History"), msg);
                    }
                }
            }
        }
        return;
    }

    // 2) Favorites Overlay
    if (favoritesOpen_) {
        const int total = static_cast<int>(favoriteItems_.size());
        const int cols = 5;
        if (total > 0) {
            if (input.navRight && favFocusIdx_ + 1 < total) ++favFocusIdx_;
            if (input.navLeft && favFocusIdx_ > 0) --favFocusIdx_;
            if (input.navDown && favFocusIdx_ + cols < total) favFocusIdx_ += cols;
            if (input.navUp && favFocusIdx_ - cols >= 0) favFocusIdx_ -= cols;
            if (input.pressed & SCE_CTRL_CROSS) {
                CatalogEntry chosen = favoriteItems_[static_cast<size_t>(favFocusIdx_)];
                toggleFavoritesOverlay(0);
                openGameHub(chosen);
            }
        }
        return;
    }

    // 3) Search Overlay
    if (searchOpen_) {
        if (input.pressed & SCE_CTRL_RTRIGGER) {
            cycleSortMode();
            return;
        }
        const int total = static_cast<int>(searchResults_.size());
        const int cols = 5;
        if (searchSortFocused_) {
            if (input.pressed & SCE_CTRL_CROSS) {
                cycleSortMode();
            } else if (input.navDown && total > 0) {
                searchSortFocused_ = false;
            }
            return;
        }
        if (total > 0) {
            if (input.navDown && searchFocusIdx_ + cols >= total && changeCatalogPage(true, true)) return;
            if (input.navLeft && searchFocusIdx_ == 0 && changeCatalogPage(true, false)) return;
            if (input.navRight && searchFocusIdx_ + 1 < total) ++searchFocusIdx_;
            if (input.navLeft && searchFocusIdx_ > 0) --searchFocusIdx_;
            if (input.navDown && searchFocusIdx_ + cols < total) searchFocusIdx_ += cols;
            if (input.navUp) {
                if (searchFocusIdx_ - cols >= 0) {
                    searchFocusIdx_ -= cols;
                } else {
                    searchSortFocused_ = true;
                }
            }
            if (input.pressed & SCE_CTRL_CROSS) {
                CatalogEntry chosen = searchResults_[static_cast<size_t>(searchFocusIdx_)];
                closeSearchOverlay();
                openGameHub(chosen);
            }
        } else if (input.navUp) {
            searchSortFocused_ = true;
        }
        return;
    }

    // 4) Game Hub (5-section vertical PS5 Store scroll)
    if (hubOpen_) {
        if (variantModalOpen_) {
            if (input.pressed & SCE_CTRL_CIRCLE) { variantModalOpen_ = false; return; }
            const int vc = static_cast<int>(hubEntry_.variants.size());
            if (vc > 0) {
                if (input.navUp) variantModalIdx_ = (variantModalIdx_ + vc - 1) % vc;
                if (input.navDown) variantModalIdx_ = (variantModalIdx_ + 1) % vc;
                if (input.pressed & SCE_CTRL_CROSS) {
                    hubEntry_.applyVariant(variantModalIdx_);
                    variantModalOpen_ = false;
                    showToast(I18n::tr("Versión seleccionada", "Version selected"),
                              "v" + hubEntry_.version + " (" + hubEntry_.sourceName + ")");
                }
            }
            return;
        }
        if (hubTrailerFullscreen_) {
            if (input.pressed & SCE_CTRL_CIRCLE) {
                hubTrailerFullscreen_ = false;
                bgm_.setSuppressed(false);
                videoTrailer_.setAudioEnabled(false);
                videoTrailer_.setPaused(false);
                hubSectionIdx_ = 1;
                hubMediaFocusIdx_ = 0;
                return;
            }
            if (input.pressed & SCE_CTRL_CROSS) {
                if (videoTrailer_.hasFrame()) {
                    videoTrailer_.togglePause();
                } else if (videoTrailer_.state() == VideoTrailerState::Unavailable) {
                    videoTrailer_.startForGame(hubEntry_.id, hubEntry_.title, hubEntry_.platformTag(), hubTrailerVideoId_);
                }
                return;
            }
            if ((input.pressed & SCE_CTRL_LTRIGGER) || input.navLeft) {
                videoTrailer_.seekRelativeMs(-10000);
                return;
            }
            if ((input.pressed & SCE_CTRL_RTRIGGER) || input.navRight) {
                videoTrailer_.seekRelativeMs(10000);
                return;
            }
            if (input.pressed & SCE_CTRL_TRIANGLE) {
                if (videoTrailer_.state() == VideoTrailerState::Unavailable) {
                    videoTrailer_.startForGame(hubEntry_.id, hubEntry_.title, hubEntry_.platformTag(), hubTrailerVideoId_);
                }
                return;
            }
            return;
        }
        if (hubFullscreenMediaIdx_ >= 0) {
            if (input.pressed & (SCE_CTRL_CIRCLE | SCE_CTRL_CROSS)) { hubFullscreenMediaIdx_ = -1; return; }
            const int n = static_cast<int>(hubGalleryUrls_.size());
            if (n > 1) {
                if (input.navLeft || (input.pressed & SCE_CTRL_LTRIGGER)) {
                    hubFullscreenMediaIdx_ = (hubFullscreenMediaIdx_ + n - 1) % n;
                }
                if (input.navRight || (input.pressed & SCE_CTRL_RTRIGGER)) {
                    hubFullscreenMediaIdx_ = (hubFullscreenMediaIdx_ + 1) % n;
                }
            }
            return;
        }
        if (reviewsModalOpen_) {
            if (input.pressed & SCE_CTRL_CIRCLE) { reviewsModalOpen_ = false; return; }
            if (input.navLeft && reviewDraftStars_ > 1) --reviewDraftStars_;
            if (input.navRight && reviewDraftStars_ < 5) ++reviewDraftStars_;
            if (input.pressed & SCE_CTRL_TRIANGLE) { openNativeImeKeyboard(ImeMode::ReviewComment); return; }
            if (input.pressed & SCE_CTRL_SQUARE) {
                const char* myLang = I18n::isSpanish() ? "es" : "en";
                reviewsLangFilter_ = reviewsLangFilter_ == myLang ? "all" : myLang;
                reviews_.fetchReviewsAsync(hubEntry_.id, reviewsLangFilter_);
                return;
            }
            if (input.pressed & SCE_CTRL_CROSS) {
                const char* myLang = I18n::isSpanish() ? "es" : "en";
                if (!reviews_.submitReviewAsync(hubEntry_.id, reviewDraftStars_, myLang, reviewDraftComment_)) return;
                showToast(I18n::tr("Enviando...", "Submitting..."),
                          I18n::tr("Publicando valoración en la comunidad", "Posting community review"));
                return;
            }
            return;
        }
        if (hubMenuOpen_) {
            const int menuCnt = (hubEntry_.variants.size() > 1) ? 6 : 5;
            if (input.navUp) hubMenuIdx_ = (hubMenuIdx_ + menuCnt - 1) % menuCnt;
            if (input.navDown) hubMenuIdx_ = (hubMenuIdx_ + 1) % menuCnt;
            if (input.pressed & SCE_CTRL_CROSS) applyContextMenuOption(hubMenuIdx_);
            return;
        }

        if (input.pressed & SCE_CTRL_TRIANGLE) { launchOfficialTrailer(); return; }
        if (input.pressed & SCE_CTRL_SQUARE) { openReviewsModal(); return; }

        DownloadTaskInfo dlInfo;
        const bool isDownloading = bgdl_.findTaskForGame(hubEntry_.id, dlInfo) &&
                                   dlInfo.state != TaskState::Completed &&
                                   dlInfo.state != TaskState::Failed;
        const bool canUninstall = hubEntry_.isInstalled && hubEntry_.platform != PlatformKind::Plugin;
        const bool canPlayNow = hubEntry_.isInstalled && !isDownloading && !hubEntry_.hasUpdate &&
                                hubEntry_.platform != PlatformKind::Plugin &&
                                hubEntry_.platform != PlatformKind::Rom;
        const bool hasFourthBtn = isDownloading || canUninstall;
        const int maxBtn = hasFourthBtn ? 3 : 2;
        if (hubButtonFocus_ != 4 && hubButtonFocus_ > maxBtn) hubButtonFocus_ = maxBtn;
        if (hubButtonFocus_ == 4 && !hubHasMissingInstallablePlugin_) hubButtonFocus_ = 0;

        static const float kSectionScrollTargets[5] = {0.0f, 340.0f, 540.0f, 755.0f, 860.0f};

        if (input.navDown) {
            touchScrollControl_ = false;
            if (hubSectionIdx_ < 4) {
                ++hubSectionIdx_;
                hubTargetScrollY_ = kSectionScrollTargets[hubSectionIdx_];
            } else {
                hubDescScrollY_ = std::min(180.0f, hubDescScrollY_ + 28.0f);
            }
            return;
        }
        if (input.navUp) {
            touchScrollControl_ = false;
            if (hubSectionIdx_ == 4 && hubDescScrollY_ > 1.0f) {
                hubDescScrollY_ = std::max(0.0f, hubDescScrollY_ - 28.0f);
            } else if (hubSectionIdx_ > 0) {
                --hubSectionIdx_;
                hubTargetScrollY_ = kSectionScrollTargets[hubSectionIdx_];
            }
            return;
        }

        if (input.pressed & SCE_CTRL_LTRIGGER) { advanceHubSlide(-1); return; }
        if (input.pressed & SCE_CTRL_RTRIGGER) { advanceHubSlide(+1); return; }

        if (hubSectionIdx_ == 0) {
            if (input.navRight) hubButtonFocus_ = std::min(maxBtn, hubButtonFocus_ + 1);
            if (input.navLeft) hubButtonFocus_ = std::max(0, hubButtonFocus_ - 1);
            if (input.pressed & SCE_CTRL_CROSS) {
                if (hubButtonFocus_ == 0) {
                    if (canPlayNow) launchInstalledGame(hubEntry_);
                    else tryStartDownload(hubEntry_, selectedMode_, true);
                } else if (hubButtonFocus_ == 1) {
                    catalogs_.toggleFavorite(hubEntry_.id);
                    showToast(I18n::tr("Favoritos", "Favorites"),
                              catalogs_.isFavorite(hubEntry_.id)
                                  ? I18n::tr("Añadido a favoritos", "Added to favorites")
                                  : I18n::tr("Eliminado de favoritos", "Removed from favorites"));
                } else if (hubButtonFocus_ == 2) {
                    openContextMenu();
                } else if (hubButtonFocus_ == 3) {
                    if (isDownloading) {
                        std::string msg;
                        if (bgdl_.cancelTask(hubEntry_.id, msg)) {
                            showToast(I18n::tr("Descarga cancelada", "Download cancelled"), msg);
                            hubButtonFocus_ = 0;
                        }
                    } else if (canUninstall) {
                        uninstallModalOpen_ = true;
                        uninstallModalFocus_ = 1;
                    }
                }
            }
        } else if (hubSectionIdx_ == 1) {
            const int mediaCount = static_cast<int>(hubGalleryUrls_.size()) + 1;
            if (input.navRight) hubMediaFocusIdx_ = std::min(mediaCount - 1, hubMediaFocusIdx_ + 1);
            if (input.navLeft) hubMediaFocusIdx_ = std::max(0, hubMediaFocusIdx_ - 1);
            if (input.pressed & SCE_CTRL_CROSS) {
                if (hubMediaFocusIdx_ == 0) {
                    launchOfficialTrailer();
                } else {
                    const int gi = hubMediaFocusIdx_ - 1;
                    if (gi >= 0 && gi < static_cast<int>(hubGalleryUrls_.size())) {
                        hubFullscreenMediaIdx_ = gi;
                    }
                }
            }
        } else if (hubSectionIdx_ == 2) {
            if ((input.pressed & SCE_CTRL_CROSS) && hubHasMissingInstallablePlugin_) {
                installMissingRequiredPluginsForHub();
            }
        } else if (hubSectionIdx_ == 3) {
            if (input.pressed & SCE_CTRL_CROSS) {
                openReviewsModal();
            }
        }
        return;
    }

    // 5) START opens Sync Options Menu (Sync new items / Force refresh all covers)
    if (input.pressed & SCE_CTRL_START) {
        openSyncMenu();
        return;
    }

    // 6) SELECT opens Top-bar Options popover (Music / Language / Sync / Plugins)
    if (input.pressed & SCE_CTRL_SELECT) {
        topOptionsOpen_ = !topOptionsOpen_;
        topOptionsIdx_ = 0;
        return;
    }

    // 7) L1 / R1 strictly switches Top Bar tabs across all 5 views (Sort is controlled via D-Pad / Touch!)
    if (input.pressed & SCE_CTRL_LTRIGGER) { selectTopTab(activeTab_ - 1); return; }
    if (input.pressed & SCE_CTRL_RTRIGGER) { selectTopTab(activeTab_ + 1); return; }

    // 8) Grid Tabs navigation (Ports / Utilities / Explore)
    if (activeTab_ >= static_cast<int>(TopTab::Ports)) {
        const bool isExplore = (activeTab_ == static_cast<int>(TopTab::Explore));

        // Ports / Emulators / Utilities: full D-Pad navigation across Filter Chips (0..gridChipCount_-1) + Sort Pill
        if (!isExplore && gridToolbarFocused_) {
            if (isPortsTab()) {
                const bool onGenre = gridToolbarIdx_ >= kPortsChipCount && gridToolbarIdx_ < gridChipCount_;
                if (onGenre) {
                    if (input.navLeft && gridToolbarIdx_ > kPortsChipCount) --gridToolbarIdx_;
                    if (input.navRight && gridToolbarIdx_ + 1 < gridChipCount_) ++gridToolbarIdx_;
                    portsGenreFocusIdx_ = gridToolbarIdx_ - kPortsChipCount;
                    if (input.navLeft || input.navRight) revealGenre(portsGenreScrollX_, portsGenreFocusIdx_);
                    if (input.navUp) gridToolbarIdx_ = portsSubFilter_;
                    if (input.navDown && !gridItems_.empty()) gridToolbarFocused_ = false;
                } else {
                    if (input.navLeft && gridToolbarIdx_ > 0) {
                        gridToolbarIdx_ = gridToolbarIdx_ == gridChipCount_ ? kPortsChipCount - 1 : gridToolbarIdx_ - 1;
                    }
                    if (input.navRight && gridToolbarIdx_ < kPortsChipCount) {
                        gridToolbarIdx_ = gridToolbarIdx_ + 1 == kPortsChipCount ? gridChipCount_ : gridToolbarIdx_ + 1;
                    }
                    if (input.navDown) {
                        gridToolbarIdx_ = kPortsChipCount + portsGenreFocusIdx_;
                        revealGenre(portsGenreScrollX_, portsGenreFocusIdx_);
                    }
                }
            } else {
                if (input.navLeft && gridToolbarIdx_ > 0) --gridToolbarIdx_;
                if (input.navRight && gridToolbarIdx_ < gridChipCount_) ++gridToolbarIdx_;
                if (input.navDown) gridToolbarFocused_ = false;
            }
            if (input.pressed & SCE_CTRL_CROSS) {
                if (gridToolbarIdx_ < gridChipCount_) {
                    applyGridFilter(gridToolbarIdx_);
                } else {
                    cycleSortMode();
                }
            }
            return;
        }
        // D-Pad controls for Utilities -> taiHEN Manager (3) and Backups (4)
        if (activeTab_ == static_cast<int>(TopTab::Utilities) && utilitiesSubFilter_ >= 3) {
            if (input.navUp) {
                if (taihenFocusIdx_ > 0) --taihenFocusIdx_;
                else { gridToolbarFocused_ = true; gridToolbarIdx_ = utilitiesSubFilter_; }
                return;
            }
            if (utilitiesSubFilter_ == 3) {
                if (input.navDown && taihenFocusIdx_ + 1 < static_cast<int>(configuredPlugins_.size())) ++taihenFocusIdx_;
                if ((input.pressed & SCE_CTRL_CROSS) && taihenFocusIdx_ < static_cast<int>(configuredPlugins_.size())) {
                    auto r = PluginInstaller::togglePluginAtLine(configuredPlugins_[static_cast<size_t>(taihenFocusIdx_)].lineIndex);
                    showToast("taiHEN", r.ok ? r.summary : r.errorMessage);
                    refreshActiveConfigPlugins();
                    refreshTaihenManagerData();
                    rebootStatus_ = RebootTracker::evaluate();
                } else if ((input.pressed & SCE_CTRL_SQUARE) && taihenFocusIdx_ < static_cast<int>(configuredPlugins_.size())) {
                    auto r = PluginInstaller::uninstallPluginAtLine(configuredPlugins_[static_cast<size_t>(taihenFocusIdx_)].lineIndex, false);
                    showToast("taiHEN", r.ok ? r.summary : r.errorMessage);
                    refreshActiveConfigPlugins();
                    refreshTaihenManagerData();
                    rebootStatus_ = RebootTracker::evaluate();
                }
            } else {
                const int maxIdx = static_cast<int>(configBackups_.size()); // 0=Create, 1..N=Backups
                if (input.navDown && taihenFocusIdx_ < maxIdx) ++taihenFocusIdx_;
                if (input.pressed & SCE_CTRL_CROSS) {
                    if (taihenFocusIdx_ == 0) {
                        auto r = PluginInstaller::createConfigBackup();
                        showToast(I18n::tr("Copia de seguridad", "Backup"), r.ok ? r.summary : r.errorMessage);
                        refreshTaihenManagerData();
                    } else if (taihenFocusIdx_ - 1 < static_cast<int>(configBackups_.size())) {
                        auto r = PluginInstaller::restoreConfigBackup(configBackups_[static_cast<size_t>(taihenFocusIdx_ - 1)].fullPath);
                        showToast(I18n::tr("Restaurar backup", "Restore backup"), r.ok ? r.summary : r.errorMessage);
                        refreshActiveConfigPlugins();
                        refreshTaihenManagerData();
                        rebootStatus_ = RebootTracker::evaluate();
                    }
                }
            }
            return;
        }

        if (isExplore && exploreFocusZone_ == 0) {
            if (input.navRight && explorePlatFocusIdx_ + 1 < kPlatformCardCount) ++explorePlatFocusIdx_;
            if (input.navLeft && explorePlatFocusIdx_ > 0) --explorePlatFocusIdx_;
            if (input.navDown) {
                exploreFocusZone_ = 1;
                revealGenre(exploreGenreScrollX_, exploreGenreFocusIdx_);
            }
            if (input.pressed & SCE_CTRL_CROSS) {
                explorePlatformIdx_ = (explorePlatformIdx_ == explorePlatFocusIdx_) ? -1 : explorePlatFocusIdx_;
                gridFocusIdx_ = 0;
                gridScrollY_ = 0.0f;
                rebuildGridForActiveTab();
                syncInstalledFlags();
            }
            return;
        }
        if (isExplore && exploreFocusZone_ == 1) {
            if (input.navRight && exploreGenreFocusIdx_ + 1 < kGenreCardCount) ++exploreGenreFocusIdx_;
            if (input.navLeft && exploreGenreFocusIdx_ > 0) --exploreGenreFocusIdx_;
            if (input.navLeft || input.navRight) revealGenre(exploreGenreScrollX_, exploreGenreFocusIdx_);
            if (input.navUp) exploreFocusZone_ = 0;
            if (input.navDown) exploreFocusZone_ = 2;
            if (input.pressed & SCE_CTRL_CROSS) {
                exploreGenreIdx_ = (exploreGenreIdx_ == exploreGenreFocusIdx_) ? -1 : exploreGenreFocusIdx_;
                gridFocusIdx_ = 0;
                gridScrollY_ = 0.0f;
                rebuildGridForActiveTab();
                syncInstalledFlags();
            }
            return;
        }
        if (isExplore && exploreFocusZone_ == 2) {
            if (input.navUp) {
                exploreFocusZone_ = 1;
                revealGenre(exploreGenreScrollX_, exploreGenreFocusIdx_);
            } else if (input.navDown && !gridItems_.empty()) {
                exploreFocusZone_ = 3;
            } else if (input.pressed & SCE_CTRL_CROSS) {
                cycleSortMode();
            }
            return;
        }

        const int total = static_cast<int>(gridItems_.size());
        const int cols = 5;
        if (total > 0) {
            if (input.navDown && gridFocusIdx_ + cols >= total && changeCatalogPage(false, true)) return;
            if (input.navLeft && gridFocusIdx_ == 0 && changeCatalogPage(false, false)) return;
            if (input.navRight && gridFocusIdx_ + 1 < total) ++gridFocusIdx_;
            if (input.navLeft && gridFocusIdx_ > 0) --gridFocusIdx_;
            if (input.navDown && gridFocusIdx_ + cols < total) gridFocusIdx_ += cols;
            if (input.navUp) {
                if (gridFocusIdx_ - cols >= 0) {
                    gridFocusIdx_ -= cols;
                } else if (isExplore) {
                    exploreFocusZone_ = 2; // Up from Row 0 -> Sort pill
                } else {
                    gridToolbarFocused_ = true;
                    if (isPortsTab()) {
                        gridToolbarIdx_ = kPortsChipCount + portsGenreFocusIdx_;
                        revealGenre(portsGenreScrollX_, portsGenreFocusIdx_);
                    } else {
                        const int activeChip = activeTab_ == static_cast<int>(TopTab::Emulators)
                            ? emuSubFilter_ : utilitiesSubFilter_;
                        gridToolbarIdx_ = ((gridFocusIdx_ % cols) >= 3) ? gridChipCount_ : activeChip;
                    }
                }
            }
            if (input.pressed & SCE_CTRL_CROSS) {
                openGameHub(gridItems_[static_cast<size_t>(gridFocusIdx_)]);
            }
        } else if (input.navUp) {
            if (isExplore) exploreFocusZone_ = 2;
            else {
                gridToolbarFocused_ = true;
                if (isPortsTab()) {
                    gridToolbarIdx_ = kPortsChipCount + portsGenreFocusIdx_;
                    revealGenre(portsGenreScrollX_, portsGenreFocusIdx_);
                }
            }
        }
        return;
    }

    // 9) Home Browse Carousels & Bento navigation
    const auto& curRow = getRowVector(focusedRow_);
    if (input.navRight && focusedCol_ + 1 < static_cast<int>(curRow.size())) {
        ++focusedCol_;
    } else if (input.navLeft && focusedCol_ > 0) {
        --focusedCol_;
    } else if (input.navDown && focusedRow_ + 1 < kHomeRowCount) {
        ++focusedRow_;
        const auto& nextR = getRowVector(focusedRow_);
        focusedCol_ = std::min(focusedCol_, std::max(0, static_cast<int>(nextR.size()) - 1));
    } else if (input.navUp && focusedRow_ > 0) {
        --focusedRow_;
        const auto& prevR = getRowVector(focusedRow_);
        focusedCol_ = std::min(focusedCol_, std::max(0, static_cast<int>(prevR.size()) - 1));
    } else if (input.pressed & SCE_CTRL_CROSS) {
        if (const CatalogEntry* entry = getFocusedBrowseEntry()) {
            openGameHub(*entry);
        }
    }
}

void PS5StoreUI::prefetchNearbyCovers() {
    if (hubOpen_) return;

    // Only run prefetch when focus/view/catalog actually changes (zero per-frame mutex/string overhead!)
    uint64_t sig = static_cast<uint64_t>(activeTab_ & 0xF);
    sig = (sig << 8) ^ static_cast<uint64_t>(focusedRow_ & 0xFF);
    sig = (sig << 12) ^ static_cast<uint64_t>(focusedCol_ & 0xFFF);
    sig = (sig << 12) ^ static_cast<uint64_t>(gridFocusIdx_ & 0xFFF);
    sig = (sig << 10) ^ static_cast<uint64_t>(searchFocusIdx_ & 0x3FF);
    sig = (sig << 8) ^ static_cast<uint64_t>(favFocusIdx_ & 0xFF);
    sig ^= (static_cast<uint64_t>(lastSyncGen_) << 40);
    sig ^= (static_cast<uint64_t>(searchOpen_ ? 1 : 0) << 56);
    sig ^= (static_cast<uint64_t>(favoritesOpen_ ? 1 : 0) << 57);
    sig ^= (static_cast<uint64_t>(portsSubFilter_ + utilitiesSubFilter_ * 4 + static_cast<int>(sortMode_) * 16) << 48);
    if (sig == lastPrefetchSig_) return;
    lastPrefetchSig_ = sig;

    auto prefRange = [&](const std::vector<CatalogEntry>& list, int focusIdx) {
        const int cols = 5;
        const int curRow = focusIdx / cols;
        const int startRow = std::max(0, curRow - 1);
        const int endRow = curRow + 3;
        const size_t startIdx = static_cast<size_t>(startRow * cols);
        const size_t endIdx = std::min(list.size(), static_cast<size_t>((endRow + 1) * cols));
        for (size_t i = startIdx; i < endIdx; ++i) {
            textures_.prefetchTexture(list[i].coverCacheKey(), list[i].coverUrl, true);
        }
    };

    if (searchOpen_) { prefRange(searchResults_, searchFocusIdx_); return; }
    if (favoritesOpen_) { prefRange(favoriteItems_, favFocusIdx_); return; }
    if (activeTab_ >= static_cast<int>(TopTab::Ports)) { prefRange(gridItems_, gridFocusIdx_); return; }

    for (int r = std::max(0, focusedRow_ - 1); r <= std::min(kHomeRowCount - 1, focusedRow_ + 1); ++r) {
        const auto& items = getRowVector(r);
        if (items.empty()) continue;
        const int centerCol = (r == focusedRow_) ? focusedCol_ : 0;
        const int lo = std::max(0, centerCol - 4);
        const int hi = std::min(static_cast<int>(items.size()) - 1, centerCol + 8);
        for (int c = lo; c <= hi; ++c) {
            const auto& e = items[static_cast<size_t>(c)];
            textures_.prefetchTexture(e.coverCacheKey(), e.coverUrl, true);
            if ((r == 0 || (r == focusedRow_ && std::abs(c - centerCol) <= 2)) && !e.backdropUrl.empty()) {
                textures_.prefetchTexture(e.id + "_bg", e.backdropUrl, false);
            }
        }
    }
}

void PS5StoreUI::update(float dt, const InputState& input) {
    pollErrorReport();
    videoTrailer_.finishStopIfReady();
    lastDt_ = clampf(dt, 0.001f, 0.05f);
    updateSystemInfo(lastDt_);
    updateImeDialog();

    // Surface async worker notifications (BGDL handoff / plugin install / async uninstall / errors)
    std::string asyncMsg;
    if (bgdl_.popAsyncNotification(asyncMsg)) {
        showToast(I18n::tr("PS Vita Hub", "PS Vita Hub"), asyncMsg);
        syncInstalledFlags();
    }
    BgdlManager::DownloadFailureInfo dlFail;
    if (bgdl_.popDownloadFailure(dlFail)) {
        dlErrorInfo_ = std::move(dlFail);
        dlErrorModalOpen_ = true;
    }
    const uint32_t instVer = bgdl_.installedCacheVersion();
    if (instVer != lastInstalledCacheVer_) {
        lastInstalledCacheVer_ = instVer;
        refreshActiveConfigPlugins();
        syncInstalledFlags();
        const bool prevReq = rebootStatus_.rebootRequired;
        rebootStatus_ = RebootTracker::evaluate();
        if (!prevReq && rebootStatus_.rebootRequired && !pluginModalOpen_) {
            rebootModalOpen_ = true;
            rebootModalFocus_ = 0;
        }
    }

    // Notify once if a newer GitHub Release of PS Vita Hub is detected
    if (!notifiedAppUpdate_) {
        SelfUpdateStatus ust = updater_.status();
        if (ust.state == SelfUpdateState::UpdateAvailable) {
            notifiedAppUpdate_ = true;
            showToast(I18n::tr("Actualización disponible", "Update available"),
                      ust.latestVersion + I18n::tr(" — Pulsa SELECT para instalar", " — Press SELECT to install"));
        }
    }

    CatalogStatus st = catalogs_.status();
    if (!hubOpen_ && st.synced && st.syncGeneration != lastSyncGen_) {
        lastSyncGen_ = st.syncGeneration;
        bgdl_.refreshInstalledCache();
        refreshRowsFromCatalog();

        // Automatically download all missing covers on boot, on differential updates, or on forced refresh!
        const bool forceNow = pendingForceCoverRefresh_;
        pendingForceCoverRefresh_ = false;
        if (!forceNow) {
            coverToastShownForBatch_ = false;
            textures_.seedBackgroundCatalogPrefetch(catalogs_.getAllCoverPairs(), false);
        }
        if (st.isManualSync) {
            syncDoneFlashTimer_ = 2.6f;
        }
    }
    if (syncDoneFlashTimer_ > 0.0f) {
        syncDoneFlashTimer_ = std::max(0.0f, syncDoneFlashTimer_ - lastDt_);
    }

    // Animated PS5 Cover-Caching Toast state machine:
    // SlideIn (260ms) -> Visible (3.5s active / 1.5s at 100%) -> FoldOut (260ms toward Downloads icon)
    const CoverPrefetchProgress cp = textures_.getBackgroundPrefetchProgress();
    if (cp.active && cp.total > 0) {
        wasCoverPrefetchActive_ = true;
        if (!coverToastShownForBatch_ && bootSplashAlpha_ < 0.25f) {
            coverToastShownForBatch_ = true;
            coverToastIsDone_ = false;
            coverToastPhase_ = CoverToastPhase::SlideIn;
            coverToastTimer_ = 0.0f;
        }
    } else if (wasCoverPrefetchActive_) {
        wasCoverPrefetchActive_ = false;
        coverToastShownForBatch_ = false;
        coverToastIsDone_ = true;
        coverToastPhase_ = CoverToastPhase::SlideIn;
        coverToastTimer_ = 0.0f;
    }

    constexpr float kCoverAnimSec = 0.26f;
    if (coverToastPhase_ == CoverToastPhase::SlideIn) {
        coverToastTimer_ += lastDt_;
        if (coverToastTimer_ >= kCoverAnimSec) {
            coverToastPhase_ = CoverToastPhase::Visible;
            coverToastTimer_ = 0.0f;
        }
    } else if (coverToastPhase_ == CoverToastPhase::Visible) {
        coverToastTimer_ += lastDt_;
        const float holdDuration = coverToastIsDone_ ? 1.5f : 3.5f;
        if (coverToastTimer_ >= holdDuration) {
            coverToastPhase_ = CoverToastPhase::FoldOut;
            coverToastTimer_ = 0.0f;
        }
    } else if (coverToastPhase_ == CoverToastPhase::FoldOut) {
        coverToastTimer_ += lastDt_;
        if (coverToastTimer_ >= kCoverAnimSec) {
            coverToastPhase_ = CoverToastPhase::Hidden;
            coverToastTimer_ = 0.0f;
            coverToastIsDone_ = false;
        }
    }

    // Fast boot splash fade-out (instant when loading from local disk cache!)
    bootSplashTimer_ += lastDt_;
    const bool readyToReveal = (st.synced && bootSplashTimer_ >= 0.35f) || (bootSplashTimer_ >= 1.6f);
    if (readyToReveal && bootSplashAlpha_ > 0.0f) {
        bootSplashAlpha_ = std::max(0.0f, bootSplashAlpha_ - lastDt_ * 3.0f);
        if (bootSplashAlpha_ <= 0.005f) {
            bootSplashAlpha_ = 0.0f;
            renderer_.releaseBootSplashTexture();
        }
    }

    if (bootSplashAlpha_ < 0.35f) {
        handleInput(input);
    }
    handleTouchGestures(lastDt_);

    if (hubOpen_) {
        if (hubTrailerVideoId_.empty()) {
            std::string foundVid = trailers_.getCachedVideoId(hubEntry_.id);
            if (!foundVid.empty()) {
                hubTrailerVideoId_ = foundVid;
                const std::string thumbnailKey = "yt_" + foundVid;
                textures_.addForegroundTexture(thumbnailKey);
                textures_.prefetchTexture(thumbnailKey, TrailerManager::thumbnailUrl(foundVid), false);
            }
        }
        ReviewSubmitStatus rst = reviews_.pollSubmitStatus();
        if (rst.done) {
            showToast(rst.ok ? I18n::tr("Valoración", "Review") : I18n::tr("Error", "Error"), rst.message);
            if (rst.ok && rst.itemId == hubEntry_.id) reviewDraftComment_.clear();
        }
    }

    prefetchNearbyCovers();

    std::string curId;
    if (activeTab_ < static_cast<int>(TopTab::Ports)) {
        if (const CatalogEntry* e = getFocusedBrowseEntry()) curId = e->id;
    } else if (!gridItems_.empty() && gridFocusIdx_ < static_cast<int>(gridItems_.size())) {
        curId = gridItems_[static_cast<size_t>(gridFocusIdx_)].id;
    }
    if (curId != lastFocusedId_) {
        lastFocusedId_ = curId;
        focusedTileScale_ = 1.0f;
    }
    const float smooth = expSmoothAlpha(lastDt_, 14.0f);
    focusedTileScale_ = lerpf(focusedTileScale_, 1.055f, smooth);

    hubAnim_ = lerpf(hubAnim_, hubOpen_ ? 1.0f : 0.0f, smooth);
    drawerAnim_ = lerpf(drawerAnim_, drawerOpen_ ? 1.0f : 0.0f, expSmoothAlpha(lastDt_, 15.0f));

    // Smooth 60 FPS modal transitions (~200 ms linear progress -> ease-out cubic in render)
    constexpr float kModalSpeed = 1.0f / 0.20f;
    hubTrailerModalAnim_ = std::clamp(hubTrailerModalAnim_ + (hubTrailerFullscreen_ ? lastDt_ : -lastDt_) * kModalSpeed, 0.0f, 1.0f);
    if (hubTrailerPendingStop_ && !hubTrailerFullscreen_ && hubTrailerModalAnim_ <= 0.001f) {
        hubTrailerPendingStop_ = false;
        videoTrailer_.requestStop();
        hubVideoStartedForId_ = false;
    }
    if (hubFullscreenMediaIdx_ >= 0) {
        hubLastFullscreenMediaIdx_ = hubFullscreenMediaIdx_;
    }
    hubImgModalAnim_ = std::clamp(hubImgModalAnim_ + ((hubFullscreenMediaIdx_ >= 0) ? lastDt_ : -lastDt_) * kModalSpeed, 0.0f, 1.0f);
    reviewsModalAnim_ = std::clamp(reviewsModalAnim_ + (reviewsModalOpen_ ? lastDt_ : -lastDt_) * kModalSpeed, 0.0f, 1.0f);

    // Dynamic Ken Burns slideshow progression inside Game Hub
    if (hubOpen_) {
        hubKenBurnsTime_ += lastDt_;
        if (hubCrossfadeTimer_ > 0.0f) {
            hubCrossfadeTimer_ = std::max(0.0f, hubCrossfadeTimer_ - lastDt_);
        }
        if (hubGalleryUrls_.size() > 1) {
            hubSlideTimer_ += lastDt_;
            if (hubSlideTimer_ >= kHubSlideDuration) {
                advanceHubSlide(+1);
            }
        }
    }

    if (ctaAnimTimer_ >= 0.0f) {
        ctaAnimTimer_ += lastDt_;
        if (ctaAnimTimer_ >= 0.28f) ctaAnimTimer_ = -1.0f;
    }
    if (ctaConfirmTimer_ > 0.0f) {
        ctaConfirmTimer_ = std::max(0.0f, ctaConfirmTimer_ - lastDt_);
    }
    if (toastTimer_ > 0.0f) {
        toastTimer_ = std::max(0.0f, toastTimer_ - lastDt_);
    }

    const CatalogEntry* ambientSrc = hubOpen_ ? &hubEntry_ : getFocusedBrowseEntry();
    if (!ambientSrc && activeTab_ >= static_cast<int>(TopTab::Ports) &&
        !gridItems_.empty() && gridFocusIdx_ < static_cast<int>(gridItems_.size())) {
        ambientSrc = &gridItems_[static_cast<size_t>(gridFocusIdx_)];
    }
    if (ambientSrc) {
        Color c1, c2, c3;
        PS5Renderer::computeDeterministicPalette(ambientSrc->id, c1, c2, c3);
        textures_.requestTexture(ambientSrc->coverCacheKey(), ambientSrc->coverUrl, true, &c1, &c2);
        renderer_.setAmbientTarget(c1, c2);
    }
}

void PS5StoreUI::renderCoverCard(const CatalogEntry& entry, float x, float y, float w, float h,
                                 bool focused, float focusScale, bool overlayMeta, bool useBackdrop) {
    Color c1, c2, c3;
    PS5Renderer::computeDeterministicPalette(entry.id, c1, c2, c3);

    GLuint texId = 0;
    if (useBackdrop && !entry.backdropUrl.empty()) {
        texId = textures_.requestTexture(entry.id + "_bg", entry.backdropUrl, false, &c1, &c2);
    }
    if (texId == 0) {
        texId = textures_.requestTexture(entry.coverCacheKey(), entry.coverUrl, true, &c1, &c2);
    }

    const float scale = focused ? focusScale : 1.0f;
    const float drawW = w * scale;
    const float drawH = h * scale;
    const float dx = x - (drawW - w) * 0.5f;
    const float dy = y - (drawH - h) * 0.5f;
    const float brightness = focused ? 1.0f : 0.85f;

    if (focused) {
        renderer_.drawPS5DoubleFocusRing(dx, dy, drawW, drawH, kTileRadius, renderer_.elapsedTime());
    }

    if (texId != 0) {
        renderer_.drawRoundedImage(texId, dx, dy, drawW, drawH, kTileRadius,
                                   {brightness, brightness, brightness, 1.0f});
    } else {
        uint32_t seed = 0;
        for (unsigned char ch : entry.id) seed = seed * 31u + ch;
        renderer_.drawProceduralCover(dx, dy, drawW, drawH, kTileRadius,
                                      c1, c2, c3, seed, brightness);
    }

    // Subtle dark gradient scrim at bottom of card for crisp +20% scaled PS5 Store metadata
    if (overlayMeta) {
        const float scrimH = std::min(drawH * 0.62f, 76.0f);
        renderer_.pushScissor(dx, dy, drawW, drawH);
        renderer_.drawGradientRectV(dx, dy + drawH - scrimH, drawW, scrimH,
                                    Color::hex(0x04070e, 0.0f), Color::hex(0x04070e, 0.92f));
        const float padX = 10.0f;
        const float titleSize = (drawH >= 200.0f || focused) ? 20.0f : 17.5f;
        const float metaSize = (drawH >= 200.0f || focused) ? 15.0f : 13.5f;
        renderer_.drawTextTruncated(entry.title, dx + padX, dy + drawH - 46.0f, drawW - padX * 2.0f,
                                    FontWeight::Bold, titleSize, Color::hex(0xffffff));

        std::string sub = entry.sizeLabel;
        if (!entry.version.empty()) sub += "  •  v" + entry.version;
        renderer_.drawTextTruncated(sub, dx + padX, dy + drawH - 22.0f, drawW - padX * 2.0f,
                                    FontWeight::Medium, metaSize, Color::hex(0xcbd5e1, 0.94f));
        renderer_.popScissor();
    }

    // Top-left Update Available badge ("Actualización vX.XX" / "Update vX.XX")
    if (entry.hasUpdate) {
        std::string upText = std::string(I18n::tr("Act. v", "Upd. v")) + entry.version;
        const float bw = renderer_.measureText(upText, FontWeight::Bold, 10.5f) + 14.0f;
        renderer_.drawRoundedRect(dx + 7.0f, dy + 7.0f, bw, 19.0f, 9.5f, Color::hex(0x0070d1, 0.94f));
        renderer_.drawRoundedRectOutline(dx + 7.0f, dy + 7.0f, bw, 19.0f, 9.5f, 1.0f, Color::hex(0x7dd3fc, 0.85f));
        renderer_.drawText(upText, dx + 14.0f, dy + 10.0f, FontWeight::Bold, 10.5f, Color::hex(0xffffff));
    } else if (entry.platform == PlatformKind::Plugin) {
        const char* pLbl = "PLUGIN";
        const float bw = renderer_.measureText(pLbl, FontWeight::Bold, 10.0f) + 12.0f;
        renderer_.drawRoundedRect(dx + 7.0f, dy + 7.0f, bw, 18.0f, 5.0f, Color::hex(0xd97706, 0.88f));
        renderer_.drawText(pLbl, dx + 13.0f, dy + 10.0f, FontWeight::Bold, 10.0f, Color::hex(0xffffff));
    }

    // Installed check indicator (top-right corner so bottom-left metadata stays unobstructed)
    if (entry.isInstalled) {
        const float cx = dx + drawW - 15.0f;
        const float cy = dy + 15.0f;
        renderer_.drawCircle(cx, cy, 9.5f, Color::hex(0x10b981, 0.95f), 16);
        renderer_.drawCheckIcon(cx, cy, 11.0f, Color::hex(0xffffff, 1.0f));
    }
}

void PS5StoreUI::renderTopBar() {
    renderer_.drawGradientRectV(0.0f, 0.0f, SCREEN_W, kTopBarH + 8.0f,
                                Color::hex(0x070a10, 0.95f), Color::hex(0x070a10, 0.25f));

    // Row 1 (y=6..38): Top-left PlayStation Blue Bag + "PS Vita Hub" & top-right system/action icons
    renderer_.drawPSStoreBagIcon(kSidePad, 7.0f, 26.0f, Color::hex(0x0070d1));
    renderer_.drawText("PS Vita Hub", kSidePad + 32.0f, 9.0f, FontWeight::Bold, 21.0f, Color::hex(0xffffff));

    // Row 2 (y=42..74): Scaled PS5 Store navigation tabs (6 tabs including Emulators)
    float tabX = kSidePad;
    const float tabY = 42.0f;
    const float tabH = 31.0f;
    for (int i = 0; i < kTopTabCount; ++i) {
        const bool active = (i == activeTab_);
        const char* lbl = tabLabel(i);
        const FontWeight w = active ? FontWeight::Bold : FontWeight::Medium;
        const float tw = renderer_.measureText(lbl, w, 20.0f);
        const float boxW = tw + 18.0f;

        if (active) {
            renderer_.drawRoundedRect(tabX, tabY, boxW, tabH, 4.0f, Color::hex(0xffffff, 0.09f));
            renderer_.drawRoundedRectOutline(tabX, tabY, boxW, tabH, 4.0f, 1.2f, Color::hex(0xffffff, 0.94f));
        }
        renderer_.drawText(lbl, tabX + 9.0f, tabY + 5.0f, w, 20.0f,
                           active ? Color::hex(0xffffff) : Color::hex(0xffffff, 0.64f));

        topTabRects_[i] = {tabX - 2.0f, tabY - 3.0f, boxW + 4.0f, tabH + 6.0f};
        tabX += boxW + 8.0f;
    }

    // Top-right cluster cleanly aligned on Row 1 (zero overlap with 22px tabs on Row 2!)
    const float btnCy = 22.0f;
    const float clkX = SCREEN_W - kSidePad;
    renderer_.drawText(clockText_, clkX, 11.0f, FontWeight::Light, 21.0f, Color::hex(0xffffff, 0.96f), 1.0f);

    const float optCx = clkX - 80.0f;
    topOptionsRect_ = {optCx - 20.0f, btnCy - 20.0f, 40.0f, 40.0f};
    renderer_.drawCircle(optCx, btnCy, 16.0f, Color::hex(0xffffff, topOptionsOpen_ ? 1.0f : 0.12f), 24);
    renderer_.drawCircleOutline(optCx, btnCy, 16.0f, 1.0f, Color::hex(0xffffff, 0.18f), 24);
    renderer_.drawMoreDotsIcon(optCx, btnCy, 16.0f,
                               topOptionsOpen_ ? Color::hex(0x070a10) : Color::hex(0xffffff));

    const float dlCx = optCx - 42.0f;
    topDlCenterX_ = dlCx;
    topDlCenterY_ = btnCy;
    topDownloadsRect_ = {dlCx - 20.0f, btnCy - 20.0f, 40.0f, 40.0f};
    renderer_.drawCircle(dlCx, btnCy, 16.0f, Color::hex(0xffffff, drawerOpen_ ? 1.0f : 0.12f), 24);
    renderer_.drawCircleOutline(dlCx, btnCy, 16.0f, 1.0f, Color::hex(0xffffff, 0.18f), 24);
    renderer_.drawDownloadIcon(dlCx, btnCy, 16.0f,
                               drawerOpen_ ? Color::hex(0x070a10) : Color::hex(0xffffff));

    int activeDlCount = 0;
    {
        const auto tasks = bgdl_.getTasksSnapshot();
        for (const auto& t : tasks) {
            if (t.state != TaskState::Completed && t.state != TaskState::Failed) ++activeDlCount;
        }
    }
    const CoverPrefetchProgress cpTop = textures_.getBackgroundPrefetchProgress();
    const bool coversActiveTop = cpTop.active && cpTop.total > 0;

    if (activeDlCount > 0) {
        const float prog = bgdl_.overallActiveProgress();
        const float startA = -1.5707963f;
        const float endA = startA + std::max(0.15f, prog) * 6.2831853f;
        renderer_.drawArc(dlCx, btnCy, 17.0f, 2.2f, startA, endA, Color::hex(0x0070d1), 28);
        renderer_.drawCircle(dlCx + 12.0f, btnCy - 11.0f, 8.5f, Color::hex(0x0070d1), 16);
        renderer_.drawCircleOutline(dlCx + 12.0f, btnCy - 11.0f, 9.0f, 1.4f, Color::hex(0x070a10), 16);
        renderer_.drawText(std::to_string(std::min(99, activeDlCount)), dlCx + 12.0f, btnCy - 17.0f,
                           FontWeight::Bold, 11.0f, Color::hex(0xffffff), 0.5f);
    } else if (coversActiveTop) {
        // Discreet circular progress arc + pulsing active dot on Downloads icon while caching covers
        const float prog = clampf(static_cast<float>(cpTop.percent) / 100.0f, 0.08f, 1.0f);
        const float startA = -1.5707963f;
        const float endA = startA + prog * 6.2831853f;
        const Color ringCol = cpTop.paused ? Color::hex(0xfbbf24) : Color::hex(0x38bdf8);
        renderer_.drawArc(dlCx, btnCy, 17.0f, 2.2f, startA, endA, ringCol, 28);
        const float pulse = 0.65f + 0.35f * std::sin(renderer_.elapsedTime() * 5.0f);
        renderer_.drawCircle(dlCx + 12.0f, btnCy - 11.0f, 5.5f, ringCol.withAlpha(pulse), 14);
        renderer_.drawCircleOutline(dlCx + 12.0f, btnCy - 11.0f, 6.0f, 1.3f, Color::hex(0x070a10), 14);
    }

    const float favCx = dlCx - 42.0f;
    topFavRect_ = {favCx - 22.0f, 0.0f, 44.0f, 44.0f};
    renderer_.drawCircle(favCx, btnCy, 16.0f, Color::hex(0xffffff, favoritesOpen_ ? 1.0f : 0.12f), 24);
    renderer_.drawCircleOutline(favCx, btnCy, 16.0f, 1.0f, Color::hex(0xffffff, 0.18f), 24);
    renderer_.drawHeartIcon(favCx, btnCy, 16.0f,
                            favoritesOpen_ ? Color::hex(0xef4444) : Color::hex(0xffffff),
                            favoritesOpen_ || catalogs_.favoritesCount() > 0);

    const float searchCx = favCx - 42.0f;
    topSearchRect_ = {searchCx - 20.0f, btnCy - 20.0f, 40.0f, 40.0f};
    renderer_.drawCircle(searchCx, btnCy, 16.0f, Color::hex(0xffffff, searchOpen_ ? 1.0f : 0.12f), 24);
    renderer_.drawCircleOutline(searchCx, btnCy, 16.0f, 1.0f, Color::hex(0xffffff, 0.18f), 24);
    renderer_.drawSearchIcon(searchCx, btnCy, 16.0f,
                             searchOpen_ ? Color::hex(0x070a10) : Color::hex(0xffffff));

    const std::string ux0Str = "ux0: " + ux0FreeText_;
    const float ux0W = renderer_.measureText(ux0Str, FontWeight::Medium, 15.0f) + 22.0f;
    const float ux0X = searchCx - 26.0f - ux0W;
    renderer_.drawRoundedRect(ux0X, 8.0f, ux0W, 28.0f, 14.0f, Color::hex(0xffffff, 0.09f));
    renderer_.drawText("ux0:", ux0X + 10.0f, 14.0f, FontWeight::Regular, 15.0f, Color::hex(0x94a3b8));
    renderer_.drawText(ux0FreeText_, ux0X + 44.0f, 14.0f, FontWeight::Bold, 15.0f, Color::hex(0xffffff));
}

void PS5StoreUI::renderTopOptionsPopover() {
    if (!topOptionsOpen_) return;

    const float popW = 342.0f;
    const float popH = 414.0f;
    const float popX = SCREEN_W - kSidePad - popW;
    const float popY = kTopBarH + 4.0f;

    renderer_.drawRoundedRect(popX, popY, popW, popH, 14.0f, Color::hex(0x0e1525, 0.98f));
    renderer_.drawRoundedRectOutline(popX, popY, popW, popH, 14.0f, 1.3f, Color::hex(0xffffff, 0.22f));

    CatalogStatus cst = catalogs_.status();
    SelfUpdateStatus ust = updater_.status();
    std::string customLabel = I18n::tr("Estado de Catálogos / Fuentes", "Catalog Sources & Status");
    std::string updLabel = (ust.state == SelfUpdateState::UpdateAvailable)
        ? (std::string(I18n::tr("Actualizar PS Vita Hub -> ", "Update PS Vita Hub -> ")) + ust.latestVersion)
        : (std::string("PS Vita Hub v" APP_VERSION_STR " • ") + I18n::tr("Buscar act.", "Check update"));
    std::string favLabel = std::string(I18n::tr("Favoritos (", "Favorites (")) +
                           std::to_string(catalogs_.favoritesCount()) + ")";

    std::string items[kTopOptionsCount] = {
        std::string(I18n::tr("Música ambiente: ", "Ambient music: ")) +
            (bgm_.isMuted() ? I18n::tr("Desactivada", "Muted") : I18n::tr("Activada", "On")),
        std::string(I18n::tr("Idioma: ", "Language: ")) +
            (I18n::isSpanish() ? "Español (ES)" : "English (EN)"),
        I18n::tr("Sincronizar catálogo y portadas", "Sync catalog & covers"),
        I18n::tr("Auditoría de plugins taiHEN", "taiHEN plugins audit"),
        customLabel,
        updLabel,
        I18n::tr("Almacenamiento y limpieza", "Storage & Cleanup"),
        I18n::tr("Agradecimientos", "Credits & Acknowledgments"),
        I18n::tr("Aviso Legal / Disclaimer", "Legal Disclaimer"),
        favLabel,
        I18n::tr("Reportar error en GitHub", "Report issue on GitHub")
    };

    for (int i = 0; i < kTopOptionsCount; ++i) {
        const bool sel = (i == topOptionsIdx_);
        const float oy = popY + 8.0f + i * 36.0f;
        topOptionsItemRects_[i] = {popX + 8.0f, oy, popW - 16.0f, 33.0f};
        if (sel) {
            renderer_.drawRoundedRect(topOptionsItemRects_[i].x, topOptionsItemRects_[i].y,
                                      topOptionsItemRects_[i].w, topOptionsItemRects_[i].h, 9.0f, Color::hex(0xffffff));
        }
        if (i == 0) {
            renderer_.drawSpeakerIcon(popX + 24.0f, oy + 18.0f, 15.0f,
                                      sel ? Color::hex(0x070a10) : Color::hex(0x38bdf8), bgm_.isMuted());
            renderer_.drawTextTruncated(items[i], popX + 40.0f, oy + 9.0f, popW - 52.0f,
                                        sel ? FontWeight::Bold : FontWeight::Medium, 14.0f,
                                        sel ? Color::hex(0x070a10) : Color::hex(0xf1f5f9));
        } else if (i == 9) {
            renderer_.drawHeartIcon(popX + 24.0f, oy + 18.0f, 14.0f,
                                    sel ? Color::hex(0xef4444) : Color::hex(0xf87171), true);
            renderer_.drawTextTruncated(items[i], popX + 40.0f, oy + 9.0f, popW - 52.0f,
                                        sel ? FontWeight::Bold : FontWeight::Medium, 14.0f,
                                        sel ? Color::hex(0x070a10) : Color::hex(0xfca5a5));
        } else {
            const Color txCol = sel ? Color::hex(0x070a10)
                : ((i == 5 && ust.state == SelfUpdateState::UpdateAvailable) ? Color::hex(0x7dd3fc)
                   : (i == 6 ? Color::hex(0x6ee7b7)
                   : (i == 7 ? Color::hex(0xfde68a)
                   : (i == 8 ? Color::hex(0x93c5fd) : Color::hex(0xf1f5f9)))));
            renderer_.drawTextTruncated(items[i], popX + 18.0f, oy + 9.0f, popW - 36.0f,
                                        sel ? FontWeight::Bold : FontWeight::Medium, 14.0f, txCol);
        }
    }
}

void PS5StoreUI::renderCreditsModal() {
    if (!creditsModalOpen_) return;

    renderer_.drawRect(0.0f, 0.0f, SCREEN_W, SCREEN_H, Color::hex(0x04070e, 0.84f));
    const float mw = 720.0f;
    const float mh = 472.0f;
    const float mx = (SCREEN_W - mw) * 0.5f;
    const float my = (SCREEN_H - mh) * 0.5f;

    renderer_.drawRoundedRect(mx, my, mw, mh, 18.0f, Color::hex(0x0f172a, 0.98f));
    renderer_.drawRoundedRectOutline(mx, my, mw, mh, 18.0f, 1.5f, Color::hex(0x38bdf8, 0.50f));

    renderer_.drawText(I18n::tr("Agradecimientos y Licencias", "Credits & Acknowledgments"),
                       mx + 26.0f, my + 18.0f, FontWeight::Bold, 22.0f, Color::hex(0xffffff));
    renderer_.drawText("PS Vita Hub v" APP_VERSION_STR,
                       mx + 26.0f, my + 46.0f, FontWeight::Medium, 13.0f, Color::hex(0x7dd3fc));

    struct CreditRow {
        const char* name;
        const char* desc;
        uint32_t accent;
    };
    static const CreditRow kCredits[6] = {
        {"VegettoSan — PSVitaAlive", "github.com/VegettoSan/PSVitaAlive  •  CATALOG_LICENSE.md", 0x38bdf8},
        {"Rinnegatamante — VitaDB", "vitadb.rinnegatamante.it  •  VitaDB Homebrew & Ports API", 0x10b981},
        {"josephinoo — VitaForge", "github.com/josephinoo/vitaForge  •  VitaForge Catalog Format", 0x22d3ee},
        {"Team ONElua — AutoPlugin II", "github.com/ONElua/AutoPlugin2  •  taiHEN Plugin Ecosystem", 0xf59e0b},
        {"Libretro Team — RetroArch & Cores", "libretro.com  •  Multi-system Emulation & Homebrew Cores", 0xa855f7},
        {"Comunidad PS Vita & VitaSDK / VitaGL", "HENkaku / taiHEN / VitaSDK / VitaGL / BearSSL Contributors", 0xec4899}
    };

    float y = my + 74.0f;
    for (int i = 0; i < 6; ++i) {
        renderer_.drawRoundedRect(mx + 24.0f, y, mw - 48.0f, 52.0f, 11.0f, Color::hex(0xffffff, 0.06f));
        renderer_.drawRoundedRect(mx + 24.0f, y, 5.0f, 52.0f, 2.5f, Color::hex(kCredits[i].accent, 0.95f));
        renderer_.drawText(kCredits[i].name, mx + 40.0f, y + 7.0f, FontWeight::Bold, 15.0f, Color::hex(0xffffff));
        renderer_.drawTextTruncated(kCredits[i].desc, mx + 40.0f, y + 28.0f, mw - 80.0f,
                                    FontWeight::Regular, 12.0f, Color::hex(0xcbd5e1));
        y += 58.0f;
    }

    creditsCloseRect_ = {mx + mw - 146.0f, my + mh - 42.0f, 122.0f, 32.0f};
    renderer_.drawRoundedRect(creditsCloseRect_.x, creditsCloseRect_.y, creditsCloseRect_.w, creditsCloseRect_.h,
                              16.0f, Color::hex(0xffffff));
    renderer_.drawText(I18n::tr("Cerrar", "Close"),
                       creditsCloseRect_.x + 61.0f, creditsCloseRect_.y + 8.0f,
                       FontWeight::Bold, 14.0f, Color::hex(0x070a10), 0.5f);
}

void PS5StoreUI::renderLegalModal() {
    if (!legalModalOpen_) return;

    renderer_.drawRect(0.0f, 0.0f, SCREEN_W, SCREEN_H, Color::hex(0x04070e, 0.88f));
    const float mw = 760.0f;
    const float mh = 430.0f;
    const float mx = (SCREEN_W - mw) * 0.5f;
    const float my = (SCREEN_H - mh) * 0.5f;

    // Material 3 Expressive elevated surface
    renderer_.drawRoundedRect(mx, my, mw, mh, 24.0f, Color::hex(0x111827, 0.99f));
    renderer_.drawRoundedRectOutline(mx, my, mw, mh, 24.0f, 1.5f, Color::hex(0x38bdf8, 0.55f));

    // Top badge + title
    renderer_.drawRoundedRect(mx + 28.0f, my + 22.0f, 148.0f, 24.0f, 12.0f, Color::hex(0x0284c7, 0.28f));
    renderer_.drawText("PS VITA HUB v" APP_VERSION_STR, mx + 102.0f, my + 27.0f,
                       FontWeight::Bold, 11.5f, Color::hex(0x7dd3fc), 0.5f);

    renderer_.drawText(I18n::tr("Aviso Legal y Condiciones de Uso", "Legal Notice & Terms of Use"),
                       mx + 28.0f, my + 54.0f, FontWeight::Bold, 23.0f, Color::hex(0xffffff));

    // Content card
    const float cardX = mx + 28.0f;
    const float cardY = my + 92.0f;
    const float cardW = mw - 56.0f;
    const float cardH = 264.0f;
    renderer_.drawRoundedRect(cardX, cardY, cardW, cardH, 16.0f, Color::hex(0xffffff, 0.055f));
    renderer_.drawRoundedRect(cardX, cardY, 5.0f, cardH, 2.5f, Color::hex(0x38bdf8, 0.90f));

    const std::string p1 = I18n::tr(
        "PS Vita Hub es una aplicación gratuita, sin ánimo de lucro y de código abierto diseñada exclusivamente como cliente de exploración y gestión de software homebrew para PlayStation Vita.",
        "PS Vita Hub is a free, non-profit, open-source application designed exclusively as a browser and manager client for PlayStation Vita homebrew software.");
    const std::string p2 = I18n::tr(
        "Esta aplicación no aloja, almacena ni distribuye juegos comerciales, ROMs ni archivos protegidos por derechos de autor. Todos los índices y enlaces mostrados proceden dinámicamente de repositorios externos públicos de terceros independientes.",
        "This application does not host, store, or distribute commercial games, ROMs, or copyrighted files. All indexes and links shown are fetched dynamically from independent third-party public repositories.");
    const std::string p3 = I18n::tr(
        "El usuario es el único responsable del uso de la herramienta, de las fuentes externas que configure y de asegurarse de poseer las licencias o copias legítimas originales de cualquier software cuyos archivos complementarios utilice.",
        "The user is solely responsible for how this tool is used, for any external sources configured, and for ensuring they own legitimate original copies or licenses for any software whose companion data files they use.");

    float ty = cardY + 14.0f;
    renderer_.drawTextWrapped(p1, cardX + 20.0f, ty, cardW - 36.0f, 3, FontWeight::Regular, 14.5f,
                              Color::hex(0xf1f5f9), 1.32f);
    ty += 76.0f;
    renderer_.drawTextWrapped(p2, cardX + 20.0f, ty, cardW - 36.0f, 4, FontWeight::Regular, 14.5f,
                              Color::hex(0xe2e8f0), 1.32f);
    ty += 88.0f;
    renderer_.drawTextWrapped(p3, cardX + 20.0f, ty, cardW - 36.0f, 4, FontWeight::Regular, 14.5f,
                              Color::hex(0xcbd5e1), 1.32f);

    const float btnY = my + mh - 54.0f;
    if (legalFirstRunMode_) {
        legalExitRect_ = {mx + 28.0f, btnY, 270.0f, 38.0f};
        renderer_.drawRoundedRect(legalExitRect_.x, legalExitRect_.y, legalExitRect_.w, legalExitRect_.h,
                                  19.0f, Color::hex(0xef4444, 0.22f));
        renderer_.drawRoundedRectOutline(legalExitRect_.x, legalExitRect_.y, legalExitRect_.w, legalExitRect_.h,
                                         19.0f, 1.3f, Color::hex(0xf87171, 0.70f));
        renderer_.drawPsButtonGlyph(legalExitRect_.x + 22.0f, legalExitRect_.y + 19.0f, 18.0f, PsButton::Circle, Color::hex(0xfca5a5));
        renderer_.drawText(I18n::tr("Salir de la aplicación", "Exit application"),
                           legalExitRect_.x + 40.0f, legalExitRect_.y + 10.0f,
                           FontWeight::Bold, 14.5f, Color::hex(0xfecaca));

        legalAcceptRect_ = {mx + mw - 306.0f, btnY, 278.0f, 38.0f};
        renderer_.drawRoundedRect(legalAcceptRect_.x, legalAcceptRect_.y, legalAcceptRect_.w, legalAcceptRect_.h,
                                  19.0f, Color::hex(0xffffff));
        renderer_.drawPsButtonGlyph(legalAcceptRect_.x + 22.0f, legalAcceptRect_.y + 19.0f, 18.0f, PsButton::Cross, Color::hex(0x0284c7));
        renderer_.drawText(I18n::tr("Entendido y Aceptar", "Understood & Accept"),
                           legalAcceptRect_.x + 40.0f, legalAcceptRect_.y + 10.0f,
                           FontWeight::Bold, 14.5f, Color::hex(0x070a10));
    } else {
        legalExitRect_ = {0, 0, 0, 0};
        legalAcceptRect_ = {mx + mw - 188.0f, btnY, 160.0f, 38.0f};
        renderer_.drawRoundedRect(legalAcceptRect_.x, legalAcceptRect_.y, legalAcceptRect_.w, legalAcceptRect_.h,
                                  19.0f, Color::hex(0xffffff));
        renderer_.drawPsButtonGlyph(legalAcceptRect_.x + 22.0f, legalAcceptRect_.y + 19.0f, 18.0f, PsButton::Cross, Color::hex(0x0284c7));
        renderer_.drawText(I18n::tr("Cerrar", "Close"),
                           legalAcceptRect_.x + 42.0f, legalAcceptRect_.y + 10.0f,
                           FontWeight::Bold, 14.5f, Color::hex(0x070a10));
    }
}

void PS5StoreUI::renderReportErrorModal() {
    if (!reportModalOpen_) return;

    renderer_.drawRect(0.0f, 0.0f, SCREEN_W, SCREEN_H, Color::hex(0x04070e, 0.84f));
    const float mw = 580.0f;
    const float mh = 368.0f;
    const float mx = (SCREEN_W - mw) * 0.5f;
    const float my = (SCREEN_H - mh) * 0.5f;

    renderer_.drawRoundedRect(mx, my, mw, mh, 20.0f, Color::hex(0x111827, 0.99f));
    renderer_.drawRoundedRectOutline(mx, my, mw, mh, 20.0f, 1.5f, Color::hex(0xf87171, 0.55f));

    renderer_.drawText(I18n::tr("Reportar error", "Report issue"),
                       mx + 24.0f, my + 18.0f, FontWeight::Bold, 21.0f, Color::hex(0xffffff));
    renderer_.drawTextTruncated(reportDraft_.title + "  (" + reportDraft_.titleId + ")",
                                mx + 24.0f, my + 46.0f, mw - 48.0f, FontWeight::Medium, 13.0f, Color::hex(0x94a3b8));

    if (reportConfirming_) {
        renderer_.drawText(I18n::tr("Se publicará en GitHub Issues", "This will be public on GitHub Issues"),
                           mx + 24.0f, my + 76.0f, FontWeight::Bold, 16.0f, Color::hex(0xfbbf24));
        renderer_.drawTextTruncated(reportDraft_.errorType, mx + 24.0f, my + 104.0f, mw - 48.0f,
                                   FontWeight::Medium, 14.0f, Color::hex(0xe2e8f0));
        std::string diag = std::string("PSVitaHub v" APP_VERSION_STR);
        if (!reportCode_.empty()) diag += " • " + reportCode_;
        if (reportProgress_ >= 0) diag += " • " + std::to_string(reportProgress_) + "%";
        renderer_.drawText(diag, mx + 24.0f, my + 130.0f,
                           FontWeight::Regular, 13.0f, Color::hex(0x94a3b8));
        reportStepsRect_ = {mx + 24.0f, my + 154.0f, mw - 48.0f, 94.0f};
        renderer_.drawRoundedRect(reportStepsRect_.x, reportStepsRect_.y, reportStepsRect_.w,
                                  reportStepsRect_.h, 10.0f,
                                  reportFocus_ == 0 ? Color::hex(0x1e3a5f) : Color::hex(0x1e293b));
        renderer_.drawTextWrapped(reportSteps_.empty()
            ? I18n::tr("Añadir los pasos que llevaron al fallo", "Add the steps that led to the error")
            : reportSteps_, mx + 38.0f, my + 167.0f, mw - 76.0f, 4,
            FontWeight::Medium, 13.5f, Color::hex(0xffffff), 1.2f);
        renderer_.drawText(I18n::tr("Revisa el texto antes de publicar.", "Review your text before publishing."),
                           mx + 24.0f, my + 266.0f, FontWeight::Regular, 13.0f, Color::hex(0x94a3b8));
        reportSendRect_ = {mx + 24.0f, my + mh - 49.0f, 230.0f, 36.0f};
        reportCloseRect_ = {mx + mw - 144.0f, my + mh - 49.0f, 120.0f, 36.0f};
        renderer_.drawRoundedRect(reportSendRect_.x, reportSendRect_.y, reportSendRect_.w, reportSendRect_.h,
                                  18.0f, reportFocus_ == 1 ? Color::hex(0x0070d1) : Color::hex(0x1e293b));
        renderer_.drawText(I18n::tr("Publicar incidencia", "Publish issue"), mx + 40.0f, my + mh - 40.0f,
                           FontWeight::Bold, 14.0f, Color::hex(0xffffff));
        renderer_.drawText(I18n::tr("○ Cancelar", "○ Cancel"), mx + mw - 120.0f, my + mh - 40.0f,
                           FontWeight::Medium, 14.0f, Color::hex(0xe2e8f0));
        return;
    }

    const char* kLabels[5] = {
        I18n::tr("Error al descargar VPK", "VPK download error"),
        I18n::tr("Error al descargar Data Files", "Data Files download error"),
        I18n::tr("Fallo al actualizar/instalar", "Update / install failure"),
        I18n::tr("Tráiler no carga", "Trailer won't load"),
        I18n::tr("Otro fallo", "Other issue")
    };

    float y = my + 78.0f;
    for (int i = 0; i < 5; ++i) {
        const bool sel = (i == reportModalIdx_);
        reportOptionRects_[i] = {mx + 24.0f, y, mw - 48.0f, 40.0f};
        renderer_.drawRoundedRect(reportOptionRects_[i].x, reportOptionRects_[i].y,
                                  reportOptionRects_[i].w, reportOptionRects_[i].h, 11.0f,
                                  sel ? Color::hex(0xffffff) : Color::hex(0xffffff, 0.07f));
        renderer_.drawText(kLabels[i], mx + 40.0f, y + 11.0f,
                           sel ? FontWeight::Bold : FontWeight::Medium, 14.5f,
                           sel ? Color::hex(0x070a10) : Color::hex(0xf1f5f9));
        y += 46.0f;
    }

    reportCloseRect_ = {mx + mw - 144.0f, my + mh - 46.0f, 120.0f, 34.0f};
    renderer_.drawRoundedRect(reportCloseRect_.x, reportCloseRect_.y, reportCloseRect_.w, reportCloseRect_.h,
                              17.0f, Color::hex(0xffffff, 0.14f));
    renderer_.drawText(I18n::tr("○ Cancelar", "○ Cancel"),
                       reportCloseRect_.x + 60.0f, reportCloseRect_.y + 8.0f,
                       FontWeight::Bold, 13.5f, Color::hex(0xe2e8f0), 0.5f);
    renderer_.drawText(I18n::tr("✕ Revisar reporte", "✕ Review report"),
                       mx + 26.0f, my + mh - 36.0f, FontWeight::Bold, 13.5f, Color::hex(0x7dd3fc));
}

void PS5StoreUI::renderDownloadErrorModal() {
    if (!dlErrorModalOpen_) return;

    renderer_.drawRect(0.0f, 0.0f, SCREEN_W, SCREEN_H, Color::hex(0x04070e, 0.86f));
    const float mw = 640.0f;
    const float mh = 276.0f;
    const float mx = (SCREEN_W - mw) * 0.5f;
    const float my = (SCREEN_H - mh) * 0.5f;

    renderer_.drawRoundedRect(mx, my, mw, mh, 20.0f, Color::hex(0x111827, 0.99f));
    renderer_.drawRoundedRectOutline(mx, my, mw, mh, 20.0f, 1.5f, Color::hex(0xef4444, 0.65f));

    renderer_.drawText(I18n::tr("Error en la descarga / actualización", "Download / Update Error"),
                       mx + 24.0f, my + 20.0f, FontWeight::Bold, 20.0f, Color::hex(0xfca5a5));
    renderer_.drawTextTruncated(dlErrorInfo_.title + "  [" + dlErrorInfo_.titleId + "]",
                                mx + 24.0f, my + 50.0f, mw - 48.0f, FontWeight::Bold, 14.5f, Color::hex(0xffffff));

    renderer_.drawRoundedRect(mx + 24.0f, my + 82.0f, mw - 48.0f, 118.0f, 12.0f, Color::hex(0xffffff, 0.06f));
    renderer_.drawTextWrapped(dlErrorInfo_.errorDetail, mx + 38.0f, my + 94.0f, mw - 76.0f, 5,
                              FontWeight::Regular, 13.5f, Color::hex(0xe2e8f0), 1.32f);

    const float btnY = my + mh - 52.0f;
    dlErrorCloseRect_ = {mx + 24.0f, btnY, 150.0f, 38.0f};
    renderer_.drawRoundedRect(dlErrorCloseRect_.x, dlErrorCloseRect_.y, dlErrorCloseRect_.w, dlErrorCloseRect_.h,
                              19.0f, Color::hex(0xffffff, 0.14f));
    renderer_.drawPsButtonGlyph(dlErrorCloseRect_.x + 22.0f, dlErrorCloseRect_.y + 19.0f, 17.0f, PsButton::Circle, Color::hex(0xe2e8f0));
    renderer_.drawText(I18n::tr("Cerrar", "Close"), dlErrorCloseRect_.x + 42.0f, dlErrorCloseRect_.y + 10.0f,
                       FontWeight::Bold, 14.0f, Color::hex(0xf1f5f9));

    dlErrorReportRect_ = {mx + mw - 236.0f, btnY, 212.0f, 38.0f};
    renderer_.drawRoundedRect(dlErrorReportRect_.x, dlErrorReportRect_.y, dlErrorReportRect_.w, dlErrorReportRect_.h,
                              19.0f, Color::hex(0xffffff));
    renderer_.drawPsButtonGlyph(dlErrorReportRect_.x + 22.0f, dlErrorReportRect_.y + 19.0f, 17.0f, PsButton::Cross, Color::hex(0xef4444));
    renderer_.drawText(I18n::tr("Reportar error", "Report issue"), dlErrorReportRect_.x + 42.0f, dlErrorReportRect_.y + 10.0f,
                       FontWeight::Bold, 14.0f, Color::hex(0x070a10));
}

void PS5StoreUI::renderFooterBar() {
    const float y = SCREEN_H - kBottomBarH;
    renderer_.drawRect(0.0f, y, SCREEN_W, kBottomBarH, Color::rgba(10, 15, 26, 0.72f));
    renderer_.drawRect(0.0f, y, SCREEN_W, 1.0f, Color::rgba(255, 255, 255, 0.10f));

    // Left: [START] Sincronizar / Sync + [SELECT] Opciones / Options
    float lx = kSidePad;
    const float cy = y + kBottomBarH * 0.5f;

    auto drawKeyPill = [&](const char* key, const char* lbl, UiRect* outHit) {
        const float startX = lx;
        const float kw = renderer_.measureText(key, FontWeight::Bold, 11.0f) + 14.0f;
        renderer_.drawRoundedRect(lx, y + 11.0f, kw, 20.0f, 5.0f, Color::hex(0xffffff, 0.16f));
        renderer_.drawText(key, lx + kw * 0.5f, y + 14.5f, FontWeight::Bold, 11.0f, Color::hex(0xffffff), 0.5f);
        lx += kw + 7.0f;
        renderer_.drawText(lbl, lx, y + 13.5f, FontWeight::Medium, 13.5f, Color::hex(0xe2e8f0));
        lx += renderer_.measureText(lbl, FontWeight::Medium, 13.5f) + 18.0f;
        if (outHit) {
            *outHit = {startX - 6.0f, y, (lx - startX), kBottomBarH};
        }
    };

    catalogPrevRect_ = {};
    catalogNextRect_ = {};
    const bool showCatalogPages = searchOpen_ ||
        (!favoritesOpen_ && activeTab_ >= static_cast<int>(TopTab::Ports) && gridTotal_ > 0);
    if (showCatalogPages) {
        footerSyncRect_ = {};
        footerOptRect_ = {};
        const size_t total = searchOpen_ ? searchTotal_ : gridTotal_;
        const size_t offset = searchOpen_ ? searchPageOffset_ : gridPageOffset_;
        if (offset > 0) drawKeyPill("<", I18n::tr("Anterior", "Previous"), &catalogPrevRect_);
        if (offset + kMaxCatalogViewItems < total) {
            drawKeyPill(">", I18n::tr("Siguiente", "Next"), &catalogNextRect_);
        }
        const size_t first = total > 0 ? offset + 1 : 0;
        const size_t last = std::min(total, offset + kMaxCatalogViewItems);
        const std::string range = std::to_string(first) + "–" + std::to_string(last) +
            I18n::tr(" de ", " of ") + std::to_string(total);
        renderer_.drawText(range, lx, y + 13.5f, FontWeight::Medium, 13.5f, Color::hex(0xe2e8f0));
    } else {
        drawKeyPill("START", I18n::tr("Sincronizar", "Sync"), &footerSyncRect_);
        drawKeyPill("SELECT", I18n::tr("Opciones", "Options"), &footerOptRect_);
    }

    // Right: PlayStation button prompts (localized, zero technical logs)
    float x = SCREEN_W - kSidePad;
    auto drawPrompt = [&](const char* label, PsButton btn) {
        const float lw = renderer_.measureText(label, FontWeight::Medium, 13.5f);
        x -= lw;
        renderer_.drawText(label, x, y + 13.5f, FontWeight::Medium, 13.5f, Color::hex(0xe2e8f0));
        x -= 15.0f;
        renderer_.drawPsButtonGlyph(x, cy, 18.0f, btn, Color::hex(0xffffff));
        x -= 22.0f;
    };

    const char* tabLbl = I18n::tr("Pestañas", "Tabs");
    x -= renderer_.measureText(tabLbl, FontWeight::Medium, 13.5f);
    renderer_.drawText(tabLbl, x, y + 13.5f, FontWeight::Medium, 13.5f, Color::hex(0xcbd5e1));
    x -= 30.0f;
    renderer_.drawRoundedRect(x, y + 11.0f, 24.0f, 20.0f, 4.0f, Color::hex(0xffffff, 0.16f));
    renderer_.drawText("R1", x + 12.0f, y + 14.5f, FontWeight::Bold, 11.0f, Color::hex(0xffffff), 0.5f);
    x -= 28.0f;
    renderer_.drawRoundedRect(x, y + 11.0f, 24.0f, 20.0f, 4.0f, Color::hex(0xffffff, 0.16f));
    renderer_.drawText("L1", x + 12.0f, y + 14.5f, FontWeight::Bold, 11.0f, Color::hex(0xffffff), 0.5f);
    x -= 22.0f;

    drawPrompt(I18n::tr("Descargas", "Downloads"), PsButton::Square);
    drawPrompt(I18n::tr("Buscar", "Search"), PsButton::Triangle);
    drawPrompt(I18n::tr("Volver", "Back"), PsButton::Circle);
    drawPrompt(I18n::tr("Seleccionar", "Select"), PsButton::Cross);
}

void PS5StoreUI::renderHomeBrowseView(float dt) {
    browseCardHits_.clear();

    // Vertical layout anchors (+20% scaled metrics with generous safe margin above kBottomBarH)
    const float rowHeaderY[kHomeRowCount]  = {264.0f, 456.0f, 766.0f, 996.0f, 1226.0f, 1456.0f};
    const float rowContentY[kHomeRowCount] = {300.0f, 492.0f, 802.0f, 1032.0f, 1262.0f, 1492.0f};

    const float smooth = expSmoothAlpha(dt, 14.0f);
    if (!touchScrollControl_) {
        float targetScrollY = 0.0f;
        if (focusedRow_ == 1) targetScrollY = rowHeaderY[1] - 88.0f;
        else if (focusedRow_ >= 2) targetScrollY = rowHeaderY[focusedRow_] - 96.0f;
        browseScrollY_ = lerpf(browseScrollY_, targetScrollY, smooth);

        // Smooth horizontal scroll per row when navigating via D-Pad / stick
        for (int r = 0; r < kHomeRowCount; ++r) {
            const auto& items = getRowVector(r);
            float targetX = 0.0f;
            if (r == focusedRow_ && !items.empty()) {
                if (r == 0) {
                    const float stride = kWideCardW + kWideCardGap;
                    const float cx = kSidePad + focusedCol_ * stride + kWideCardW * 0.5f;
                    const float maxS = std::max(0.0f, items.size() * stride - (SCREEN_W - kSidePad * 2.0f));
                    targetX = clampf(cx - SCREEN_W * 0.38f, 0.0f, maxS);
                } else if (r == 1) {
                    const int grp = focusedCol_ / 3;
                    const int sub = focusedCol_ % 3;
                    const float gx = kSidePad + grp * kBentoGroupStride + (sub == 0 ? kBentoLarge * 0.5f : (kBentoLarge + kBentoInnerGap + kBentoSmallW * 0.5f));
                    const int totalGroups = static_cast<int>((items.size() + 2) / 3);
                    const float maxS = std::max(0.0f, totalGroups * kBentoGroupStride - (SCREEN_W - kSidePad * 2.0f));
                    targetX = clampf(gx - SCREEN_W * 0.36f, 0.0f, maxS);
                } else {
                    const float stride = kTileSize + kTileGap;
                    const float cx = kSidePad + focusedCol_ * stride + kTileSize * 0.5f;
                    const float maxS = std::max(0.0f, items.size() * stride - (SCREEN_W - kSidePad * 2.0f));
                    targetX = clampf(cx - SCREEN_W * 0.36f, 0.0f, maxS);
                }
            }
            rowScrollX_[r] = lerpf(rowScrollX_[r], targetX, smooth);
        }
    }

    // 1) Full-bleed Hero Artwork Backdrop (dynamically changes with focused Must See / row card!)
    const CatalogEntry* focused = getFocusedBrowseEntry();
    if (focused) {
        Color c1, c2, c3;
        PS5Renderer::computeDeterministicPalette(focused->id, c1, c2, c3);
        GLuint coverTex = textures_.requestTexture(focused->coverCacheKey(), focused->coverUrl, true, &c1, &c2);
        GLuint bannerTex = 0;
        if (!focused->backdropUrl.empty()) {
            bannerTex = textures_.requestTexture(focused->id + "_bg", focused->backdropUrl, false);
        }
        if (bannerTex != 0) {
            renderer_.drawImage(bannerTex, 0.0f, 0.0f, SCREEN_W, 336.0f, {1.0f, 1.0f, 1.0f, 0.90f});
        } else {
            renderer_.drawBlurredCoverBackdrop(coverTex, 0.0f, 0.0f, SCREEN_W, 336.0f, c1, c2, 0.95f);
        }
        renderer_.drawHeroScrim();
    }

    renderer_.pushScissor(0.0f, kTopBarH, SCREEN_W, SCREEN_H - kTopBarH - kBottomBarH);

    // 2) Editorial PS5 Hero Banner (visible when scrolled near top)
    heroCtaRect_ = {};
    heroMoreRect_ = {};
    if (focused) {
        const float heroTop = kTopBarH + 8.0f - browseScrollY_;
        if (heroTop + 178.0f > kTopBarH) {
            std::string eyebrow = std::string(I18n::tr("IMPRESCINDIBLE • ", "MUST SEE • ")) + focused->platformTag();
            const float ebW = renderer_.measureText(eyebrow, FontWeight::Bold, 12.0f) + 18.0f;
            renderer_.drawRoundedRect(kSidePad, heroTop, ebW, 22.0f, 11.0f, Color::hex(0x0070d1, 0.36f));
            renderer_.drawText(eyebrow, kSidePad + 9.0f, heroTop + 4.5f, FontWeight::Bold, 12.0f, Color::hex(0x7dd3fc));

            float metaX = kSidePad + ebW + 10.0f;
            if (focused->hasUpdate) {
                std::string up = std::string(I18n::tr("Actualización v", "Update v")) + focused->version;
                const float upW = renderer_.measureText(up, FontWeight::Bold, 12.0f) + 16.0f;
                renderer_.drawRoundedRect(metaX, heroTop, upW, 22.0f, 11.0f, Color::hex(0x0284c7, 0.88f));
                renderer_.drawText(up, metaX + 8.0f, heroTop + 4.5f, FontWeight::Bold, 12.0f, Color::hex(0xffffff));
                metaX += upW + 10.0f;
            }
            std::string meta = focused->sizeLabel + "  •  " + focused->formatLabel();
            renderer_.drawTextTruncated(meta, metaX, heroTop + 3.0f, SCREEN_W - metaX - kSidePad,
                                        FontWeight::Medium, 16.5f, Color::hex(0xcbd5e1));

            renderer_.drawTextTruncated(focused->title, kSidePad, heroTop + 26.0f, 650.0f,
                                        FontWeight::Bold, 34.0f, Color::hex(0xffffff));

            std::string sub = focused->publisher + " — " + focused->description;
            renderer_.drawTextWrapped(sub, kSidePad, heroTop + 68.0f, 600.0f, 2,
                                      FontWeight::Regular, 16.5f, Color::hex(0xcbd5e1, 0.94f), 1.22f);

            // Hero CTA Pill (48px tall, 20px Bold) with 70ms/150ms elastic pulse & immediate "En cola ✓"
            const float btnY = heroTop + 114.0f;
            const bool isConfirming = (!ctaAnimInHub_ && ctaConfirmTimer_ > 0.0f && ctaAnimGameId_ == focused->id);
            std::string ctaLabel = I18n::tr("Descargar", "Download");
            DownloadTaskInfo dlInfo;
            if (isConfirming) {
                ctaLabel = I18n::tr("En cola ✓", "Queued ✓");
            } else if (bgdl_.findTaskForGame(focused->id, dlInfo) &&
                       dlInfo.state != TaskState::Completed && dlInfo.state != TaskState::Failed) {
                ctaLabel = std::string(I18n::tr("Descargando (", "Downloading (")) + std::to_string(dlInfo.progressPct) + "%)";
            } else if (focused->hasUpdate) {
                ctaLabel = std::string(I18n::tr("Actualizar a v", "Update to v")) + focused->version;
            } else if (focused->platform == PlatformKind::Plugin) {
                ctaLabel = focused->isInstalled ? I18n::tr("Reinstalar Plugin", "Reinstall Plugin")
                                                : I18n::tr("Instalar Plugin", "Install Plugin");
            } else if (focused->isInstalled) {
                ctaLabel = I18n::tr("Reinstalar", "Reinstall");
            }

            const float basePillW = std::max(176.0f, renderer_.measureText(ctaLabel, FontWeight::Bold, 20.0f) + 52.0f);
            const float pScale = (!ctaAnimInHub_ && ctaAnimGameId_ == focused->id)
                                     ? computeCtaPulseScale(ctaAnimTimer_) : 1.0f;
            const float drawW = basePillW * pScale;
            const float drawH = 48.0f * pScale;
            const float drawX = kSidePad - (drawW - basePillW) * 0.5f;
            const float drawY = btnY - (drawH - 48.0f) * 0.5f;

            if (!ctaAnimInHub_ && ctaAnimGameId_ == focused->id && ctaAnimTimer_ >= 0.0f && ctaAnimTimer_ < 0.26f) {
                const float t = ctaAnimTimer_ / 0.26f;
                const float grow = t * 18.0f;
                const float rAlpha = (1.0f - t) * 0.85f;
                Color ripCol = {lerpf(0.0f, 1.0f, t), lerpf(0.44f, 1.0f, t), lerpf(0.82f, 1.0f, t), rAlpha};
                renderer_.drawRoundedRectOutline(drawX - grow, drawY - grow * 0.5f,
                                                 drawW + grow * 2.0f, drawH + grow,
                                                 24.0f + grow * 0.5f, 2.5f * (1.0f - t * 0.5f), ripCol);
            }

            if (isConfirming) {
                renderer_.drawRoundedRectGradientH(drawX, drawY, drawW, drawH, drawH * 0.5f,
                                                   Color::hex(0x0070d1), Color::hex(0x38bdf8));
                renderer_.drawText(ctaLabel, drawX + drawW * 0.5f, drawY + (drawH - 20.0f) * 0.5f,
                                   FontWeight::Bold, 20.0f, Color::hex(0xffffff), 0.5f);
            } else {
                renderer_.drawRoundedRect(drawX, drawY, drawW, drawH, drawH * 0.5f, Color::hex(0xffffff));
                renderer_.drawText(ctaLabel, drawX + drawW * 0.5f, drawY + (drawH - 20.0f) * 0.5f,
                                   FontWeight::Bold, 20.0f, Color::hex(0x070a10), 0.5f);
            }
            heroCtaRect_ = {kSidePad, btnY, basePillW, 48.0f};

            const float moreCx = kSidePad + basePillW + 34.0f;
            const float moreCy = btnY + 24.0f;
            renderer_.drawCircle(moreCx, moreCy, 24.0f, Color::hex(0xffffff, 0.16f), 26);
            renderer_.drawCircleOutline(moreCx, moreCy, 24.0f, 1.1f, Color::hex(0xffffff, 0.24f), 26);
            renderer_.drawMoreDotsIcon(moreCx, moreCy, 21.0f, Color::hex(0xffffff));
            heroMoreRect_ = {moreCx - 28.0f, moreCy - 28.0f, 56.0f, 56.0f};
        }
    }

    // 3) Row 0 — Integrated 16:9 "Imprescindibles / Must see" Strip directly under Hero (24px section header)
    {
        const int r = 0;
        const auto& items = row0MustSee_;
        const float hdrY = rowHeaderY[r] - browseScrollY_;
        const float cardY = rowContentY[r] - browseScrollY_;
        if (cardY + kWideCardH + 20.0f >= kTopBarH && hdrY <= SCREEN_H - kBottomBarH + 20.0f) {
            renderer_.drawText(I18n::tr("Imprescindibles", "Must see"), kSidePad, hdrY,
                               FontWeight::Bold, 24.0f, Color::hex(0xffffff));
            const float stride = kWideCardW + kWideCardGap;
            int drawFoc = -1;
            for (size_t c = 0; c < items.size(); ++c) {
                const float cx = kSidePad + static_cast<float>(c) * stride - rowScrollX_[r];
                if (cx + kWideCardW < -24.0f || cx > SCREEN_W + 24.0f) continue;
                browseCardHits_.push_back({{cx, cardY, kWideCardW, kWideCardH}, r, static_cast<int>(c)});
                if (focusedRow_ == r && focusedCol_ == static_cast<int>(c)) { drawFoc = static_cast<int>(c); continue; }
                renderCoverCard(items[c], cx, cardY, kWideCardW, kWideCardH, false, 1.0f, true, true);
            }
            if (drawFoc >= 0) {
                const float cx = kSidePad + static_cast<float>(drawFoc) * stride - rowScrollX_[r];
                renderCoverCard(items[static_cast<size_t>(drawFoc)], cx, cardY, kWideCardW, kWideCardH,
                                true, focusedTileScale_, true, true);
            }
        }
    }

    // 4) Row 1 — PS5 Asymmetric Bento Mosaic (24px section header)
    {
        const int r = 1;
        const auto& items = row1Bento_;
        const float hdrY = rowHeaderY[r] - browseScrollY_;
        const float topY = rowContentY[r] - browseScrollY_;
        if (topY + kBentoLarge + 20.0f >= kTopBarH && hdrY <= SCREEN_H - kBottomBarH + 20.0f) {
            renderer_.drawText(I18n::tr("Colecciones Destacadas", "Featured Collections"), kSidePad, hdrY,
                               FontWeight::Bold, 24.0f, Color::hex(0xffffff));
            int drawFoc = -1;
            UiRect focRect{};
            bool focUseBg = false;

            for (size_t i = 0; i < items.size(); ++i) {
                const int grp = static_cast<int>(i) / 3;
                const int sub = static_cast<int>(i) % 3;
                const float gx = kSidePad + grp * kBentoGroupStride - rowScrollX_[r];
                float cx = gx, cy = topY, cw = kBentoLarge, ch = kBentoLarge;
                bool useBg = false;
                if (sub == 1) {
                    cx = gx + kBentoLarge + kBentoInnerGap;
                    cy = topY;
                    cw = kBentoSmallW;
                    ch = kBentoSmallH;
                    useBg = true;
                } else if (sub == 2) {
                    cx = gx + kBentoLarge + kBentoInnerGap;
                    cy = topY + kBentoSmallH + kBentoInnerGap;
                    cw = kBentoSmallW;
                    ch = kBentoSmallH;
                    useBg = true;
                }
                if (cx + cw < -24.0f || cx > SCREEN_W + 24.0f) continue;
                browseCardHits_.push_back({{cx, cy, cw, ch}, r, static_cast<int>(i)});
                if (focusedRow_ == r && focusedCol_ == static_cast<int>(i)) {
                    drawFoc = static_cast<int>(i);
                    focRect = {cx, cy, cw, ch};
                    focUseBg = useBg;
                    continue;
                }
                renderCoverCard(items[i], cx, cy, cw, ch, false, 1.0f, true, useBg);
            }
            if (drawFoc >= 0) {
                renderCoverCard(items[static_cast<size_t>(drawFoc)], focRect.x, focRect.y, focRect.w, focRect.h,
                                true, focusedTileScale_, true, focUseBg);
            }
        }
    }

    // 5) Rows 2..5 — 1:1 Rounded PS5 Store Rows (strict viewport frustum culling)
    const char* rowTitles[4] = {
        I18n::tr("Catálogo PS Vita", "PS Vita Catalog"),
        I18n::tr("Ports y Homebrew", "Ports & Homebrew"),
        I18n::tr("Utilidades y Plugins", "Utilities & Plugins"),
        I18n::tr("Clásicos PSP y PlayStation", "PSP & PlayStation Classics")
    };
    const float tileStride = kTileSize + kTileGap;
    for (int r = 2; r < kHomeRowCount; ++r) {
        const auto& items = getRowVector(r);
        const float hdrY = rowHeaderY[r] - browseScrollY_;
        const float tileY = rowContentY[r] - browseScrollY_;
        if (tileY + kTileSize + 24.0f < kTopBarH || hdrY > SCREEN_H - kBottomBarH + 24.0f) continue;

        renderer_.drawText(rowTitles[r - 2], kSidePad, hdrY, FontWeight::Bold, 24.0f, Color::hex(0xffffff));
        std::string cnt = (r == focusedRow_ && !items.empty())
            ? (std::to_string(focusedCol_ + 1) + " / " + std::to_string(items.size()))
            : (std::to_string(items.size()) + I18n::tr(" títulos", " titles"));
        renderer_.drawText(cnt, SCREEN_W - kSidePad, hdrY + 5.0f, FontWeight::Regular, 16.0f, Color::hex(0x94a3b8), 1.0f);

        if (items.empty()) continue;
        const int firstCol = std::max(0, static_cast<int>((rowScrollX_[r] - kSidePad - kTileSize) / tileStride));
        const int lastCol = std::min(static_cast<int>(items.size()) - 1,
                                     static_cast<int>((rowScrollX_[r] + SCREEN_W + kTileSize) / tileStride));
        int drawFoc = -1;
        for (int c = firstCol; c <= lastCol; ++c) {
            const float cx = kSidePad + static_cast<float>(c) * tileStride - rowScrollX_[r];
            if (cx + kTileSize < -24.0f || cx > SCREEN_W + 24.0f) continue;
            browseCardHits_.push_back({{cx, tileY, kTileSize, kTileSize}, r, c});
            if (r == focusedRow_ && c == focusedCol_) { drawFoc = c; continue; }
            renderCoverCard(items[static_cast<size_t>(c)], cx, tileY, kTileSize, kTileSize, false, 1.0f, true);
        }
        if (drawFoc >= 0) {
            const float cx = kSidePad + static_cast<float>(drawFoc) * tileStride - rowScrollX_[r];
            renderCoverCard(items[static_cast<size_t>(drawFoc)], cx, tileY, kTileSize, kTileSize,
                            true, focusedTileScale_, true);
        }
    }

    renderer_.popScissor();
}

void PS5StoreUI::renderCatalogCategoryCard(const UiRect& rect, const char* label, const char* subtitle,
                                           uint32_t color, uint32_t background, uint32_t accent,
                                           bool selected, bool focused) {
    constexpr float radius = 11.0f;
    if (focused) {
        renderer_.drawPS5DoubleFocusRing(rect.x, rect.y, rect.w, rect.h, radius, renderer_.elapsedTime());
    } else if (selected) {
        renderer_.drawRoundedRectOutline(rect.x - 2.0f, rect.y - 2.0f, rect.w + 4.0f, rect.h + 4.0f,
                                         radius + 2.0f, 2.2f, Color::hex(0x38bdf8));
    }
    renderer_.drawRoundedRectGradientH(rect.x, rect.y, rect.w, rect.h, radius, Color::hex(background), Color::hex(color));
    renderer_.drawAmbientGlow(rect.x + rect.w * 0.84f, rect.y + rect.h * 0.30f, rect.w * 0.48f,
                              Color::hex(accent), 0.45f);
    renderer_.drawGradientRectV(rect.x, rect.y + rect.h * 0.32f, rect.w, rect.h * 0.68f,
                                Color::hex(0x04070e, 0.0f), Color::hex(0x04070e, 0.72f));
    const bool compact = rect.w < 150.0f;
    const float pad = compact ? 8.0f : 14.0f;
    const float labelWidth = rect.w - pad * 2.0f - (!compact && selected ? 18.0f : 0.0f);
    renderer_.drawTextTruncated(label, rect.x + pad, rect.y + (*subtitle ? 10.0f : 18.0f), labelWidth,
                                FontWeight::Bold, compact ? 14.0f : 19.0f, Color::hex(0xffffff));
    if (*subtitle) {
        renderer_.drawTextTruncated(subtitle, rect.x + pad, rect.y + 32.0f, rect.w - pad * 2.0f,
                                    FontWeight::Medium, 10.5f, Color::hex(0xe2e8f0));
    }
    if (selected) {
        const float x = rect.x + rect.w - (compact ? 11.0f : 18.0f);
        const float y = rect.y + (compact ? rect.h - 10.0f : rect.h * 0.5f);
        renderer_.drawCircle(x, y, compact ? 6.0f : 9.0f, Color::hex(0x38bdf8), 16);
        renderer_.drawCheckIcon(x, y, compact ? 7.0f : 10.5f, Color::hex(0x070a10));
    }
}

void PS5StoreUI::revealGenre(float& scrollX, int index) {
    const float left = index * kGenreCardStride;
    scrollX = clampf(scrollX, left + kGenreCardWidth - kGenreViewportWidth, left);
    scrollX = clampf(scrollX, 0.0f, kGenreMaxScroll);
}

void PS5StoreUI::renderGenreRow(float y, float& scrollX, int selected, int focused, UiRect* hits) {
    static_assert(std::size(kGenreCards) == kGenreCardCount);
    renderer_.pushScissor(kSidePad - 5.0f, y - 5.0f, kGenreViewportWidth + 10.0f, kGenreCardHeight + 10.0f);
    for (int i = 0; i < kGenreCardCount; ++i) {
        const float x = kSidePad + i * kGenreCardStride - scrollX;
        const float left = std::max(x, kSidePad - 5.0f);
        const float right = std::min(x + kGenreCardWidth, SCREEN_W - kSidePad + 5.0f);
        hits[i] = {};
        if (right <= left) continue;
        hits[i] = {left, y, right - left, kGenreCardHeight};
        const auto& card = kGenreCards[i];
        renderCatalogCategoryCard({x, y, kGenreCardWidth, kGenreCardHeight},
                                  I18n::tr(card.labelEs, card.labelEn), "",
                                  card.c1, card.c2, card.accent, i == selected, i == focused);
    }
    renderer_.popScissor();
}

void PS5StoreUI::renderGridTabView(float dt) {
    const bool isExplore = (activeTab_ == static_cast<int>(TopTab::Explore));
    const bool isUtilities = (activeTab_ == static_cast<int>(TopTab::Utilities));
    const int cols = 5;
    const float cellW = kTileSize + kTileGap;
    const float cellH = kTileSize + 24.0f;

    if (isExplore) {
        const float gridTop = kExploreGridTop;
        if (!touchScrollControl_) {
            const int focusedRow = gridFocusIdx_ / cols;
            const float targetScrollY = exploreFocusZone_ == 3 && focusedRow > 0 ? focusedRow * cellH : 0.0f;
            gridScrollY_ = lerpf(gridScrollY_, targetScrollY, expSmoothAlpha(dt, 14.0f));
        }

        gridChipCount_ = 0;

        // --- Block 1: Plataformas (PS Vita, PSP, PS1, Ports) ---
        const float pHdrDrawY = kExplorePlatformHeaderY;
        const float pCardDrawY = kExplorePlatformCardY;
        {
            renderer_.drawText(I18n::tr("Plataformas", "Platforms"), kSidePad, pHdrDrawY,
                               FontWeight::Bold, 19.0f, Color::hex(0xffffff));
            const float pGap = 14.0f;
            const float pW = (SCREEN_W - kSidePad * 2.0f - pGap * (kPlatformCardCount - 1)) /
                             static_cast<float>(kPlatformCardCount);
            for (int i = 0; i < kPlatformCardCount; ++i) {
                const float cx = kSidePad + i * (pW + pGap);
                const bool selected = (explorePlatformIdx_ == i);
                const bool focused = (exploreFocusZone_ == 0 && explorePlatFocusIdx_ == i);
                platformCardRects_[i] = {cx, pCardDrawY, pW, kExplorePlatformCardHeight};

                const auto& card = kPlatformCards[i];
                renderCatalogCategoryCard(platformCardRects_[i], I18n::tr(card.labelEs, card.labelEn), "",
                                          card.c1, card.c2, card.accent, selected, focused);
            }
        }

        renderer_.drawText(I18n::tr("Géneros", "Genres"), kSidePad, kExploreGenreHeaderY,
                           FontWeight::Bold, 19.0f, Color::hex(0xffffff));
        renderGenreRow(kExploreGenreCardY, exploreGenreScrollX_, exploreGenreIdx_,
                       exploreFocusZone_ == 1 ? exploreGenreFocusIdx_ : -1, genreCardRects_);

        // --- Block 3: Results Header + Sort Pill + 5-Column Cover Grid ---
        sortPillRect_ = {};
        const float rHdrDrawY = kExploreResultsHeaderY;
        {
            std::string resTitle = I18n::tr("Catálogo", "Catalog");
            if (explorePlatformIdx_ >= 0) {
                resTitle += "  •  ";
                resTitle += I18n::tr(kPlatformCards[explorePlatformIdx_].labelEs,
                                     kPlatformCards[explorePlatformIdx_].labelEn);
            }
            if (exploreGenreIdx_ >= 0) {
                resTitle += "  •  ";
                resTitle += I18n::tr(kGenreCards[exploreGenreIdx_].labelEs,
                                     kGenreCards[exploreGenreIdx_].labelEn);
            }
            renderer_.drawText(resTitle, kSidePad, rHdrDrawY, FontWeight::Bold, 19.0f, Color::hex(0xffffff));

            // Interactive PS5 Sort pill at top-right of Explore results (D-Pad zone 2, R1, or Touch)
            const bool sortFoc = (exploreFocusZone_ == 2);
            std::string sortText = std::string(I18n::tr("Ordenar: ", "Sort: ")) + sortModeLabel();
            const float sortW = renderer_.measureText(sortText, FontWeight::Medium, 13.0f) + 34.0f;
            const float sortX = SCREEN_W - kSidePad - sortW;
            const float sortY = rHdrDrawY - 2.0f;
            sortPillRect_ = {sortX, sortY - 2.0f, sortW, 30.0f};
            if (sortFoc) {
                renderer_.drawPS5PillFocusRing(sortX, sortY, sortW, 26.0f, renderer_.elapsedTime());
            }
            renderer_.drawRoundedRect(sortX, sortY, sortW, 26.0f, 13.0f,
                                      sortFoc ? Color::hex(0xffffff) : Color::hex(0x0070d1, 0.22f));
            renderer_.drawRoundedRectOutline(sortX, sortY, sortW, 26.0f, 13.0f, 1.1f,
                                             sortFoc ? Color::hex(0xffffff) : Color::hex(0x38bdf8, 0.65f));
            renderer_.drawText(sortText, sortX + 12.0f, sortY + 5.5f,
                               sortFoc ? FontWeight::Bold : FontWeight::Medium, 13.0f,
                               sortFoc ? Color::hex(0x070a10) : Color::hex(0xe0f2fe));
            // Crisp vector downward chevron
            const float chevX = sortX + sortW - 14.0f;
            const float chevY = sortY + 12.0f;
            const Color chevCol = sortFoc ? Color::hex(0x070a10) : Color::hex(0x7dd3fc);
            renderer_.drawLine(chevX - 4.0f, chevY - 2.0f, chevX, chevY + 2.5f, 1.7f, chevCol);
            renderer_.drawLine(chevX, chevY + 2.5f, chevX + 4.0f, chevY - 2.0f, 1.7f, chevCol);

            std::string cntStr = std::to_string(gridTotal_) + I18n::tr(" títulos", " titles");
            renderer_.drawText(cntStr, sortX - 14.0f, rHdrDrawY + 2.0f,
                               FontWeight::Medium, 14.5f, Color::hex(0x94a3b8), 1.0f);
        }

        const float clipTop = kExploreHeaderBottom;
        renderer_.pushScissor(0.0f, clipTop, SCREEN_W, SCREEN_H - clipTop - kBottomBarH);
        const float gridY0 = gridTop - gridScrollY_;
        if (gridItems_.empty()) {
            const float emptyY = gridY0 + 36.0f;
            if (emptyY >= clipTop && emptyY <= SCREEN_H - kBottomBarH) {
                renderer_.drawText(I18n::tr("No hay títulos para esta combinación de filtros",
                                            "No titles found for this filter combination"),
                                   SCREEN_W * 0.5f, emptyY, FontWeight::Medium, 16.0f,
                                   Color::hex(0x94a3b8), 0.5f);
            }
        } else {
            const int totalRows = static_cast<int>((gridItems_.size() + cols - 1) / cols);
            const int firstRow = std::max(0, static_cast<int>((clipTop - gridY0 - cellH) / cellH));
            const int lastRow = std::min(totalRows - 1,
                                         static_cast<int>((SCREEN_H - kBottomBarH - gridY0) / cellH) + 1);
            const size_t startIdx = static_cast<size_t>(firstRow * cols);
            const size_t endIdx = std::min(gridItems_.size(), static_cast<size_t>((lastRow + 1) * cols));

            int focusedDrawIdx = -1;
            for (size_t i = startIdx; i < endIdx; ++i) {
                const int r = static_cast<int>(i) / cols;
                const int c = static_cast<int>(i) % cols;
                const float cx = kGridSidePad + c * cellW;
                const float cy = gridY0 + r * cellH;
                if (cy + cellH < clipTop || cy > SCREEN_H - kBottomBarH) continue;
                if (exploreFocusZone_ == 3 && static_cast<int>(i) == gridFocusIdx_) {
                    focusedDrawIdx = static_cast<int>(i);
                    continue;
                }
                renderCoverCard(gridItems_[i], cx, cy, kTileSize, kTileSize, false, 1.0f, true);
            }
            if (focusedDrawIdx >= 0) {
                const int r = focusedDrawIdx / cols;
                const int c = focusedDrawIdx % cols;
                renderCoverCard(gridItems_[static_cast<size_t>(focusedDrawIdx)],
                                kGridSidePad + c * cellW, gridY0 + r * cellH, kTileSize, kTileSize,
                                true, focusedTileScale_, true);
            }
        }
        renderer_.popScissor();
        return;
    }

    const bool isEmulators = activeTab_ == static_cast<int>(TopTab::Emulators);
    const float headerY = kTopBarH + 10.0f;
    const bool isPorts = isPortsTab();
    const bool portGenreSelected = isPorts && portsGenreIdx_ >= 0;
    const float headerBandBottom = isPorts ? kPortsHeaderBottom : (isEmulators ? kCategoryHeaderBottom : 128.0f);
    const float gridTop = isPorts ? kPortsGridTop : (isEmulators ? kCategoryGridTop : 148.0f);

    if (!touchScrollControl_) {
        const int focusedRow = gridFocusIdx_ / cols;
        const float rowBottom = gridTop + (focusedRow + 1) * cellH;
        const float minScrollForBottom = std::max(0.0f, rowBottom - kContentSafeBottom);
        const float rowTopTarget = std::max(0.0f, focusedRow * cellH - 8.0f);
        const float targetScrollY = (focusedRow == 0) ? 0.0f : std::max(minScrollForBottom, rowTopTarget);
        gridScrollY_ = lerpf(gridScrollY_, targetScrollY, expSmoothAlpha(dt, 14.0f));
    }

    const bool isTaihenMgr = (isUtilities && utilitiesSubFilter_ == 3);
    const bool isBackupsView = (isUtilities && utilitiesSubFilter_ == 4);

    // 1) Render body strictly below y=128 (Grid, taiHEN Manager, or Backups)
    renderer_.pushScissor(0.0f, headerBandBottom, SCREEN_W, SCREEN_H - headerBandBottom - kBottomBarH);
    if (isTaihenMgr) {
        renderTaihenManagerBody(headerBandBottom + 10.0f);
    } else if (isBackupsView) {
        renderPluginBackupsBody(headerBandBottom + 10.0f);
    } else if (portGenreSelected && gridItems_.empty()) {
        renderer_.drawText(I18n::tr("No hay resultados para este género.", "No results for this genre."),
                           kSidePad, gridTop, FontWeight::Medium, 16.0f, Color::hex(0xe2e8f0));
    } else {
        const float gridY0 = gridTop - gridScrollY_;

        const int totalRows = static_cast<int>((gridItems_.size() + cols - 1) / cols);
        const int firstRow = std::max(0, static_cast<int>((gridScrollY_ - 30.0f) / cellH) - 1);
        const int lastRow = std::min(totalRows - 1,
                                     static_cast<int>((gridScrollY_ + (SCREEN_H - kBottomBarH - gridTop)) / cellH) + 1);
        const size_t startIdx = static_cast<size_t>(firstRow * cols);
        const size_t endIdx = std::min(gridItems_.size(), static_cast<size_t>((lastRow + 1) * cols));

        int focusedDrawIdx = -1;
        for (size_t i = startIdx; i < endIdx; ++i) {
            const int r = static_cast<int>(i) / cols;
            const int c = static_cast<int>(i) % cols;
            const float cx = kGridSidePad + c * cellW;
            const float cy = gridY0 + r * cellH;
            if (cy + cellH < headerBandBottom || cy > SCREEN_H - kBottomBarH) continue;
            if (!gridToolbarFocused_ && static_cast<int>(i) == gridFocusIdx_) {
                focusedDrawIdx = static_cast<int>(i);
                continue;
            }
            renderCoverCard(gridItems_[i], cx, cy, kTileSize, kTileSize, false, 1.0f, true);
        }
        if (focusedDrawIdx >= 0) {
            const int r = focusedDrawIdx / cols;
            const int c = focusedDrawIdx % cols;
            renderCoverCard(gridItems_[static_cast<size_t>(focusedDrawIdx)],
                            kGridSidePad + c * cellW, gridY0 + r * cellH, kTileSize, kTileSize,
                            true, focusedTileScale_, true);
        }
    }
    renderer_.popScissor();

    // 2) Draw fixed opaque #070a10 header band ABOVE grid so covers can NEVER bleed into section title
    renderer_.drawRect(0.0f, kTopBarH, SCREEN_W, headerBandBottom - kTopBarH, Color::hex(0x070a10, 0.98f));
    renderer_.drawGradientRectV(0.0f, headerBandBottom, SCREEN_W, 12.0f,
                                Color::hex(0x070a10, 0.85f), Color::hex(0x070a10, 0.0f));
    renderer_.drawRect(kSidePad, headerBandBottom - 1.0f, SCREEN_W - kSidePad * 2.0f, 1.0f,
                       Color::hex(0xffffff, 0.09f));

    const char* title = portGenreSelected
        ? I18n::tr(kGenreCards[portsGenreIdx_].labelEs, kGenreCards[portsGenreIdx_].labelEn)
        : isUtilities
        ? I18n::tr("Utilidades", "Utilities")
        : (isEmulators ? I18n::tr("Emuladores", "Emulators") : I18n::tr("Ports y Homebrew", "Ports & Homebrew"));
    renderer_.drawText(title, kSidePad, headerY, FontWeight::Bold, 21.0f, Color::hex(0xffffff));

    const char* chipLabels[std::size(kEmulatorFilters)] = {};
    int activeChip = 0;
    if (activeTab_ == static_cast<int>(TopTab::Ports)) {
        gridChipCount_ = kPortsChipCount + kGenreCardCount;
        chipLabels[0] = I18n::tr("Todos", "All");
        chipLabels[1] = "Ports";
        chipLabels[2] = "Homebrew";
        activeChip = portGenreSelected ? -1 : portsSubFilter_;
    } else if (isEmulators) {
        gridChipCount_ = static_cast<int>(std::size(kEmulatorFilters));
        for (int i = 0; i < gridChipCount_; ++i) chipLabels[i] = kEmulatorFilters[i].label;
        activeChip = emuSubFilter_;
    } else {
        gridChipCount_ = 5;
        chipLabels[0] = I18n::tr("Todos", "All");
        chipLabels[1] = I18n::tr("Apps", "Apps");
        chipLabels[2] = "Plugins";
        chipLabels[3] = "taiHEN";
        chipLabels[4] = "Backups";
        activeChip = utilitiesSubFilter_;
    }

    gridToolbarIdx_ = std::min(gridToolbarIdx_, gridChipCount_);

    // Sort pill anchored at top-right of grid header bar
    const bool sortFoc = (gridToolbarFocused_ && gridToolbarIdx_ == gridChipCount_);
    std::string sortText = std::string(I18n::tr("Ordenar: ", "Sort: ")) + sortModeLabel();
    const float sortW = renderer_.measureText(sortText, FontWeight::Medium, 12.5f) + 30.0f;
    const float sortX = SCREEN_W - kSidePad - sortW;
    sortPillRect_ = {sortX, headerY - 2.0f, sortW, 32.0f};
    if (sortFoc) {
        renderer_.drawPS5PillFocusRing(sortX, headerY, sortW, 28.0f, renderer_.elapsedTime());
    }
    renderer_.drawRoundedRect(sortX, headerY, sortW, 28.0f, 14.0f,
                              sortFoc ? Color::hex(0xffffff) : Color::hex(0x0070d1, 0.24f));
    renderer_.drawRoundedRectOutline(sortX, headerY, sortW, 28.0f, 14.0f, 1.1f,
                                     sortFoc ? Color::hex(0xffffff) : Color::hex(0x38bdf8, 0.68f));
    renderer_.drawText(sortText, sortX + 10.0f, headerY + 6.5f,
                       sortFoc ? FontWeight::Bold : FontWeight::Medium, 12.5f,
                       sortFoc ? Color::hex(0x070a10) : Color::hex(0xe0f2fe));
    const float chevX = sortX + sortW - 13.0f;
    const float chevY = headerY + 13.5f;
    const Color chevCol = sortFoc ? Color::hex(0x070a10) : Color::hex(0x7dd3fc);
    renderer_.drawLine(chevX - 4.0f, chevY - 2.0f, chevX, chevY + 2.5f, 1.7f, chevCol);
    renderer_.drawLine(chevX, chevY + 2.5f, chevX + 4.0f, chevY - 2.0f, 1.7f, chevCol);

    if (isEmulators) {
        const float gap = 9.0f;
        const float width = (SCREEN_W - 2.0f * kSidePad - gap * (gridChipCount_ - 1)) / gridChipCount_;
        for (int i = 0; i < gridChipCount_; ++i) {
            const auto& card = kEmulatorFilters[i];
            auto& rect = gridChipRects_[i];
            rect = {kSidePad + i * (width + gap), kCategoryCardY, width, kCategoryCardHeight};
            const char* label = (i == 0) ? I18n::tr("Emuladores", "Emulators") : card.label;
            renderCatalogCategoryCard(rect, label, card.emulator, card.color, 0x0b1325, card.accent,
                                      i == activeChip, gridToolbarFocused_ && gridToolbarIdx_ == i);
        }
        return;
    }

    const int pillCount = isPorts ? kPortsChipCount : gridChipCount_;
    float totalChipsW = 0.0f;
    float chipWidths[std::size(kEmulatorFilters)] = {};
    for (int i = 0; i < pillCount; ++i) {
        chipWidths[i] = renderer_.measureText(chipLabels[i], FontWeight::Medium, 12.5f) + 18.0f;
        totalChipsW += chipWidths[i] + 6.0f;
    }
    float chipX = sortX - 10.0f - totalChipsW + 6.0f;
    for (int i = 0; i < pillCount; ++i) {
        const bool act = (i == activeChip);
        const bool foc = (gridToolbarFocused_ && gridToolbarIdx_ == i);
        if (foc) {
            renderer_.drawPS5PillFocusRing(chipX, headerY, chipWidths[i], 28.0f, renderer_.elapsedTime());
        }
        renderer_.drawRoundedRect(chipX, headerY, chipWidths[i], 28.0f, 14.0f,
                                  (act || foc) ? Color::hex(0xffffff) : Color::hex(0xffffff, 0.11f));
        renderer_.drawText(chipLabels[i], chipX + chipWidths[i] * 0.5f, headerY + 6.5f,
                           (act || foc) ? FontWeight::Bold : FontWeight::Medium, 12.5f,
                           (act || foc) ? Color::hex(0x070a10) : Color::hex(0xe2e8f0), 0.5f);
        gridChipRects_[i] = {chipX, headerY - 2.0f, chipWidths[i], 32.0f};
        chipX += chipWidths[i] + 6.0f;
    }

    if (isPorts) {
        renderer_.drawText(I18n::tr("Géneros", "Genres"), kSidePad, kPortsGenreCardY - 24.0f,
                           FontWeight::Bold, 16.0f, Color::hex(0xffffff));
        const int focused = gridToolbarFocused_ && gridToolbarIdx_ < gridChipCount_
            ? gridToolbarIdx_ - kPortsChipCount : -1;
        renderGenreRow(kPortsGenreCardY, portsGenreScrollX_, portGenreSelected ? portsGenreIdx_ : -1,
                       focused, gridChipRects_ + kPortsChipCount);
    }
}

void PS5StoreUI::renderGameHubView(float dt) {
    if (hubAnim_ <= 0.01f) return;

    const float alpha = hubAnim_;
    if (!touchScrollControl_) {
        hubScrollY_ = lerpf(hubScrollY_, hubTargetScrollY_, expSmoothAlpha(dt, 12.0f));
    }
    hubScrollY_ = clampf(hubScrollY_, 0.0f, 860.0f);

    Color c1, c2, c3;
    PS5Renderer::computeDeterministicPalette(hubEntry_.id, c1, c2, c3);
    GLuint coverTex = textures_.requestTexture(hubEntry_.coverCacheKey(), hubEntry_.coverUrl, true, &c1, &c2);

    // Fullscreen artistic backdrop with smooth dark vignette
    renderer_.drawRect(0.0f, 0.0f, SCREEN_W, SCREEN_H, Color::hex(0x070a10, alpha));

    GLuint curSlideTex = 0;
    GLuint prevSlideTex = 0;
    if (!hubGalleryUrls_.empty() && hubSlideIdx_ >= 0 && hubSlideIdx_ < static_cast<int>(hubGalleryUrls_.size())) {
        curSlideTex = textures_.requestTexture(
            hubEntry_.id + "_gal_" + std::to_string(hubSlideIdx_),
            hubGalleryUrls_[static_cast<size_t>(hubSlideIdx_)], false);
    }
    if (hubCrossfadeTimer_ > 0.0f && hubPrevSlideIdx_ >= 0 &&
        hubPrevSlideIdx_ < static_cast<int>(hubGalleryUrls_.size())) {
        prevSlideTex = textures_.requestTexture(
            hubEntry_.id + "_gal_" + std::to_string(hubPrevSlideIdx_),
            hubGalleryUrls_[static_cast<size_t>(hubPrevSlideIdx_)], false);
    }

    const float kbFallback = 0.5f - 0.5f * std::cos(hubKenBurnsTime_ * 0.45f);
    if (curSlideTex != 0) {
        const float fadeT = (hubCrossfadeTimer_ > 0.0f)
            ? clampf(1.0f - (hubCrossfadeTimer_ / kHubCrossfadeDuration), 0.0f, 1.0f) : 1.0f;
        const float curProg = (hubGalleryUrls_.size() > 1)
            ? clampf(hubSlideTimer_ / kHubSlideDuration, 0.0f, 1.0f) : kbFallback;
        const int curDir = (hubSlideIdx_ % 2 == 0) ? 1 : -1;
        if (prevSlideTex != 0 && fadeT < 0.999f) {
            renderer_.drawKenBurnsBackdrop(prevSlideTex, 0.0f, 0.0f, SCREEN_W, SCREEN_H,
                                           1.0f, (hubPrevSlideIdx_ % 2 == 0) ? 1 : -1, alpha * 0.85f * (1.0f - fadeT));
        }
        renderer_.drawKenBurnsBackdrop(curSlideTex, 0.0f, 0.0f, SCREEN_W, SCREEN_H,
                                       curProg, curDir, alpha * 0.85f * fadeT);
    } else {
        renderer_.drawBlurredCoverBackdrop(coverTex, 0.0f, 0.0f, SCREEN_W, SCREEN_H, c1, c2, alpha, kbFallback);
    }
    renderer_.drawHubScrim();
    // Darken backdrop gently as user scrolls into lower sections for razor-sharp legibility
    const float scrollDim = clampf(hubScrollY_ / 340.0f, 0.0f, 1.0f) * 0.42f;
    if (scrollDim > 0.01f) {
        renderer_.drawRect(0.0f, 0.0f, SCREEN_W, SCREEN_H, Color::hex(0x060911, scrollDim * alpha));
    }

    const float kHeaderH = 56.0f;
    const float sy = -hubScrollY_ + (1.0f - alpha) * 18.0f;
    const bool isPlugin = (hubEntry_.platform == PlatformKind::Plugin);
    const std::string srcName = hubEntry_.sourceName.empty() ? std::string("PSVitaAlive") : hubEntry_.sourceName;
    const std::string srcMeta = std::string(I18n::tr("Fuente: ", "Catalog source: ")) + srcName;
    const std::string idPill = !hubEntry_.titleId.empty() ? hubEntry_.titleId : hubEntry_.pluginFilename;

    ItemReviewsData rev = reviews_.getCachedReviews(hubEntry_.id, reviewsLangFilter_, 3);
    DownloadTaskInfo dlInfo;
    const bool hasTask = bgdl_.findTaskForGame(hubEntry_.id, dlInfo);
    const bool isDownloading = hasTask && dlInfo.state != TaskState::Completed && dlInfo.state != TaskState::Failed;
    const bool installed = hubEntry_.isInstalled;
    const bool canPlayNow = installed && !isDownloading && !hubEntry_.hasUpdate &&
                            !isPlugin && hubEntry_.platform != PlatformKind::Rom;
    const bool isConfirming = (ctaAnimInHub_ && ctaConfirmTimer_ > 0.0f && ctaAnimGameId_ == hubEntry_.id);

    hubTrailerRect_ = {};
    hubReviewsRect_ = {};
    hubInstallReqPluginRect_ = {};
    hubCancelRect_ = {};
    hubUninstallRect_ = {};
    hubProgRect_ = {};
    hubMediaCardRects_.clear();
    // ==================== SCROLLABLE 5-SECTION PS5 STORE CONTENT ====================
    renderer_.pushScissor(0.0f, kHeaderH, SCREEN_W, SCREEN_H - kHeaderH);

    // -------------------- SECTION 1: HERO (y = 70 .. 380) --------------------
    const float s1Y = 72.0f + sy;
    if (s1Y + 340.0f >= kHeaderH && s1Y <= SCREEN_H) {
        // Left column: Platform + Category pills
        const std::string ptag = hubEntry_.platformTag();
        const float tagW = renderer_.measureText(ptag, FontWeight::Bold, 12.0f) + 18.0f;
        renderer_.drawRoundedRect(kSidePad, s1Y, tagW, 22.0f, 6.0f, Color::hex(0xffffff, alpha));
        renderer_.drawText(ptag, kSidePad + 9.0f, s1Y + 4.5f, FontWeight::Bold, 12.0f, Color::hex(0x070a10, alpha));

        float pillX = kSidePad + tagW + 8.0f;
        if (!hubEntry_.category.empty()) {
            const float cw = renderer_.measureText(hubEntry_.category, FontWeight::Medium, 12.0f) + 16.0f;
            renderer_.drawRoundedRect(pillX, s1Y, cw, 22.0f, 6.0f, Color::hex(0xffffff, 0.14f * alpha));
            renderer_.drawText(hubEntry_.category, pillX + 8.0f, s1Y + 4.5f,
                               FontWeight::Medium, 12.0f, Color::hex(0xe2e8f0, alpha));
            pillX += cw + 8.0f;
        }
        if (hubEntry_.hasUpdate) {
            std::string upB = std::string(I18n::tr("Act. v", "Upd. v")) + hubEntry_.version;
            const float uw = renderer_.measureText(upB, FontWeight::Bold, 11.5f) + 16.0f;
            renderer_.drawRoundedRect(pillX, s1Y, uw, 22.0f, 11.0f, Color::hex(0x0070d1, 0.92f * alpha));
            renderer_.drawText(upB, pillX + 8.0f, s1Y + 4.5f, FontWeight::Bold, 11.5f, Color::hex(0xffffff, alpha));
        }

        // Game Title (large PS5 hero typography)
        renderer_.drawTextTruncated(hubEntry_.title, kSidePad, s1Y + 30.0f, 550.0f,
                                    FontWeight::Bold, 34.0f, Color::hex(0xffffff, alpha));

        // Compact Vector Star Rating Line: "4.25 [★★★★★] 28 valoraciones"
        const float starLineY = s1Y + 76.0f;
        char avgTxt[16];
        if (rev.voteCount > 0) sceClibSnprintf(avgTxt, sizeof(avgTxt), "%.2f", rev.avgRating);
        else sceClibSnprintf(avgTxt, sizeof(avgTxt), "--");
        renderer_.drawText(avgTxt, kSidePad, starLineY - 1.0f, FontWeight::Bold, 16.0f, Color::hex(0xffffff, alpha));
        const float avgW = renderer_.measureText(avgTxt, FontWeight::Bold, 16.0f);
        renderer_.drawStarRating(kSidePad + avgW + 10.0f, starLineY, 15.0f, rev.avgRating, alpha);
        char voteTxt[48];
        if (rev.voteCount > 0) {
            sceClibSnprintf(voteTxt, sizeof(voteTxt), "%d %s", rev.voteCount,
                            I18n::tr("valoraciones", "ratings"));
        } else {
            sceClibSnprintf(voteTxt, sizeof(voteTxt), "%s", I18n::tr("Sin valoraciones", "No ratings yet"));
        }
        renderer_.drawText(voteTxt, kSidePad + avgW + 108.0f, starLineY + 1.0f,
                           FontWeight::Medium, 13.5f, Color::hex(0xcbd5e1, 0.92f * alpha));

        // Short synopsis (2 lines)
        renderer_.drawTextWrapped(hubEntry_.description, kSidePad, s1Y + 106.0f, 545.0f, 2,
                                  FontWeight::Regular, 14.5f, Color::hex(0xcbd5e1, 0.92f * alpha), 1.26f);

        // Action Row (Play Now / Download + Heart Favorites pill + ••• circular button)
        const float actY = s1Y + 158.0f;
        std::string ctaText = I18n::tr("Descargar", "Download");
        if (isDownloading) {
            switch (dlInfo.state) {
                case TaskState::Queued: ctaText = I18n::tr("En cola", "Queued"); break;
                case TaskState::Preparing: ctaText = I18n::tr("Preparando…", "Preparing…"); break;
                case TaskState::ExtractingData: ctaText = I18n::tr("Extrayendo…", "Extracting…"); break;
                case TaskState::InstallingLiveArea: ctaText = I18n::tr("Instalando…", "Installing…"); break;
                default: ctaText = I18n::tr("Descargando…", "Downloading…"); break;
            }
        } else if (hubEntry_.hasUpdate) {
            ctaText = std::string(I18n::tr("Actualizar a v", "Update to v")) + hubEntry_.version;
        } else if (canPlayNow) {
            ctaText = I18n::tr("Jugar ahora", "Play Now");
        } else if (isPlugin) {
            ctaText = installed ? I18n::tr("Reinstalar Plugin", "Reinstall Plugin")
                                : I18n::tr("Instalar Plugin", "Install Plugin");
        } else if (hubEntry_.platform == PlatformKind::Rom) {
            ctaText = I18n::tr("Descargar ROM", "Download ROM");
        } else if (installed) {
            ctaText = I18n::tr("Reinstalar", "Reinstall");
        }

        const float baseCtaW = std::max(182.0f, renderer_.measureText(ctaText, FontWeight::Bold, 18.0f) + 48.0f);
        hubCtaRect_ = {kSidePad, actY, baseCtaW, 44.0f};
        const float cScale = (ctaAnimInHub_ && ctaAnimGameId_ == hubEntry_.id)
                                 ? computeCtaPulseScale(ctaAnimTimer_) : 1.0f;
        const float drawCtaW = baseCtaW * cScale;
        const float drawCtaH = 44.0f * cScale;
        const float drawCtaX = kSidePad - (drawCtaW - baseCtaW) * 0.5f;
        const float drawCtaY = actY - (drawCtaH - 44.0f) * 0.5f;

        if (hubSectionIdx_ == 0 && hubButtonFocus_ == 0 && !hubMenuOpen_ && !uninstallModalOpen_) {
            renderer_.drawPS5PillFocusRing(drawCtaX, drawCtaY, drawCtaW, drawCtaH, renderer_.elapsedTime());
        }
        if (canPlayNow) {
            renderer_.drawRoundedRectGradientH(drawCtaX, drawCtaY, drawCtaW, drawCtaH, drawCtaH * 0.5f,
                                               Color::hex(0x059669, alpha), Color::hex(0x10b981, alpha));
            renderer_.drawText(ctaText, drawCtaX + drawCtaW * 0.5f, drawCtaY + (drawCtaH - 18.0f) * 0.5f,
                               FontWeight::Bold, 18.0f, Color::hex(0xffffff, alpha), 0.5f);
        } else if (isDownloading || isConfirming || hubEntry_.hasUpdate) {
            renderer_.drawRoundedRectGradientH(drawCtaX, drawCtaY, drawCtaW, drawCtaH, drawCtaH * 0.5f,
                                               Color::hex(0x0070d1, alpha), Color::hex(0x38bdf8, alpha));
            renderer_.drawText(ctaText, drawCtaX + drawCtaW * 0.5f, drawCtaY + (drawCtaH - 18.0f) * 0.5f,
                               FontWeight::Bold, 18.0f, Color::hex(0xffffff, alpha), 0.5f);
        } else {
            renderer_.drawRoundedRect(drawCtaX, drawCtaY, drawCtaW, drawCtaH, drawCtaH * 0.5f, Color::hex(0xffffff, alpha));
            renderer_.drawText(ctaText, drawCtaX + drawCtaW * 0.5f, drawCtaY + (drawCtaH - 18.0f) * 0.5f,
                               FontWeight::Bold, 18.0f, Color::hex(0x070a10, alpha), 0.5f);
        }

        // Dark pill "Favoritos" button (with vector heart)
        const bool isFav = catalogs_.isFavorite(hubEntry_.id);
        const char* favLbl = I18n::tr("Favoritos", "Favorites");
        const float favW = renderer_.measureText(favLbl, FontWeight::Bold, 14.5f) + 52.0f;
        const float favX = kSidePad + baseCtaW + 12.0f;
        hubFavRect_ = {favX, actY, favW, 44.0f};
        const bool favFoc = (hubSectionIdx_ == 0 && hubButtonFocus_ == 1 && !hubMenuOpen_);
        if (favFoc) {
            renderer_.drawPS5PillFocusRing(favX, actY, favW, 44.0f, renderer_.elapsedTime());
        }
        renderer_.drawRoundedRect(favX, actY, favW, 44.0f, 22.0f,
                                  favFoc ? Color::hex(0xffffff, alpha) : Color::hex(0x0f172a, 0.80f * alpha));
        renderer_.drawRoundedRectOutline(favX, actY, favW, 44.0f, 22.0f, 1.1f, Color::hex(0xffffff, 0.24f * alpha));
        renderer_.drawHeartIcon(favX + 22.0f, actY + 22.0f, 16.0f,
                                isFav ? Color::hex(0xf43f5e, alpha)
                                      : (favFoc ? Color::hex(0x070a10, alpha) : Color::hex(0xffffff, alpha)),
                                isFav);
        renderer_.drawText(favLbl, favX + 36.0f, actY + 13.5f, FontWeight::Bold, 14.5f,
                           favFoc ? Color::hex(0x070a10, alpha) : Color::hex(0xffffff, alpha));

        // Circular "•••" button
        const float moreX = favX + favW + 12.0f;
        const float moreCx = moreX + 22.0f;
        const float btnCy = actY + 22.0f;
        hubMoreRect_ = {moreX - 2.0f, actY - 2.0f, 48.0f, 48.0f};
        const bool moreFoc = (hubSectionIdx_ == 0 && hubButtonFocus_ == 2 && !hubMenuOpen_);
        if (moreFoc) {
            renderer_.drawPS5FocusRing(moreX, actY, 44.0f, 44.0f, 22.0f, renderer_.elapsedTime());
        }
        renderer_.drawCircle(moreCx, btnCy, 22.0f,
                             (moreFoc || hubMenuOpen_) ? Color::hex(0xffffff, alpha) : Color::hex(0x0f172a, 0.80f * alpha), 28);
        renderer_.drawCircleOutline(moreCx, btnCy, 22.0f, 1.1f, Color::hex(0xffffff, 0.24f * alpha), 28);
        renderer_.drawMoreDotsIcon(moreCx, btnCy, 20.0f,
                                   (moreFoc || hubMenuOpen_) ? Color::hex(0x070a10, alpha) : Color::hex(0xffffff, alpha));

        // Optional 4th pill: Cancel download or Uninstall
        if (isDownloading || (installed && !isPlugin)) {
            const float x4 = moreX + 56.0f;
            const char* lbl4 = isDownloading ? I18n::tr("Cancelar", "Cancel") : I18n::tr("Desinstalar", "Uninstall");
            const float w4 = renderer_.measureText(lbl4, FontWeight::Bold, 13.5f) + 28.0f;
            if (isDownloading) hubCancelRect_ = {x4, actY, w4, 44.0f};
            else hubUninstallRect_ = {x4, actY, w4, 44.0f};
            const bool f4 = (hubSectionIdx_ == 0 && hubButtonFocus_ == 3 && !hubMenuOpen_);
            if (f4) renderer_.drawPS5PillFocusRing(x4, actY, w4, 44.0f, renderer_.elapsedTime());
            renderer_.drawRoundedRect(x4, actY, w4, 44.0f, 22.0f,
                                      f4 ? Color::hex(0xef4444, alpha) : Color::hex(0xef4444, 0.22f * alpha));
            renderer_.drawRoundedRectOutline(x4, actY, w4, 44.0f, 22.0f, 1.1f, Color::hex(0xfca5a5, 0.65f * alpha));
            renderer_.drawText(lbl4, x4 + w4 * 0.5f, actY + 14.0f, FontWeight::Bold, 13.5f,
                               Color::hex(0xffffff, alpha), 0.5f);
        }

        // Live download progress bar if active
        if (isDownloading) {
            const float py = actY + 56.0f;
            const float pw = 540.0f;
            hubProgRect_ = {kSidePad, py, pw, 44.0f};
            renderer_.drawRoundedRect(kSidePad, py, pw, 44.0f, 10.0f, Color::hex(0x0f172a, 0.85f * alpha));
            renderer_.drawTextTruncated(dlInfo.statusText, kSidePad + 12.0f, py + 7.0f, pw - 90.0f,
                                        FontWeight::Medium, 12.5f, Color::hex(0xe2e8f0, alpha));
            char pctStr[16];
            sceClibSnprintf(pctStr, sizeof(pctStr), "%d%%", dlInfo.progressPct);
            renderer_.drawText(pctStr, kSidePad + pw - 12.0f, py + 7.0f, FontWeight::Bold, 12.5f,
                               Color::hex(0x38bdf8, alpha), 1.0f);
            renderer_.drawRoundedRect(kSidePad + 12.0f, py + 28.0f, pw - 24.0f, 6.0f, 3.0f, Color::hex(0xffffff, 0.16f * alpha));
            renderer_.drawRoundedRect(kSidePad + 12.0f, py + 28.0f,
                                      (pw - 24.0f) * clampf(static_cast<float>(dlInfo.progressPct) / 100.0f, 0.02f, 1.0f),
                                      6.0f, 3.0f, Color::hex(0x38bdf8, alpha));
        }

        // Right column: Translucent Dark Glassmorphism Metadata Card with prominent 104x104 PS5 cover icon
        const float gx = 594.0f;
        const float gw = SCREEN_W - kSidePad - gx; // 342 px
        const float gh = 296.0f;
        renderer_.drawRoundedRect(gx, s1Y, gw, gh, 16.0f, Color::hex(0x0b1220, 0.84f * alpha));
        renderer_.drawRoundedRectOutline(gx, s1Y, gw, gh, 16.0f, 1.1f, Color::hex(0xffffff, 0.16f * alpha));

        if (coverTex != 0) {
            renderer_.drawRoundedRect(gx + 12.0f, s1Y + 12.0f, 108.0f, 108.0f, 15.0f, Color::hex(0xffffff, 0.12f * alpha));
            renderer_.drawRoundedImage(coverTex, gx + 14.0f, s1Y + 14.0f, 104.0f, 104.0f, 13.0f, {1, 1, 1, alpha});
        }
        renderer_.drawText(I18n::tr("DESARROLLADOR", "DEVELOPER"), gx + 130.0f, s1Y + 20.0f,
                           FontWeight::Bold, 10.5f, Color::hex(0x94a3b8, alpha));
        renderer_.drawTextWrapped(hubEntry_.publisher, gx + 130.0f, s1Y + 37.0f, gw - 144.0f, 2,
                                  FontWeight::Bold, 15.0f, Color::hex(0xffffff, alpha), 1.2f);
        std::string verDateStr = "v" + hubEntry_.version +
            (hubEntry_.versionDate.empty() ? "" : (" • " + hubEntry_.versionDate));
        renderer_.drawTextTruncated(verDateStr, gx + 130.0f, s1Y + 86.0f, gw - 144.0f,
                                    FontWeight::Bold, 12.5f, Color::hex(0x7dd3fc, alpha));
        if (hubEntry_.variants.size() > 1) {
            std::string vCnt = std::to_string(hubEntry_.variants.size()) +
                               I18n::tr(" fuentes/versiones (•••)", " sources/versions (•••)");
            renderer_.drawTextTruncated(vCnt, gx + 130.0f, s1Y + 104.0f, gw - 144.0f,
                                        FontWeight::Medium, 11.0f, Color::hex(0x6ee7b7, alpha));
        }

        renderer_.drawRect(gx + 14.0f, s1Y + 128.0f, gw - 28.0f, 1.0f, Color::hex(0xffffff, 0.10f * alpha));

        float my = s1Y + 138.0f;
        auto drawGlassRow = [&](const char* k, const std::string& v, Color vc) {
            renderer_.drawText(k, gx + 14.0f, my, FontWeight::Bold, 10.5f, Color::hex(0x94a3b8, alpha));
            renderer_.drawTextTruncated(v, gx + 14.0f, my + 14.0f, gw - 28.0f, FontWeight::Medium, 12.5f, vc);
            my += 36.0f;
        };
        std::string sizeStr = hubEntry_.sizeLabel +
            (hubEntry_.dataFilesSizeBytes > 0 ? (" + Data " + CatalogManager::formatBytes(hubEntry_.dataFilesSizeBytes)) : "");
        drawGlassRow(I18n::tr("TAMAÑO / ESPACIO", "SIZE / STORAGE"), sizeStr, Color::hex(0xf1f5f9, alpha));
        std::string srcDisplay = (!hubEntry_.dataFilesUrl.empty() &&
                                  !hubEntry_.dataSourceName.empty() &&
                                  hubEntry_.dataSourceName != hubEntry_.sourceName)
            ? ("VPK: " + hubEntry_.sourceName +
               I18n::tr(" • Datos: ", " • Data: ") + hubEntry_.dataSourceName)
            : srcMeta;
        drawGlassRow(I18n::tr("ORIGEN DEL CATÁLOGO", "CATALOG SOURCE"), srcDisplay, Color::hex(0x93c5fd, alpha));

        // Plugins status inside Glassmorphism card
        renderer_.drawText(I18n::tr("PLUGINS REQUERIDOS", "REQUIRED PLUGINS"), gx + 14.0f, my,
                           FontWeight::Bold, 11.0f, Color::hex(0x94a3b8, alpha));
        if (hubEntry_.requiredPlugins.empty()) {
            renderer_.drawText(I18n::tr("Ningún plugin adicional requerido", "No extra plugins required"),
                               gx + 14.0f, my + 15.0f, FontWeight::Medium, 12.5f, Color::hex(0x6ee7b7, alpha));
        } else {
            std::string pLine;
            for (size_t i = 0; i < hubEntry_.requiredPlugins.size(); ++i) {
                if (i > 0) pLine += ", ";
                pLine += hubEntry_.requiredPlugins[i];
            }
            renderer_.drawTextTruncated(pLine, gx + 14.0f, my + 15.0f, gw - 28.0f, FontWeight::Bold, 12.5f,
                                        hubHasMissingInstallablePlugin_ ? Color::hex(0xfbbf24, alpha) : Color::hex(0x34d399, alpha));
        }

        // Scroll hint at bottom of Hero
        renderer_.drawText(I18n::tr("↓ Desliza o usa cruceta para Media, Novedades, Valoraciones e Info",
                                    "↓ Scroll or use D-Pad for Media, News, Reviews & Game Info"),
                           kSidePad, s1Y + 292.0f, FontWeight::Medium, 12.5f, Color::hex(0x94a3b8, 0.85f * alpha));

        // Contextual PS5 Popover Menu for "•••" (4 or 5 options with version/source switcher)
        if (hubMenuOpen_) {
            const bool hasVars = (hubEntry_.variants.size() > 1);
            const int menuCnt = hasVars ? 6 : 5;
            const float popW = 330.0f;
            const float popH = 16.0f + menuCnt * 41.0f;
            const float popX = std::min(moreX, SCREEN_W - kSidePad - popW);
            const float popY = std::max(kHeaderH + 6.0f, actY - popH - 10.0f);
            renderer_.drawRoundedRect(popX, popY, popW, popH, 14.0f, Color::hex(0x111827, 0.98f));
            renderer_.drawRoundedRectOutline(popX, popY, popW, popH, 14.0f, 1.4f, Color::hex(0xffffff, 0.24f));
            std::string varLbl = std::string(I18n::tr("Versiones disponibles (", "Available versions (")) +
                                 std::to_string(hubEntry_.variants.size()) +
                                 I18n::tr(" fuentes)", " sources)");
            std::string kOpts[6] = {
                I18n::tr("Valorar / Comentar", "Rate / Comment"),
                I18n::tr("Descargar Juego + Data Files", "Download Game + Data Files"),
                I18n::tr("Solo VPK / PKG base", "Base VPK / PKG only"),
                (installed && !isPlugin)
                    ? I18n::tr("Desinstalar de la PS Vita", "Uninstall from PS Vita")
                    : I18n::tr("Regenerar licencia zRIF", "Regenerate zRIF license"),
                hasVars ? varLbl : std::string(I18n::tr("Reportar error", "Report issue")),
                std::string(I18n::tr("Reportar error", "Report issue"))
            };
            for (int i = 0; i < menuCnt; ++i) {
                const bool sel = (i == hubMenuIdx_);
                const bool isReportItem = (i == menuCnt - 1);
                const float oy = popY + 8.0f + i * 41.0f;
                hubMenuRects_[i] = {popX + 8.0f, oy, popW - 16.0f, 37.0f};
                if (sel) {
                    renderer_.drawRoundedRect(hubMenuRects_[i].x, hubMenuRects_[i].y,
                                              hubMenuRects_[i].w, hubMenuRects_[i].h, 10.0f, Color::hex(0xffffff));
                }
                const Color txCol = sel ? Color::hex(0x070a10)
                    : (isReportItem ? Color::hex(0xfca5a5)
                       : ((hasVars && i == 4) ? Color::hex(0x6ee7b7) : Color::hex(0xf1f5f9)));
                renderer_.drawTextTruncated(kOpts[i], popX + 18.0f, oy + 9.0f, popW - 36.0f,
                                            sel ? FontWeight::Bold : FontWeight::Medium, 14.0f, txCol);
            }
        }
    }

    // -------------------- SECTION 2: MEDIA CAROUSEL (y = 408 .. 592) --------------------
    const float s2Y = 408.0f + sy;
    if (s2Y + 195.0f >= kHeaderH && s2Y <= SCREEN_H) {
        renderer_.drawText(I18n::tr("Media", "Media"), kSidePad, s2Y,
                           FontWeight::Bold, 21.0f,
                           hubSectionIdx_ == 1 ? Color::hex(0x38bdf8, alpha) : Color::hex(0xffffff, alpha));
        const float cardY = s2Y + 32.0f;
        const float cardW = 246.0f;
        const float cardH = 138.0f;
        const float gap = 14.0f;
        float mx = kSidePad;
        int mediaIdx = 0;

        // Position 0: ALWAYS Official YouTube Trailer card (Live SceAvPlayer H.264 stream inside VitaGL, with thumbnail/search fallback!)
        {
            UiRect r{mx, cardY, cardW, cardH};
            hubMediaCardRects_.push_back(r);
            hubTrailerRect_ = r;
            const bool foc = (hubSectionIdx_ == 1 && hubMediaFocusIdx_ == 0);
            if (foc) renderer_.drawPS5FocusRing(mx, cardY, cardW, cardH, 12.0f, renderer_.elapsedTime());

            const bool liveVideo = hubTrailerFullscreen_ && videoTrailer_.hasFrame();
            const bool hasVid = !hubTrailerVideoId_.empty();
            const VideoTrailerState vst = videoTrailer_.state();

            if (liveVideo) {
                renderer_.drawRoundedImage(videoTrailer_.textureId(), mx, cardY, cardW, cardH, 12.0f, {1, 1, 1, alpha});
                renderer_.drawRoundedRectOutline(mx, cardY, cardW, cardH, 12.0f, 1.6f, Color::hex(0xef4444, 0.95f * alpha));
                // Live badge top-left
                renderer_.drawRoundedRect(mx + 8.0f, cardY + 8.0f, 74.0f, 20.0f, 10.0f, Color::hex(0xdc2626, 0.90f * alpha));
                renderer_.drawCircle(mx + 18.0f, cardY + 18.0f, 3.5f, Color::hex(0xffffff, alpha), 10);
                renderer_.drawText(I18n::tr("EN VIVO", "LIVE"), mx + 26.0f, cardY + 12.0f,
                                   FontWeight::Bold, 10.5f, Color::hex(0xffffff, alpha));
                // Subtle bottom bar
                renderer_.drawRoundedRect(mx, cardY + cardH - 26.0f, cardW, 26.0f, 8.0f, Color::hex(0x000000, 0.60f * alpha));
                renderer_.drawText(videoTrailer_.statusLabel(), mx + cardW * 0.5f, cardY + cardH - 20.0f,
                                   FontWeight::Bold, 10.5f, Color::hex(0xffffff, alpha), 0.5f);
            } else {
                GLuint ytTex = hasVid
                    ? textures_.requestTexture("yt_" + hubTrailerVideoId_,
                                               TrailerManager::thumbnailUrl(hubTrailerVideoId_), false)
                    : coverTex;
                if (ytTex != 0) renderer_.drawRoundedImage(ytTex, mx, cardY, cardW, cardH, 12.0f, {1, 1, 1, alpha});
                else renderer_.drawRoundedRect(mx, cardY, cardW, cardH, 12.0f, Color::hex(0x111827, 0.92f * alpha));

                renderer_.drawRoundedRect(mx, cardY, cardW, cardH, 12.0f, Color::hex(0x000000, 0.44f * alpha));
                renderer_.drawRoundedRectOutline(mx, cardY, cardW, cardH, 12.0f, 1.4f,
                                                 hasVid ? Color::hex(0xef4444, 0.90f * alpha) : Color::hex(0x38bdf8, 0.75f * alpha));
                renderer_.drawCircle(mx + cardW * 0.5f, cardY + cardH * 0.44f, 22.0f, Color::hex(0xffffff, 0.88f * alpha), 24);
                renderer_.drawPlayTriangle(mx + cardW * 0.5f, cardY + cardH * 0.44f, 18.0f, Color::hex(0x070a10, alpha));
                std::string trLbl = (vst == VideoTrailerState::Searching || vst == VideoTrailerState::Buffering)
                    ? videoTrailer_.statusLabel()
                    : std::string(I18n::tr("Ver Tráiler Oficial", "Watch Official Trailer"));
                renderer_.drawText(trLbl, mx + cardW * 0.5f, cardY + cardH - 24.0f,
                                   FontWeight::Bold, 11.5f, Color::hex(0xffffff, alpha), 0.5f);
            }
            mx += cardW + gap;
            ++mediaIdx;
        }

        // Remaining items: Game screenshots (click/X opens fullscreen)
        for (size_t i = 0; i < hubGalleryUrls_.size() && mx < SCREEN_W; ++i) {
            UiRect r{mx, cardY, cardW, cardH};
            hubMediaCardRects_.push_back(r);
            const bool foc = (hubSectionIdx_ == 1 && hubMediaFocusIdx_ == mediaIdx);
            if (foc) renderer_.drawPS5FocusRing(mx, cardY, cardW, cardH, 12.0f, renderer_.elapsedTime());

            GLuint stex = textures_.requestTexture(hubEntry_.id + "_gal_" + std::to_string(i), hubGalleryUrls_[i], false);
            if (stex != 0) renderer_.drawRoundedImage(stex, mx, cardY, cardW, cardH, 12.0f, {1, 1, 1, alpha});
            else renderer_.drawRoundedRect(mx, cardY, cardW, cardH, 12.0f, Color::hex(0x1e293b, 0.85f * alpha));
            renderer_.drawRoundedRectOutline(mx, cardY, cardW, cardH, 12.0f, 1.0f, Color::hex(0xffffff, 0.18f * alpha));
            mx += cardW + gap;
            ++mediaIdx;
        }

        if (mediaIdx == 0) {
            renderer_.drawRoundedRect(kSidePad, cardY, 340.0f, cardH, 12.0f, Color::hex(0xffffff, 0.06f * alpha));
            renderer_.drawText(I18n::tr("Buscando tráiler y capturas...", "Loading trailer & screenshots..."),
                               kSidePad + 18.0f, cardY + 58.0f, FontWeight::Medium, 14.0f, Color::hex(0x94a3b8, alpha));
        }
    }

    // -------------------- SECTION 3: OFFICIAL NEWS & NOTES (y = 612 .. 792) --------------------
    const float s3Y = 612.0f + sy;
    if (s3Y + 190.0f >= kHeaderH && s3Y <= SCREEN_H) {
        renderer_.drawText(I18n::tr("Novedades y Notas", "Official News & Notes"), kSidePad, s3Y,
                           FontWeight::Bold, 21.0f,
                           hubSectionIdx_ == 2 ? Color::hex(0x38bdf8, alpha) : Color::hex(0xffffff, alpha));

        const float ny = s3Y + 32.0f;
        const float nw = (SCREEN_W - kSidePad * 2.0f - 28.0f) / 3.0f;
        const float nh = 146.0f;

        struct NewsCard {
            const char* tag;
            std::string title;
            std::string body;
            uint32_t topC1;
            uint32_t topC2;
        };
        std::string dataNote = hubEntry_.dataFilesUrl.empty()
            ? (std::string(I18n::tr("Instalación directa en ", "Direct install to ")) + hubEntry_.installPathLabel())
            : (std::string(I18n::tr("Incluye Data Files automáticos -> ", "Includes automatic Data Files -> ")) + hubEntry_.dataExtractPath);
        std::string plugNote = hubEntry_.requiredPlugins.empty()
            ? hubEntry_.requirements
            : (hubHasMissingInstallablePlugin_
                   ? (std::string(I18n::tr("Falta: ", "Missing: ")) + hubFirstMissingPlugin_ + I18n::tr(" (pulsa × para instalar)", " (press × to install)"))
                   : I18n::tr("Todos los plugins requeridos están activos.", "All required plugins are active."));

        NewsCard ncards[3] = {
            {I18n::tr("VERSIÓN", "RELEASE"),
             "v" + hubEntry_.version + (hubEntry_.versionDate.empty() ? "" : (" • " + hubEntry_.versionDate)),
             srcMeta + " • " + hubEntry_.formatLabel(), 0x1d4ed8, 0x0f172a},
            {I18n::tr("INSTALACIÓN / DATA", "INSTALL / DATA"),
             hubEntry_.dataFilesUrl.empty() ? I18n::tr("Paquete estándar", "Standard Package")
                                            : I18n::tr("VPK + Data Files", "VPK + Data Files"),
             dataNote, 0x0f766e, 0x0b1720},
            {I18n::tr("REQUISITOS / PLUGINS", "REQUIREMENTS"),
             hubHasMissingInstallablePlugin_ ? I18n::tr("Instalar plugin requerido", "Install required plugin")
                                             : I18n::tr("Compatibilidad verificada", "Compatibility verified"),
             plugNote, hubHasMissingInstallablePlugin_ ? 0xb45309u : 0x4338cau, 0x111827u}
        };

        for (int i = 0; i < 3; ++i) {
            const float cx = kSidePad + i * (nw + 14.0f);
            renderer_.drawRoundedRect(cx, ny, nw, nh, 12.0f, Color::hex(0x0f172a, 0.90f * alpha));
            renderer_.drawRoundedRectGradientH(cx, ny, nw, 54.0f, 12.0f,
                                               Color::hex(ncards[i].topC1, 0.85f * alpha),
                                               Color::hex(ncards[i].topC2, 0.90f * alpha));
            renderer_.drawRoundedRectOutline(cx, ny, nw, nh, 12.0f,
                                             (hubSectionIdx_ == 2 && i == 2 && hubHasMissingInstallablePlugin_) ? 1.8f : 1.0f,
                                             (hubSectionIdx_ == 2 && i == 2 && hubHasMissingInstallablePlugin_)
                                                 ? Color::hex(0xfbbf24, alpha) : Color::hex(0xffffff, 0.14f * alpha));
            renderer_.drawText(ncards[i].tag, cx + 14.0f, ny + 10.0f, FontWeight::Bold, 10.5f, Color::hex(0xe2e8f0, alpha));
            renderer_.drawTextTruncated(ncards[i].title, cx + 14.0f, ny + 28.0f, nw - 28.0f,
                                        FontWeight::Bold, 14.5f, Color::hex(0xffffff, alpha));
            renderer_.drawTextWrapped(ncards[i].body, cx + 14.0f, ny + 66.0f, nw - 28.0f, 3,
                                      FontWeight::Regular, 12.5f, Color::hex(0xcbd5e1, alpha), 1.25f);
            if (i == 2 && hubHasMissingInstallablePlugin_) {
                hubInstallReqPluginRect_ = {cx, ny, nw, nh};
            }
        }
    }

    // -------------------- SECTION 4: RATINGS & REVIEWS (y = 816 .. 1096) --------------------
    const float s4Y = 816.0f + sy;
    if (s4Y + 290.0f >= kHeaderH && s4Y <= SCREEN_H) {
        renderer_.drawText(I18n::tr("Valoraciones y Comentarios", "Ratings and Reviews"), kSidePad, s4Y,
                           FontWeight::Bold, 21.0f,
                           hubSectionIdx_ == 3 ? Color::hex(0x38bdf8, alpha) : Color::hex(0xffffff, alpha));

        const float ry = s4Y + 32.0f;
        const float rh = 240.0f;

        // Left Card (PS5 Store style: Big score + Sentiment + 5 Vector Stars + 5★..1★ Horizontal Bars)
        const float lx = kSidePad;
        const float lw = 356.0f;
        renderer_.drawRoundedRect(lx, ry, lw, rh, 14.0f, Color::hex(0x0f172a, 0.90f * alpha));
        renderer_.drawRoundedRectOutline(lx, ry, lw, rh, 14.0f, 1.1f, Color::hex(0xffffff, 0.14f * alpha));

        char bigScore[16];
        if (rev.voteCount > 0) sceClibSnprintf(bigScore, sizeof(bigScore), "%.2f", rev.avgRating);
        else sceClibSnprintf(bigScore, sizeof(bigScore), "--");
        renderer_.drawText(bigScore, lx + 18.0f, ry + 14.0f, FontWeight::Bold, 42.0f, Color::hex(0xffffff, alpha));

        const char* sentiment = I18n::tr("Sin votos", "No ratings");
        if (rev.voteCount > 0) {
            if (rev.avgRating >= 4.2f) sentiment = I18n::tr("Muy positivo", "Very Positive");
            else if (rev.avgRating >= 3.4f) sentiment = I18n::tr("Positivo", "Positive");
            else if (rev.avgRating >= 2.5f) sentiment = I18n::tr("Variado", "Mixed");
            else sentiment = I18n::tr("Negativo", "Negative");
        }
        renderer_.drawText(sentiment, lx + 126.0f, ry + 20.0f, FontWeight::Bold, 15.5f, Color::hex(0xfef3c7, alpha));
        char totV[48];
        sceClibSnprintf(totV, sizeof(totV), "%d %s", rev.voteCount, I18n::tr("valoraciones", "ratings"));
        renderer_.drawText(totV, lx + 126.0f, ry + 42.0f, FontWeight::Regular, 12.5f, Color::hex(0x94a3b8, alpha));

        renderer_.drawStarRating(lx + 18.0f, ry + 68.0f, 19.0f, rev.avgRating, alpha);

        // 5 horizontal breakdown bars (5★ down to 1★)
        int maxBar = std::max(1, rev.voteCount);
        for (int b = 0; b < 5; ++b) {
            const int starNum = 5 - b;
            const float by = ry + 106.0f + b * 24.0f;
            char nStr[4];
            sceClibSnprintf(nStr, sizeof(nStr), "%d", starNum);
            renderer_.drawText(nStr, lx + 18.0f, by, FontWeight::Bold, 12.5f, Color::hex(0xe2e8f0, alpha));
            renderer_.drawStar(lx + 38.0f, by + 6.5f, 5.5f, Color::hex(0xffffff, 0.85f * alpha));

            const float barX = lx + 54.0f;
            const float barW = lw - 104.0f;
            const float frac = (rev.voteCount > 0)
                ? clampf(static_cast<float>(rev.histogram[starNum - 1]) / static_cast<float>(maxBar), 0.0f, 1.0f)
                : 0.0f;
            renderer_.drawRoundedRect(barX, by + 3.0f, barW, 8.0f, 4.0f, Color::hex(0xffffff, 0.14f * alpha));
            if (frac > 0.01f) {
                renderer_.drawRoundedRect(barX, by + 3.0f, std::max(8.0f, barW * frac), 8.0f, 4.0f, Color::hex(0xffffff, alpha));
            }
            char cntStr[16];
            sceClibSnprintf(cntStr, sizeof(cntStr), "%d", rev.histogram[starNum - 1]);
            renderer_.drawText(cntStr, lx + lw - 16.0f, by, FontWeight::Regular, 11.5f,
                               Color::hex(0x94a3b8, alpha), 1.0f);
        }

        // Right Card: Multi-Language Community Comments + Rate Button + Language Chips
        const float rx = lx + lw + 14.0f;
        const float rw = SCREEN_W - kSidePad - rx;
        renderer_.drawRoundedRect(rx, ry, rw, rh, 14.0f, Color::hex(0x0f172a, 0.90f * alpha));
        renderer_.drawRoundedRectOutline(rx, ry, rw, rh, 14.0f,
                                         hubSectionIdx_ == 3 ? 1.6f : 1.1f,
                                         hubSectionIdx_ == 3 ? Color::hex(0x38bdf8, alpha) : Color::hex(0xffffff, 0.14f * alpha));

        const char* rateBtnLbl = I18n::tr("Valorar y comentar", "Rate & Comment");
        const float rateBtnW = renderer_.measureText(rateBtnLbl, FontWeight::Bold, 13.0f) + 28.0f;
        hubReviewsRect_ = {rx + 14.0f, ry + 12.0f, rateBtnW, 30.0f};
        renderer_.drawRoundedRectGradientH(hubReviewsRect_.x, hubReviewsRect_.y, rateBtnW, 30.0f, 15.0f,
                                           Color::hex(0x0070d1, alpha), Color::hex(0x38bdf8, alpha));
        renderer_.drawText(rateBtnLbl, hubReviewsRect_.x + rateBtnW * 0.5f, hubReviewsRect_.y + 7.5f,
                           FontWeight::Bold, 13.0f, Color::hex(0xffffff, alpha), 0.5f);

        // Language Filter Chips: Todos / ES / EN / FR
        static const char* const kLangLabelsEs[4] = {"Todos", "ES", "EN", "FR"};
        static const char* const kLangLabelsEn[4] = {"All", "ES", "EN", "FR"};
        static const char* const kLangIds[4] = {"all", "es", "en", "fr"};
        float fx = rx + rw - 14.0f;
        for (int li = 3; li >= 0; --li) {
            const char* lbl = I18n::isSpanish() ? kLangLabelsEs[li] : kLangLabelsEn[li];
            const float fw = renderer_.measureText(lbl, FontWeight::Bold, 11.5f) + 16.0f;
            fx -= fw;
            const bool active = (reviewsLangFilter_ == kLangIds[li]);
            hubLangFilterRects_[li] = {fx, ry + 14.0f, fw, 24.0f};
            renderer_.drawRoundedRect(fx, ry + 14.0f, fw, 24.0f, 12.0f,
                                      active ? Color::hex(0xffffff, alpha) : Color::hex(0xffffff, 0.10f * alpha));
            renderer_.drawText(lbl, fx + fw * 0.5f, ry + 19.5f, FontWeight::Bold, 11.5f,
                               active ? Color::hex(0x070a10, alpha) : Color::hex(0xcbd5e1, alpha), 0.5f);
            fx -= 6.0f;
        }

        // Community comments list (avatar circle + initial + nickname + [LANG] + vector stars + comment)
        float cy = ry + 54.0f;
        if (rev.comments.empty()) {
            renderer_.drawText(rev.loading
                                   ? I18n::tr("Cargando comentarios de la comunidad...", "Loading community reviews...")
                                   : I18n::tr("Sé el primero en valorar y comentar este título.",
                                              "Be the first to rate and review this title."),
                               rx + 16.0f, cy + 44.0f, FontWeight::Regular, 13.5f, Color::hex(0x94a3b8, alpha));
        } else {
            static const uint32_t kAvatarCols[5] = {0x0070d1, 0x059669, 0xd97706, 0x7c3aed, 0xdb2777};
            for (int i = 0; i < static_cast<int>(rev.comments.size()) && i < 3; ++i) {
                const auto& c = rev.comments[static_cast<size_t>(i)];
                renderer_.drawRoundedRect(rx + 12.0f, cy, rw - 24.0f, 54.0f, 10.0f, Color::hex(0xffffff, 0.05f * alpha));
                const uint32_t avCol = kAvatarCols[static_cast<size_t>(c.nickname.empty() ? i : c.nickname[0]) % 5];
                renderer_.drawCircle(rx + 34.0f, cy + 27.0f, 15.0f, Color::hex(avCol, 0.90f * alpha), 20);
                char initCh[2] = {c.nickname.empty() ? 'V' : static_cast<char>(std::toupper(static_cast<unsigned char>(c.nickname[0]))), '\0'};
                renderer_.drawText(initCh, rx + 34.0f, cy + 19.0f, FontWeight::Bold, 14.0f, Color::hex(0xffffff, alpha), 0.5f);

                std::string lTag = c.lang;
                for (char& ch : lTag) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
                std::string uHdr = c.nickname + "  [" + (lTag.empty() ? "EN" : lTag) + "]";
                renderer_.drawTextTruncated(uHdr, rx + 58.0f, cy + 7.0f, rw - 170.0f,
                                            FontWeight::Bold, 12.5f, Color::hex(0xe2e8f0, alpha));
                renderer_.drawStarRating(rx + rw - 88.0f, cy + 8.0f, 11.0f, static_cast<float>(c.rating), alpha);
                renderer_.drawTextTruncated(c.comment, rx + 58.0f, cy + 28.0f, rw - 80.0f,
                                            FontWeight::Regular, 12.5f, Color::hex(0xcbd5e1, alpha));
                cy += 60.0f;
            }
        }
    }

    // -------------------- SECTION 5: GAME INFO (y = 1114 .. 1356) --------------------
    const float s5Y = 1114.0f + sy;
    if (s5Y + 250.0f >= kHeaderH && s5Y <= SCREEN_H) {
        renderer_.drawText(I18n::tr("Información del juego", "Game Info"), kSidePad, s5Y,
                           FontWeight::Bold, 21.0f,
                           hubSectionIdx_ == 4 ? Color::hex(0x38bdf8, alpha) : Color::hex(0xffffff, alpha));

        const float iy = s5Y + 32.0f;
        const float ih = 200.0f;
        const float leftW = 520.0f;
        const float rightX = kSidePad + leftW + 16.0f;
        const float rightW = SCREEN_W - kSidePad - rightX;

        // Left column: Full description box (scrollable with D-Pad Up/Down at section 5)
        renderer_.drawRoundedRect(kSidePad, iy, leftW, ih, 14.0f, Color::hex(0x0f172a, 0.90f * alpha));
        renderer_.drawRoundedRectOutline(kSidePad, iy, leftW, ih, 14.0f, 1.1f, Color::hex(0xffffff, 0.14f * alpha));
        renderer_.pushScissor(kSidePad + 12.0f, iy + 10.0f, leftW - 24.0f, ih - 20.0f);
        std::string fullDesc = hubEntry_.description + "\n\n" +
            I18n::tr("Requisitos: ", "Requirements: ") + hubEntry_.requirements + "\n" +
            I18n::tr("Ruta de instalación: ", "Install path: ") + hubEntry_.installPathLabel();
        renderer_.drawTextWrapped(fullDesc, kSidePad + 16.0f, iy + 14.0f - hubDescScrollY_, leftW - 32.0f, 12,
                                  FontWeight::Regular, 13.5f, Color::hex(0xe2e8f0, alpha), 1.32f);
        renderer_.popScissor();

        // Right column: Detailed metadata table
        renderer_.drawRoundedRect(rightX, iy, rightW, ih, 14.0f, Color::hex(0x0f172a, 0.90f * alpha));
        renderer_.drawRoundedRectOutline(rightX, iy, rightW, ih, 14.0f, 1.1f, Color::hex(0xffffff, 0.14f * alpha));

        float my = iy + 14.0f;
        auto drawMetaLine = [&](const char* k, const std::string& v, Color vc) {
            renderer_.drawText(k, rightX + 14.0f, my, FontWeight::Bold, 11.5f, Color::hex(0x94a3b8, alpha));
            renderer_.drawTextTruncated(v, rightX + 126.0f, my, rightW - 140.0f, FontWeight::Medium, 12.5f, vc);
            my += 26.0f;
        };
        drawMetaLine(I18n::tr("Desarrollador", "Developer"), hubEntry_.publisher, Color::hex(0xffffff, alpha));
        drawMetaLine(I18n::tr("Versión", "Version"), "v" + hubEntry_.version, Color::hex(0x6ee7b7, alpha));
        drawMetaLine("Title ID", idPill.empty() ? hubEntry_.id : idPill, Color::hex(0xe2e8f0, alpha));
        drawMetaLine(I18n::tr("Plataforma", "Platform"), hubEntry_.platformTag(), Color::hex(0xe2e8f0, alpha));
        drawMetaLine(I18n::tr("Tamaño", "Size"), hubEntry_.sizeLabel, Color::hex(0xe2e8f0, alpha));
        drawMetaLine(I18n::tr("Fuente", "Source"), srcName, Color::hex(0x7dd3fc, alpha));
        drawMetaLine(I18n::tr("Formato", "Format"), hubEntry_.formatLabel(), Color::hex(0xcbd5e1, alpha));
    }

    renderer_.popScissor();

    // ==================== FIXED TOP HEADER BAR (Square Icon + Title + Back + Downloads) ====================
    renderer_.drawRect(0.0f, 0.0f, SCREEN_W, kHeaderH, Color::hex(0x070a10, 0.94f * alpha));
    renderer_.drawRect(0.0f, kHeaderH - 1.0f, SCREEN_W, 1.0f, Color::hex(0xffffff, 0.10f * alpha));

    const char* backLbl = I18n::tr("Volver", "Back");
    const float backW = renderer_.measureText(backLbl, FontWeight::Medium, 14.5f) + 48.0f;
    hubBackRect_ = {kSidePad, 10.0f, backW, 36.0f};
    renderer_.drawRoundedRect(hubBackRect_.x, hubBackRect_.y, hubBackRect_.w, hubBackRect_.h,
                              18.0f, Color::hex(0xffffff, 0.13f * alpha));
    renderer_.drawPsButtonGlyph(kSidePad + 20.0f, 28.0f, 18.0f, PsButton::Circle, Color::hex(0xffffff, alpha));
    renderer_.drawText(backLbl, kSidePad + 36.0f, 20.0f, FontWeight::Medium, 14.5f, Color::hex(0xffffff, alpha));

    const float hdrIconX = kSidePad + backW + 16.0f;
    if (coverTex != 0) {
        renderer_.drawRoundedImage(coverTex, hdrIconX, 11.0f, 34.0f, 34.0f, 7.0f, {1, 1, 1, alpha});
    }
    renderer_.drawTextTruncated(hubEntry_.title, hdrIconX + 44.0f, 18.0f, 520.0f,
                                FontWeight::Bold, 18.0f, Color::hex(0xffffff, alpha));

    // Right-side section progress indicator (5 vertical dots)
    for (int si = 0; si < 5; ++si) {
        const bool act = (si == hubSectionIdx_);
        renderer_.drawCircle(SCREEN_W - 11.0f, 220.0f + si * 18.0f, act ? 4.2f : 2.6f,
                             act ? Color::hex(0x38bdf8, alpha) : Color::hex(0xffffff, 0.28f * alpha), 12);
    }

    const float dlCx = SCREEN_W - 44.0f;
    hubDownloadsRect_ = {dlCx - 22.0f, 6.0f, 44.0f, 44.0f};
    renderer_.drawCircle(dlCx, 28.0f, 17.0f, Color::hex(0xffffff, 0.13f * alpha), 24);
    renderer_.drawDownloadIcon(dlCx, 28.0f, 16.0f, Color::hex(0xffffff, alpha));

    // ==================== IN-APP EMBEDDED TRAILER POP-UP MODAL (740x416, ease-out cubic ~200ms) ====================
    if (hubTrailerFullscreen_ || hubTrailerModalAnim_ > 0.005f) {
        if (hubTrailerFullscreen_) {
            videoTrailer_.setAudioEnabled(true);
            videoTrailer_.updateOnRenderThread();
        }

        const float u = 1.0f - hubTrailerModalAnim_;
        const float ease = 1.0f - u * u * u; // ease-out cubic
        const float mAlpha = ease;
        const float mScale = 0.92f + 0.08f * ease;

        // Darkened backdrop preserving Game Hub context behind modal
        renderer_.drawRect(0.0f, 0.0f, SCREEN_W, SCREEN_H, Color::hex(0x000000, 0.82f * mAlpha));

        glPushMatrix();
        glTranslatef(SCREEN_W * 0.5f, SCREEN_H * 0.5f, 0.0f);
        glScalef(mScale, mScale, 1.0f);
        glTranslatef(-SCREEN_W * 0.5f, -SCREEN_H * 0.5f, 0.0f);

        const float modalW = 740.0f;
        const float modalH = 416.0f;
        const float modalX = (SCREEN_W - modalW) * 0.5f;
        const float modalY = (SCREEN_H - modalH) * 0.5f;

        renderer_.drawRoundedRect(modalX, modalY, modalW, modalH, 16.0f, Color::hex(0x0b101b, 0.98f * mAlpha));
        renderer_.drawRoundedRectOutline(modalX, modalY, modalW, modalH, 16.0f, 1.5f, Color::hex(0xffffff, 0.22f * mAlpha));

        // Modal Header
        std::string hdrTitle = hubEntry_.title + "  •  " + I18n::tr("Tráiler Oficial", "Official Trailer");
        renderer_.drawTextTruncated(hdrTitle, modalX + 18.0f, modalY + 12.0f, modalW - 140.0f,
                                    FontWeight::Bold, 15.0f, Color::hex(0xffffff, mAlpha));

        // Close button top-right (vector X drawn in VitaGL)
        const float closeCx = modalX + modalW - 27.0f;
        const float closeCy = modalY + 21.0f;
        renderer_.drawCircle(closeCx, closeCy, 13.0f, Color::hex(0xffffff, 0.14f * mAlpha), 20);
        renderer_.drawLine(closeCx - 4.5f, closeCy - 4.5f, closeCx + 4.5f, closeCy + 4.5f, 2.0f, Color::hex(0xe2e8f0, mAlpha));
        renderer_.drawLine(closeCx + 4.5f, closeCy - 4.5f, closeCx - 4.5f, closeCy + 4.5f, 2.0f, Color::hex(0xe2e8f0, mAlpha));

        // Video viewport inside modal
        const float vidX = modalX + 12.0f;
        const float vidY = modalY + 42.0f;
        const float vidW = modalW - 24.0f;
        const float vidH = 308.0f;
        renderer_.drawRoundedRect(vidX, vidY, vidW, vidH, 10.0f, Color::hex(0x04070e, mAlpha));

        const VideoTrailerState vst = videoTrailer_.state();
        if (videoTrailer_.hasFrame()) {
            renderer_.drawRoundedImage(videoTrailer_.textureId(), vidX, vidY, vidW, vidH, 10.0f, {1, 1, 1, mAlpha});
            if (videoTrailer_.isPaused()) {
                renderer_.drawRoundedRect(vidX, vidY, vidW, vidH, 10.0f, Color::hex(0x000000, 0.36f * mAlpha));
                renderer_.drawCircle(vidX + vidW * 0.5f, vidY + vidH * 0.5f, 30.0f, Color::hex(0xffffff, 0.88f * mAlpha), 28);
                renderer_.drawPlayTriangle(vidX + vidW * 0.5f, vidY + vidH * 0.5f, 24.0f, Color::hex(0x070a10, mAlpha));
            }
        } else if (vst == VideoTrailerState::Unavailable) {
            renderer_.drawText(I18n::tr("Tráiler no disponible para reproducción directa en consola",
                                        "Trailer unavailable for direct console playback"),
                               vidX + vidW * 0.5f, vidY + vidH * 0.40f, FontWeight::Bold, 15.5f, Color::hex(0xf8fafc, mAlpha), 0.5f);
            renderer_.drawText(I18n::tr("Pulsa X para reintentar o O para volver a la ficha",
                                        "Press X to retry or O to return to the Game Hub"),
                               vidX + vidW * 0.5f, vidY + vidH * 0.51f, FontWeight::Regular, 13.0f, Color::hex(0x94a3b8, mAlpha), 0.5f);
            std::string errDet = videoTrailer_.lastError();
            if (!errDet.empty()) {
                renderer_.drawText(errDet, vidX + vidW * 0.5f, vidY + vidH * 0.62f,
                                   FontWeight::Regular, 11.5f, Color::hex(0xfca5a5, 0.85f * mAlpha), 0.5f);
            }
        } else {
            // Smooth animated spinner while resolving / buffering MP4
            const float cx = vidX + vidW * 0.5f;
            const float cy = vidY + vidH * 0.44f;
            const float t = renderer_.elapsedTime() * 4.5f;
            for (int i = 0; i < 8; ++i) {
                float ang = t + static_cast<float>(i) * (6.2831853f / 8.0f);
                float px = cx + std::cos(ang) * 20.0f;
                float py = cy + std::sin(ang) * 20.0f;
                float a = (0.20f + 0.80f * (static_cast<float>(i) / 7.0f)) * mAlpha;
                renderer_.drawCircle(px, py, 3.6f, Color::hex(0x38bdf8, a), 10);
            }
            renderer_.drawText(I18n::tr("Cargando tráiler...", "Loading trailer..."),
                               cx, cy + 36.0f, FontWeight::Bold, 15.5f, Color::hex(0xffffff, mAlpha), 0.5f);
            renderer_.drawText(videoTrailer_.statusLabel(),
                               cx, cy + 58.0f, FontWeight::Regular, 12.5f, Color::hex(0x94a3b8, mAlpha), 0.5f);
        }

        // Progress bar (mm:ss / mm:ss)
        const uint64_t curMs = videoTrailer_.currentTimeMs();
        const uint64_t durMs = videoTrailer_.durationMs();
        const float progX = modalX + 18.0f;
        const float progY = modalY + modalH - 54.0f;
        const float progW = modalW - 140.0f;
        renderer_.drawRoundedRect(progX, progY + 5.0f, progW, 6.0f, 3.0f, Color::hex(0xffffff, 0.16f * mAlpha));
        float pct = (durMs > 0) ? std::min(1.0f, static_cast<float>(curMs) / static_cast<float>(durMs)) : 0.0f;
        if (pct > 0.005f) {
            renderer_.drawRoundedRect(progX, progY + 5.0f, progW * pct, 6.0f, 3.0f, Color::hex(0x38bdf8, mAlpha));
        }
        auto fmtTime = [](uint64_t ms) {
            unsigned sec = static_cast<unsigned>(ms / 1000ULL);
            char b[16];
            sceClibSnprintf(b, sizeof(b), "%02u:%02u", sec / 60U, sec % 60U);
            return std::string(b);
        };
        std::string timeTxt = fmtTime(curMs) + " / " + (durMs > 0 ? fmtTime(durMs) : std::string("--:--"));
        renderer_.drawText(timeTxt, modalX + modalW - 18.0f, progY, FontWeight::Bold, 12.0f,
                           Color::hex(0xe2e8f0, mAlpha), 1.0f);

        // Footer Controls Legend with native VitaGL vector button icons
        const float footCy = modalY + modalH - 19.0f;
        const float footTextY = modalY + modalH - 26.0f;
        float fx = modalX + 92.0f;

        renderer_.drawCircle(fx, footCy, 9.5f, Color::hex(0x0070d1, mAlpha), 20);
        renderer_.drawLine(fx - 4.0f, footCy - 4.0f, fx + 4.0f, footCy + 4.0f, 2.0f, Color::hex(0xffffff, mAlpha));
        renderer_.drawLine(fx + 4.0f, footCy - 4.0f, fx - 4.0f, footCy + 4.0f, 2.0f, Color::hex(0xffffff, mAlpha));
        const char* pauseLbl = I18n::tr("Pausar / Reanudar", "Pause / Resume");
        renderer_.drawText(pauseLbl, fx + 15.0f, footTextY, FontWeight::Medium, 12.5f, Color::hex(0xe2e8f0, mAlpha));
        fx += 15.0f + renderer_.measureText(pauseLbl, FontWeight::Medium, 12.5f) + 34.0f;

        renderer_.drawRoundedRect(fx, footCy - 9.0f, 22.0f, 18.0f, 6.0f, Color::hex(0x1e293b, mAlpha));
        renderer_.drawRoundedRectOutline(fx, footCy - 9.0f, 22.0f, 18.0f, 6.0f, 1.2f, Color::hex(0x94a3b8, 0.85f * mAlpha));
        renderer_.drawText("L", fx + 11.0f, footCy - 6.0f, FontWeight::Bold, 11.0f, Color::hex(0xffffff, mAlpha), 0.5f);
        renderer_.drawRoundedRect(fx + 26.0f, footCy - 9.0f, 22.0f, 18.0f, 6.0f, Color::hex(0x1e293b, mAlpha));
        renderer_.drawRoundedRectOutline(fx + 26.0f, footCy - 9.0f, 22.0f, 18.0f, 6.0f, 1.2f, Color::hex(0x94a3b8, 0.85f * mAlpha));
        renderer_.drawText("R", fx + 37.0f, footCy - 6.0f, FontWeight::Bold, 11.0f, Color::hex(0xffffff, mAlpha), 0.5f);
        const char* seekLbl = I18n::tr("Retroceder / Avanzar 10s", "Seek -10s / +10s");
        renderer_.drawText(seekLbl, fx + 55.0f, footTextY, FontWeight::Medium, 12.5f, Color::hex(0xe2e8f0, mAlpha));
        fx += 55.0f + renderer_.measureText(seekLbl, FontWeight::Medium, 12.5f) + 34.0f;

        renderer_.drawCircle(fx, footCy, 9.5f, Color::hex(0xef4444, mAlpha), 20);
        renderer_.drawCircleOutline(fx, footCy, 5.0f, 1.8f, Color::hex(0xffffff, mAlpha), 20);
        renderer_.drawText(I18n::tr("Cerrar vídeo", "Close video"), fx + 15.0f, footTextY,
                           FontWeight::Medium, 12.5f, Color::hex(0xe2e8f0, mAlpha));

        glPopMatrix();
    }

    // ==================== FULLSCREEN SCREENSHOT VIEWER (ease-out cubic ~200ms) ====================
    {
        const int showImgIdx = (hubFullscreenMediaIdx_ >= 0) ? hubFullscreenMediaIdx_ : hubLastFullscreenMediaIdx_;
        if ((hubFullscreenMediaIdx_ >= 0 || hubImgModalAnim_ > 0.005f) &&
            showImgIdx >= 0 && showImgIdx < static_cast<int>(hubGalleryUrls_.size())) {
            const float u = 1.0f - hubImgModalAnim_;
            const float ease = 1.0f - u * u * u;
            const float iAlpha = ease;
            const float iScale = 0.92f + 0.08f * ease;

            renderer_.drawRect(0.0f, 0.0f, SCREEN_W, SCREEN_H, Color::hex(0x04070e, 0.94f * iAlpha));

            glPushMatrix();
            glTranslatef(SCREEN_W * 0.5f, SCREEN_H * 0.5f, 0.0f);
            glScalef(iScale, iScale, 1.0f);
            glTranslatef(-SCREEN_W * 0.5f, -SCREEN_H * 0.5f, 0.0f);

            GLuint ftex = textures_.requestTexture(
                hubEntry_.id + "_gal_" + std::to_string(showImgIdx),
                hubGalleryUrls_[static_cast<size_t>(showImgIdx)], false);
            if (ftex != 0) {
                renderer_.drawRoundedImage(ftex, 40.0f, 32.0f, SCREEN_W - 80.0f, SCREEN_H - 88.0f, 12.0f, {1, 1, 1, iAlpha});
            }
            char idxBuf[64];
            sceClibSnprintf(idxBuf, sizeof(idxBuf), "%d / %d  •  L1/R1 %s  •  ○ %s",
                            showImgIdx + 1, static_cast<int>(hubGalleryUrls_.size()),
                            I18n::tr("Cambiar", "Switch"), I18n::tr("Cerrar", "Close"));
            renderer_.drawText(idxBuf, SCREEN_W * 0.5f, SCREEN_H - 36.0f, FontWeight::Bold, 14.0f,
                               Color::hex(0xe2e8f0, iAlpha), 0.5f);

            glPopMatrix();
        }
    }
}

void PS5StoreUI::renderSearchOverlay() {
    if (!searchOpen_) return;

    renderer_.drawRect(0.0f, 0.0f, SCREEN_W, SCREEN_H, Color::hex(0x070a10, 0.97f));
    renderer_.drawRoundedRect(kSidePad, 18.0f, 760.0f, 48.0f, 24.0f, Color::hex(0xffffff, 0.11f));
    renderer_.drawRoundedRectOutline(kSidePad, 18.0f, 760.0f, 48.0f, 24.0f, 1.5f, Color::hex(0xffffff, 0.36f));
    renderer_.drawSearchIcon(kSidePad + 26.0f, 42.0f, 20.0f, Color::hex(0xffffff, 0.85f));

    if (searchQuery_.empty()) {
        renderer_.drawText(I18n::tr("Pulsa △ para abrir el teclado (título, Title ID, port, plugin)...",
                                    "Press △ to open keyboard (title, Title ID, port, plugin)..."),
                           kSidePad + 52.0f, 33.0f, FontWeight::Regular, 15.5f, Color::hex(0x94a3b8));
    } else {
        renderer_.drawText(searchQuery_, kSidePad + 52.0f, 32.0f, FontWeight::Medium, 17.5f, Color::hex(0xffffff));
    }

    renderer_.drawRoundedRect(800.0f, 18.0f, 134.0f, 48.0f, 24.0f, Color::hex(0xffffff, 0.14f));
    renderer_.drawPsButtonGlyph(828.0f, 42.0f, 19.0f, PsButton::Circle, Color::hex(0xffffff));
    renderer_.drawText(I18n::tr("Cancelar", "Cancel"), 848.0f, 34.0f, FontWeight::Medium, 15.0f, Color::hex(0xffffff));

    std::string stLine = searchQuery_.empty()
        ? (std::to_string(searchTotal_) + I18n::tr(" títulos • △ Teclado • R1 Ordenar", " titles • △ Keyboard • R1 Sort"))
        : (std::to_string(searchTotal_) + I18n::tr(" resultados para \"", " results for \"") + searchQuery_ + "\"");
    renderer_.drawText(stLine, kSidePad, 78.0f, FontWeight::Regular, 14.0f, Color::hex(0x94a3b8));

    // Interactive Sort pill in Search overlay (top-right, D-Pad Up, R1, or Touch)
    std::string sortText = std::string(I18n::tr("Ordenar: ", "Sort: ")) + sortModeLabel();
    const float sortW = renderer_.measureText(sortText, FontWeight::Medium, 13.0f) + 34.0f;
    const float sortX = SCREEN_W - kSidePad - sortW;
    const float sortY = 73.0f;
    searchSortPillRect_ = {sortX, sortY - 2.0f, sortW, 28.0f};
    if (searchSortFocused_) {
        renderer_.drawPS5PillFocusRing(sortX, sortY, sortW, 24.0f, renderer_.elapsedTime());
    }
    renderer_.drawRoundedRect(sortX, sortY, sortW, 24.0f, 12.0f,
                              searchSortFocused_ ? Color::hex(0xffffff) : Color::hex(0x0070d1, 0.24f));
    renderer_.drawRoundedRectOutline(sortX, sortY, sortW, 24.0f, 12.0f, 1.1f,
                                     searchSortFocused_ ? Color::hex(0xffffff) : Color::hex(0x38bdf8, 0.68f));
    renderer_.drawText(sortText, sortX + 12.0f, sortY + 4.5f,
                       searchSortFocused_ ? FontWeight::Bold : FontWeight::Medium, 13.0f,
                       searchSortFocused_ ? Color::hex(0x070a10) : Color::hex(0xe0f2fe));
    const float sChevX = sortX + sortW - 14.0f;
    const float sChevY = sortY + 11.5f;
    const Color sChevCol = searchSortFocused_ ? Color::hex(0x070a10) : Color::hex(0x7dd3fc);
    renderer_.drawLine(sChevX - 4.0f, sChevY - 2.0f, sChevX, sChevY + 2.5f, 1.7f, sChevCol);
    renderer_.drawLine(sChevX, sChevY + 2.5f, sChevX + 4.0f, sChevY - 2.0f, 1.7f, sChevCol);

    const int cols = 5;
    const float cellW = kTileSize + kTileGap;
    const float cellH = kTileSize + 24.0f;
    const float gridTop = 112.0f;
    if (!touchScrollControl_) {
        const int focusRow = searchFocusIdx_ / cols;
        const float targetScroll = std::max(0.0f, gridTop + (focusRow + 1) * cellH - kContentSafeBottom);
        searchScrollY_ = lerpf(searchScrollY_, targetScroll, expSmoothAlpha(lastDt_, 14.0f));
    }

    renderer_.pushScissor(0.0f, 102.0f, SCREEN_W, SCREEN_H - 102.0f - kBottomBarH);
    const float y0 = gridTop - searchScrollY_;
    const int totalRows = static_cast<int>((searchResults_.size() + cols - 1) / cols);
    const int firstRow = std::max(0, static_cast<int>((searchScrollY_ - 30.0f) / cellH) - 1);
    const int lastRow = std::min(totalRows - 1,
                                 static_cast<int>((searchScrollY_ + (SCREEN_H - kBottomBarH - gridTop)) / cellH) + 1);
    const size_t startIdx = static_cast<size_t>(firstRow * cols);
    const size_t endIdx = std::min(searchResults_.size(), static_cast<size_t>((lastRow + 1) * cols));

    int drawFocused = -1;
    for (size_t i = startIdx; i < endIdx; ++i) {
        int r = static_cast<int>(i) / cols;
        int c = static_cast<int>(i) % cols;
        float cx = kGridSidePad + c * cellW;
        float cy = y0 + r * cellH;
        if (cy + cellH < 90.0f || cy > SCREEN_H - kBottomBarH) continue;
        if (!searchSortFocused_ && static_cast<int>(i) == searchFocusIdx_) { drawFocused = static_cast<int>(i); continue; }
        renderCoverCard(searchResults_[i], cx, cy, kTileSize, kTileSize, false, 1.0f, true);
    }
    if (drawFocused >= 0) {
        int r = drawFocused / cols;
        int c = drawFocused % cols;
        renderCoverCard(searchResults_[static_cast<size_t>(drawFocused)],
                        kGridSidePad + c * cellW, y0 + r * cellH, kTileSize, kTileSize, true, 1.055f, true);
    }
    renderer_.popScissor();
    renderFooterBar();
}

void PS5StoreUI::renderFavoritesOverlay() {
    if (!favoritesOpen_) return;

    renderer_.drawRect(0.0f, 0.0f, SCREEN_W, SCREEN_H, Color::hex(0x070a10, 0.97f));
    renderer_.drawHeartIcon(kSidePad + 14.0f, 40.0f, 22.0f, Color::hex(0xef4444), true);
    renderer_.drawText(I18n::tr("Favoritos", "Favorites"), kSidePad + 36.0f, 26.0f,
                       FontWeight::Bold, 24.0f, Color::hex(0xffffff));

    favCloseRect_ = {SCREEN_W - kSidePad - 134.0f, 18.0f, 134.0f, 44.0f};
    renderer_.drawRoundedRect(favCloseRect_.x, favCloseRect_.y, favCloseRect_.w, favCloseRect_.h,
                              22.0f, Color::hex(0xffffff, 0.14f));
    renderer_.drawPsButtonGlyph(favCloseRect_.x + 26.0f, 40.0f, 18.0f, PsButton::Circle, Color::hex(0xffffff));
    renderer_.drawText(I18n::tr("Volver", "Back"), favCloseRect_.x + 48.0f, 32.0f,
                       FontWeight::Medium, 15.0f, Color::hex(0xffffff));

    if (favoriteItems_.empty()) {
        renderer_.drawText(I18n::tr("Aún no tienes juegos en favoritos.", "You don't have any favorite games yet."),
                           SCREEN_W * 0.5f, 240.0f, FontWeight::Bold, 18.5f, Color::hex(0xe2e8f0), 0.5f);
        renderer_.drawText(I18n::tr("Pulsa ♡ en cualquier ficha para añadirlos",
                                    "Press ♡ on any title to add it"),
                           SCREEN_W * 0.5f, 272.0f, FontWeight::Regular, 14.5f, Color::hex(0x94a3b8), 0.5f);
    } else {
        const int cols = 5;
        const float cellW = kTileSize + kTileGap;
        const float cellH = kTileSize + 24.0f;
        const float gridTop = 96.0f;
        if (!touchScrollControl_) {
            const int focusRow = favFocusIdx_ / cols;
            const float targetScroll = std::max(0.0f, gridTop + (focusRow + 1) * cellH - kContentSafeBottom);
            favScrollY_ = lerpf(favScrollY_, targetScroll, expSmoothAlpha(lastDt_, 14.0f));
        }

        renderer_.pushScissor(0.0f, 84.0f, SCREEN_W, SCREEN_H - 84.0f - kBottomBarH);
        const float y0 = gridTop - favScrollY_;
        int drawFoc = -1;
        for (size_t i = 0; i < favoriteItems_.size(); ++i) {
            int r = static_cast<int>(i) / cols;
            int c = static_cast<int>(i) % cols;
            float cx = kGridSidePad + c * cellW;
            float cy = y0 + r * cellH;
            if (cy + cellH < 70.0f || cy > SCREEN_H - kBottomBarH) continue;
            if (static_cast<int>(i) == favFocusIdx_) { drawFoc = static_cast<int>(i); continue; }
            renderCoverCard(favoriteItems_[i], cx, cy, kTileSize, kTileSize, false, 1.0f, true);
        }
        if (drawFoc >= 0) {
            int r = drawFoc / cols;
            int c = drawFoc % cols;
            renderCoverCard(favoriteItems_[static_cast<size_t>(drawFoc)],
                            kGridSidePad + c * cellW, y0 + r * cellH, kTileSize, kTileSize, true, 1.055f, true);
        }
        renderer_.popScissor();
    }
    renderFooterBar();
}

void PS5StoreUI::renderDownloadsDrawer(float dt) {
    (void)dt;
    drawerActionHits_.clear();
    drawerClearHistRect_ = {};
    drawerCoverPauseRect_ = {};
    drawerCoverRefreshRect_ = {};
    if (drawerAnim_ <= 0.01f) return;

    renderer_.drawRect(0.0f, 0.0f, SCREEN_W, SCREEN_H, Color::hex(0x000000, 0.58f * drawerAnim_));
    const float panelX = SCREEN_W - kDrawerW * drawerAnim_;
    renderer_.drawRect(panelX, 0.0f, kDrawerW, SCREEN_H, Color::hex(0x0b111e, 0.97f));
    renderer_.drawRect(panelX, 0.0f, 1.4f, SCREEN_H, Color::hex(0xffffff, 0.16f));

    renderer_.drawDownloadIcon(panelX + 26.0f, 34.0f, 20.0f, Color::hex(0x38bdf8));
    renderer_.drawText(I18n::tr("Descargas", "Downloads"), panelX + 46.0f, 23.0f,
                       FontWeight::Bold, 19.0f, Color::hex(0xffffff));

    const char* clrLbl = I18n::tr("Limpiar historial", "Clear history");
    const float chW = renderer_.measureText(clrLbl, FontWeight::Medium, 12.5f) + 24.0f;
    const float chH = 30.0f;
    const float chX = panelX + kDrawerW - 58.0f - chW;
    const float chY = 19.0f;
    drawerClearHistRect_ = {chX - 4.0f, chY - 4.0f, chW + 8.0f, chH + 8.0f};
    renderer_.drawRoundedRect(chX, chY, chW, chH, 15.0f, Color::hex(0xffffff, 0.11f));
    renderer_.drawRoundedRectOutline(chX, chY, chW, chH, 15.0f, 1.0f, Color::hex(0xffffff, 0.20f));
    renderer_.drawText(clrLbl, chX + chW * 0.5f, chY + 7.5f, FontWeight::Medium, 12.5f, Color::hex(0xe2e8f0), 0.5f);

    drawerCloseRect_ = {panelX + kDrawerW - 52.0f, 12.0f, 44.0f, 44.0f};
    renderer_.drawCircle(panelX + kDrawerW - 30.0f, 34.0f, 16.0f, Color::hex(0xffffff, 0.14f), 20);
    renderer_.drawPsButtonGlyph(panelX + kDrawerW - 30.0f, 34.0f, 17.0f, PsButton::Circle, Color::hex(0xffffff));

    renderer_.drawRect(panelX + 20.0f, 64.0f, kDrawerW - 40.0f, 1.0f, Color::hex(0xffffff, 0.12f));

    // Dedicated pinned "Caché de portadas" (Cover Art Cache) card at top of Downloads Drawer
    const CoverPrefetchProgress cp = textures_.getBackgroundPrefetchProgress();
    const bool showCoverCard = (cp.active || cp.total > 0);
    float listTopY = 72.0f;
    if (showCoverCard) {
        const float ccX = panelX + 18.0f;
        const float ccY = 74.0f;
        const float ccW = kDrawerW - 36.0f;
        const float ccH = 104.0f;
        const bool covDone = !cp.active;
        const Color accentCol = covDone ? Color::hex(0x34d399)
                                        : (cp.paused ? Color::hex(0xfbbf24) : Color::hex(0x38bdf8));

        renderer_.drawRoundedRect(ccX, ccY, ccW, ccH, 12.0f, Color::hex(0x0070d1, 0.12f));
        renderer_.drawRoundedRectOutline(ccX, ccY, ccW, ccH, 12.0f, 1.2f, accentCol.withAlpha(0.45f));

        renderer_.drawText(I18n::tr("Caché de portadas", "Cover Art Cache"),
                           ccX + 12.0f, ccY + 10.0f, FontWeight::Bold, 15.0f, Color::hex(0xffffff));
        const int pctShow = covDone ? 100 : cp.percent;
        renderer_.drawText(std::to_string(pctShow) + "%", ccX + ccW - 12.0f, ccY + 10.0f,
                           FontWeight::Bold, 14.5f, accentCol, 1.0f);

        const float barW = ccW - 24.0f;
        renderer_.drawRoundedRect(ccX + 12.0f, ccY + 35.0f, barW, 7.0f, 3.5f, Color::hex(0xffffff, 0.14f));
        const float fillW = barW * (static_cast<float>(pctShow) / 100.0f);
        if (fillW > 2.0f) {
            if (covDone) {
                renderer_.drawRoundedRect(ccX + 12.0f, ccY + 35.0f, fillW, 7.0f, 3.5f, Color::hex(0x34d399));
            } else if (cp.paused) {
                renderer_.drawRoundedRect(ccX + 12.0f, ccY + 35.0f, fillW, 7.0f, 3.5f, Color::hex(0xfbbf24));
            } else {
                renderer_.drawRoundedRectGradientH(ccX + 12.0f, ccY + 35.0f, fillW, 7.0f, 3.5f,
                                                   Color::hex(0x0070d1), Color::hex(0x7dd3fc));
            }
        }

        const std::string statusLine = covDone
            ? (std::to_string(cp.total) + " / " + std::to_string(cp.total) +
               I18n::tr(" portadas • Completado al 100%", " covers • 100% completed"))
            : (std::to_string(cp.completed) + " / " + std::to_string(cp.total) +
               (cp.paused ? I18n::tr(" portadas • En pausa", " covers • Paused")
                          : I18n::tr(" portadas • En segundo plano...", " covers • Syncing...")));
        renderer_.drawTextTruncated(statusLine, ccX + 12.0f, ccY + 49.0f, ccW - 24.0f,
                                    FontWeight::Regular, 12.0f, Color::hex(0xcbd5e1));

        // Quick action buttons: Refresh + Pause/Resume
        const float btnH = 26.0f;
        const float btnY = ccY + 71.0f;
        const char* refLbl = I18n::tr("Refrescar", "Refresh");
        const float refW = renderer_.measureText(refLbl, FontWeight::Medium, 12.0f) + 22.0f;
        const float refX = ccX + ccW - 10.0f - refW;
        renderer_.drawRoundedRect(refX, btnY, refW, btnH, 13.0f, Color::hex(0xffffff, 0.13f));
        renderer_.drawRoundedRectOutline(refX, btnY, refW, btnH, 13.0f, 1.0f, Color::hex(0xffffff, 0.24f));
        renderer_.drawText(refLbl, refX + refW * 0.5f, btnY + 5.5f, FontWeight::Medium, 12.0f, Color::hex(0xffffff), 0.5f);
        drawerCoverRefreshRect_ = {refX - 4.0f, btnY - 4.0f, refW + 8.0f, btnH + 8.0f};

        if (cp.active) {
            const char* pLbl = cp.paused ? I18n::tr("Reanudar", "Resume") : I18n::tr("Pausar", "Pause");
            const float pW = renderer_.measureText(pLbl, FontWeight::Bold, 12.0f) + 22.0f;
            const float pX = refX - 8.0f - pW;
            renderer_.drawRoundedRect(pX, btnY, pW, btnH, 13.0f,
                                      cp.paused ? Color::hex(0x0070d1, 0.85f) : Color::hex(0xf59e0b, 0.28f));
            renderer_.drawRoundedRectOutline(pX, btnY, pW, btnH, 13.0f, 1.0f,
                                             cp.paused ? Color::hex(0x7dd3fc, 0.85f) : Color::hex(0xfbbf24, 0.72f));
            renderer_.drawText(pLbl, pX + pW * 0.5f, btnY + 5.5f, FontWeight::Bold, 12.0f, Color::hex(0xffffff), 0.5f);
            drawerCoverPauseRect_ = {pX - 4.0f, btnY - 4.0f, pW + 8.0f, btnH + 8.0f};
        }

        listTopY = ccY + ccH + 10.0f;
    }

    const auto tasks = bgdl_.getTasksSnapshot();
    renderer_.pushScissor(panelX, listTopY, kDrawerW, SCREEN_H - listTopY - 58.0f);

    if (tasks.empty()) {
        const float emptyY = showCoverCard ? 268.0f : 224.0f;
        renderer_.drawText(I18n::tr("Sin descargas activas", "No active downloads"),
                           panelX + kDrawerW * 0.5f, emptyY, FontWeight::Medium, 16.0f, Color::hex(0x94a3b8), 0.5f);
        renderer_.drawText(I18n::tr("Las descargas en curso aparecerán aquí", "Active downloads will appear here"),
                           panelX + kDrawerW * 0.5f, emptyY + 28.0f, FontWeight::Regular, 13.5f, Color::hex(0x64748b), 0.5f);
    } else {
        float iy = listTopY + 6.0f - drawerScrollY_;
        for (size_t idx = 0; idx < tasks.size(); ++idx) {
            const auto& t = tasks[idx];
            const bool done = (t.state == TaskState::Completed);
            const bool fail = (t.state == TaskState::Failed);
            const bool active = !done && !fail;
            const bool selected = (static_cast<int>(idx) == drawerFocusIdx_);

            const float cardW = kDrawerW - 36.0f;
            const float cardH = 104.0f;
            if (iy + cardH >= 64.0f && iy <= SCREEN_H - 58.0f) {
                renderer_.drawRoundedRect(panelX + 18.0f, iy, cardW, cardH, 12.0f,
                                          Color::hex(0xffffff, selected ? 0.11f : 0.06f));
                renderer_.drawRoundedRectOutline(panelX + 18.0f, iy, cardW, cardH, 12.0f,
                                                 selected ? 1.8f : 1.0f,
                                                 selected ? Color::hex(0xffffff, 0.85f) : Color::hex(0xffffff, 0.12f));

                renderer_.drawTextTruncated(t.title, panelX + 30.0f, iy + 11.0f, cardW - 82.0f,
                                            FontWeight::Bold, 15.0f, Color::hex(0xffffff));

                const Color pctCol = fail ? Color::hex(0xf87171) : (done ? Color::hex(0x6ee7b7) : Color::hex(0x7dd3fc));
                renderer_.drawText(std::to_string(t.progressPct) + "%",
                                   panelX + 18.0f + cardW - 12.0f, iy + 11.0f,
                                   FontWeight::Bold, 14.5f, pctCol, 1.0f);

                const float barW = cardW - 24.0f;
                renderer_.drawRoundedRect(panelX + 30.0f, iy + 37.0f, barW, 7.0f, 3.5f, Color::hex(0xffffff, 0.14f));
                const float fillW = barW * (static_cast<float>(t.progressPct) / 100.0f);
                if (fillW > 2.0f) {
                    if (done) renderer_.drawRoundedRect(panelX + 30.0f, iy + 37.0f, fillW, 7.0f, 3.5f, Color::hex(0x34d399));
                    else if (fail) renderer_.drawRoundedRect(panelX + 30.0f, iy + 37.0f, fillW, 7.0f, 3.5f, Color::hex(0xef4444));
                    else renderer_.drawRoundedRectGradientH(panelX + 30.0f, iy + 37.0f, fillW, 7.0f, 3.5f,
                                                            Color::hex(0x0070d1), Color::hex(0xffffff));
                }

                renderer_.drawTextTruncated(t.statusText, panelX + 30.0f, iy + 52.0f, cardW - 110.0f,
                                            FontWeight::Regular, 12.5f, Color::hex(0x94a3b8));
                std::string rightMeta = !t.speedLabel.empty() ? t.speedLabel : t.sizeLabel;
                renderer_.drawText(rightMeta, panelX + 18.0f + cardW - 12.0f, iy + 52.0f,
                                   FontWeight::Medium, 12.5f, Color::hex(0xcbd5e1), 1.0f);

                const std::string key = !t.taskId.empty() ? t.taskId : t.id;
                const float cBtnW = active ? 104.0f : 96.0f;
                const float cBtnH = 26.0f;
                const float cBtnX = panelX + 18.0f + cardW - cBtnW - 10.0f;
                const float cBtnY = iy + 72.0f;

                if (active) {
                    renderer_.drawRoundedRect(cBtnX, cBtnY, cBtnW, cBtnH, 13.0f, Color::hex(0xef4444, 0.30f));
                    renderer_.drawRoundedRectOutline(cBtnX, cBtnY, cBtnW, cBtnH, 13.0f, 1.0f, Color::hex(0xf87171, 0.72f));
                    renderer_.drawText(I18n::tr("✕ Cancelar", "✕ Cancel"), cBtnX + cBtnW * 0.5f, cBtnY + 5.5f,
                                       FontWeight::Bold, 12.5f, Color::hex(0xffffff), 0.5f);
                    drawerActionHits_.push_back({{cBtnX - 6.0f, cBtnY - 4.0f, cBtnW + 12.0f, cBtnH + 8.0f}, key, true});
                } else {
                    renderer_.drawRoundedRect(cBtnX, cBtnY, cBtnW, cBtnH, 13.0f, Color::hex(0xffffff, 0.12f));
                    renderer_.drawRoundedRectOutline(cBtnX, cBtnY, cBtnW, cBtnH, 13.0f, 1.0f, Color::hex(0xffffff, 0.24f));
                    renderer_.drawText(I18n::tr("✕ Quitar", "✕ Remove"), cBtnX + cBtnW * 0.5f, cBtnY + 5.5f,
                                       FontWeight::Medium, 12.5f, Color::hex(0xe2e8f0), 0.5f);
                    drawerActionHits_.push_back({{cBtnX - 6.0f, cBtnY - 4.0f, cBtnW + 12.0f, cBtnH + 8.0f}, key, false});
                }
            }
            iy += cardH + 10.0f;
        }
    }

    renderer_.popScissor();

    renderer_.drawRect(panelX + 20.0f, SCREEN_H - 54.0f, kDrawerW - 40.0f, 1.0f, Color::hex(0xffffff, 0.12f));
    const bool permDaemon = bgdl_.isUsingPermanentDaemonProxy();
    const bool proxyOn = bgdl_.isDaemonProxyAlive();
    renderer_.drawCircle(panelX + 28.0f, SCREEN_H - 27.0f, 5.0f,
                         permDaemon ? Color::hex(0x34d399) : (proxyOn ? Color::hex(0x38bdf8) : Color::hex(0x94a3b8)), 12);
    renderer_.drawText(permDaemon ? I18n::tr("Segundo plano activo", "Background daemon active")
                                  : (proxyOn ? I18n::tr("Proxy BGDL activo", "BGDL proxy active")
                                             : I18n::tr("Modo directo", "Direct mode")),
                       panelX + 40.0f, SCREEN_H - 35.0f, FontWeight::Medium, 13.5f,
                       permDaemon ? Color::hex(0x6ee7b7) : (proxyOn ? Color::hex(0x7dd3fc) : Color::hex(0x94a3b8)));
    renderer_.drawText(ux0FreeText_ + I18n::tr(" libres", " free"), panelX + kDrawerW - 22.0f, SCREEN_H - 35.0f,
                       FontWeight::Bold, 13.5f, Color::hex(0xffffff), 1.0f);
}

void PS5StoreUI::renderUninstallConfirmModal() {
    if (!uninstallModalOpen_) return;

    renderer_.drawRect(0.0f, 0.0f, SCREEN_W, SCREEN_H, Color::hex(0x020409, 0.82f));
    const float mw = 540.0f, mh = 232.0f;
    const float mx = (SCREEN_W - mw) * 0.5f, my = (SCREEN_H - mh) * 0.5f;

    renderer_.drawRoundedRect(mx, my, mw, mh, 16.0f, Color::hex(0x0f172a, 0.98f));
    renderer_.drawRoundedRectOutline(mx, my, mw, mh, 16.0f, 1.5f, Color::hex(0xf87171, 0.45f));

    const std::string qTitle = std::string(I18n::tr("¿Desinstalar ", "Uninstall ")) +
                               hubEntry_.title +
                               I18n::tr(" y borrar todos sus datos?", " and delete all its data?");
    renderer_.drawTextWrapped(qTitle, mx + 28.0f, my + 22.0f, mw - 56.0f, 2,
                              FontWeight::Bold, 19.5f, Color::hex(0xffffff), 1.22f);

    const std::string detail = (hubEntry_.platform == PlatformKind::Port || hubEntry_.platform == PlatformKind::Homebrew)
        ? I18n::tr("Se eliminará la burbuja de LiveArea, la aplicación (ux0:app/) y sus Data Files en ux0:data/.",
                   "This will remove the LiveArea bubble, app files (ux0:app/), and its Data Files in ux0:data/.")
        : I18n::tr("Se eliminará la burbuja de LiveArea, la aplicación, parches y licencias asociadas.",
                   "This will remove the LiveArea bubble, application, patches, and associated licenses.");
    renderer_.drawTextWrapped(detail, mx + 28.0f, my + 84.0f, mw - 56.0f, 2,
                              FontWeight::Regular, 14.0f, Color::hex(0xcbd5e1), 1.28f);

    const float btnY = my + mh - 66.0f;
    uninstallConfirmRect_ = {mx + 28.0f, btnY, 228.0f, 44.0f};
    uninstallCancelRect_ = {mx + mw - 28.0f - 228.0f, btnY, 228.0f, 44.0f};

    if (uninstallModalFocus_ == 0) {
        renderer_.drawPS5PillFocusRing(uninstallConfirmRect_.x, uninstallConfirmRect_.y,
                                       uninstallConfirmRect_.w, uninstallConfirmRect_.h, renderer_.elapsedTime());
    }
    renderer_.drawRoundedRect(uninstallConfirmRect_.x, uninstallConfirmRect_.y,
                              uninstallConfirmRect_.w, uninstallConfirmRect_.h, 22.0f, Color::hex(0xdc2626));
    renderer_.drawText(I18n::tr("Sí, desinstalar", "Yes, uninstall"),
                       uninstallConfirmRect_.x + uninstallConfirmRect_.w * 0.5f, btnY + 12.0f,
                       FontWeight::Bold, 16.5f, Color::hex(0xffffff), 0.5f);

    if (uninstallModalFocus_ == 1) {
        renderer_.drawPS5PillFocusRing(uninstallCancelRect_.x, uninstallCancelRect_.y,
                                       uninstallCancelRect_.w, uninstallCancelRect_.h, renderer_.elapsedTime());
    }
    renderer_.drawRoundedRect(uninstallCancelRect_.x, uninstallCancelRect_.y,
                              uninstallCancelRect_.w, uninstallCancelRect_.h, 22.0f, Color::hex(0xffffff, 0.16f));
    renderer_.drawText(I18n::tr("Cancelar", "Cancel"),
                       uninstallCancelRect_.x + uninstallCancelRect_.w * 0.5f, btnY + 12.0f,
                       FontWeight::Bold, 16.5f, Color::hex(0xffffff), 0.5f);
}

void PS5StoreUI::renderLowSpaceModal() {
    if (!lowSpaceModalOpen_) return;

    renderer_.drawRect(0.0f, 0.0f, SCREEN_W, SCREEN_H, Color::hex(0x020409, 0.84f));
    const float mw = 560.0f, mh = 236.0f;
    const float mx = (SCREEN_W - mw) * 0.5f, my = (SCREEN_H - mh) * 0.5f;

    renderer_.drawRoundedRect(mx, my, mw, mh, 16.0f, Color::hex(0x0f172a, 0.98f));
    renderer_.drawRoundedRectOutline(mx, my, mw, mh, 16.0f, 1.6f, Color::hex(0xf59e0b, 0.65f));

    // Crisp vector amber warning triangle icon in header
    const float icx = mx + 36.0f;
    const float icy = my + 36.0f;
    renderer_.drawLine(icx, icy - 10.0f, icx - 10.0f, icy + 8.0f, 2.2f, Color::hex(0xfbbf24));
    renderer_.drawLine(icx, icy - 10.0f, icx + 10.0f, icy + 8.0f, 2.2f, Color::hex(0xfbbf24));
    renderer_.drawLine(icx - 10.0f, icy + 8.0f, icx + 10.0f, icy + 8.0f, 2.2f, Color::hex(0xfbbf24));
    renderer_.drawLine(icx, icy - 4.0f, icx, icy + 2.5f, 2.2f, Color::hex(0xfef3c7));

    renderer_.drawText(I18n::tr("Espacio insuficiente en ux0:", "Insufficient space on ux0:"),
                       mx + 56.0f, my + 24.0f, FontWeight::Bold, 21.0f, Color::hex(0xffffff));

    const std::string needStr = CatalogManager::formatBytes(lowSpaceNeedBytes_);
    const std::string freeStr = CatalogManager::formatBytes(lowSpaceFreeBytes_);
    const std::string body = std::string(I18n::tr("Necesitas ", "You need ")) + needStr +
                             I18n::tr(" libres para instalar ", " free to install ") + lowSpaceTitle_ +
                             I18n::tr(" y actualmente tienes ", " and currently have ") + freeStr +
                             I18n::tr(" disponibles.", " available.");
    renderer_.drawTextWrapped(body, mx + 28.0f, my + 74.0f, mw - 56.0f, 3,
                              FontWeight::Regular, 15.5f, Color::hex(0xe2e8f0), 1.32f);

    const float btnW = 210.0f;
    const float btnX = mx + (mw - btnW) * 0.5f;
    const float btnY = my + mh - 64.0f;
    lowSpaceOkRect_ = {btnX, btnY, btnW, 44.0f};
    renderer_.drawPS5PillFocusRing(btnX, btnY, btnW, 44.0f, renderer_.elapsedTime());
    renderer_.drawRoundedRect(btnX, btnY, btnW, 44.0f, 22.0f, Color::hex(0xffffff));
    renderer_.drawText(I18n::tr("Entendido", "OK"), btnX + btnW * 0.5f, btnY + 12.0f,
                       FontWeight::Bold, 16.5f, Color::hex(0x070a10), 0.5f);
}

void PS5StoreUI::renderSyncMenuModal() {
    if (!syncMenuOpen_) return;

    renderer_.drawRect(0.0f, 0.0f, SCREEN_W, SCREEN_H, Color::hex(0x020409, 0.78f));
    const float mw = 540.0f, mh = 236.0f;
    const float mx = (SCREEN_W - mw) * 0.5f, my = (SCREEN_H - mh) * 0.5f;

    renderer_.drawRoundedRect(mx, my, mw, mh, 16.0f, Color::hex(0x0d1526, 0.98f));
    renderer_.drawRoundedRectOutline(mx, my, mw, mh, 16.0f, 1.4f, Color::hex(0x38bdf8, 0.42f));

    renderer_.drawText(I18n::tr("Sincronización y Portadas", "Sync & Cover Cache"),
                       mx + 26.0f, my + 22.0f, FontWeight::Bold, 21.0f, Color::hex(0xffffff));
    renderer_.drawText(I18n::tr("Elige cómo actualizar el catálogo y ux0:data/PSVitaHub/cache/",
                                "Choose how to update the catalog and ux0:data/PSVitaHub/cache/"),
                       mx + 26.0f, my + 52.0f, FontWeight::Regular, 13.5f, Color::hex(0x94a3b8));

    const char* titles[2] = {
        I18n::tr("Sincronizar novedades", "Sync new items"),
        I18n::tr("Forzar actualización de todas las portadas", "Force refresh all covers")
    };
    const char* subs[2] = {
        I18n::tr("Comprueba ítems nuevos en GitHub y descarga solo portadas faltantes",
                 "Checks GitHub for new items and downloads only missing covers"),
        I18n::tr("Invalida el índice local y vuelve a descargar todas las carátulas",
                 "Invalidates local index and re-downloads every cover in the catalog")
    };

    for (int i = 0; i < 2; ++i) {
        const bool sel = (i == syncMenuIdx_);
        const float oy = my + 86.0f + i * 68.0f;
        syncMenuRects_[i] = {mx + 22.0f, oy, mw - 44.0f, 58.0f};
        if (sel) {
            renderer_.drawPS5FocusRing(syncMenuRects_[i].x, syncMenuRects_[i].y,
                                       syncMenuRects_[i].w, syncMenuRects_[i].h, 12.0f, renderer_.elapsedTime());
        }
        renderer_.drawRoundedRect(syncMenuRects_[i].x, syncMenuRects_[i].y,
                                  syncMenuRects_[i].w, syncMenuRects_[i].h, 12.0f,
                                  sel ? Color::hex(0xffffff) : Color::hex(0xffffff, 0.08f));
        renderer_.drawTextTruncated(titles[i], syncMenuRects_[i].x + 16.0f, oy + 10.0f, syncMenuRects_[i].w - 32.0f,
                                    FontWeight::Bold, 16.0f, sel ? Color::hex(0x070a10) : Color::hex(0xffffff));
        renderer_.drawTextTruncated(subs[i], syncMenuRects_[i].x + 16.0f, oy + 33.0f, syncMenuRects_[i].w - 32.0f,
                                    FontWeight::Regular, 12.5f, sel ? Color::hex(0x334155) : Color::hex(0x94a3b8));
    }
}

void PS5StoreUI::renderPluginSetupModal() {
    if (!pluginModalOpen_) return;

    renderer_.drawRect(0.0f, 0.0f, SCREEN_W, SCREEN_H, Color::hex(0x020409, 0.86f));
    const float mw = 700.0f, mh = 472.0f;
    const float mx = (SCREEN_W - mw) * 0.5f, my = (SCREEN_H - mh) * 0.5f;

    renderer_.drawRoundedRect(mx, my, mw, mh, 16.0f, Color::hex(0x0b1222, 0.98f));
    renderer_.drawRoundedRectOutline(mx, my, mw, mh, 16.0f, 1.4f, Color::hex(0xffffff, 0.18f));

    renderer_.drawPSStoreBagIcon(mx + 26.0f, my + 20.0f, 26.0f, Color::hex(0x0070d1));
    renderer_.drawText(I18n::tr("Configuración inicial de PS Vita Hub", "PS Vita Hub Initial Setup"),
                       mx + 62.0f, my + 22.0f, FontWeight::Bold, 21.0f, Color::hex(0xffffff));

    std::string cfgLine = std::string(I18n::tr("Ruta activa taiHEN: ", "Active taiHEN config: ")) +
                          pluginReport_.activeConfigPath + (pluginReport_.usingUx0Tai ? "  (ux0:)" : "");
    renderer_.drawTextTruncated(cfgLine, mx + 26.0f, my + 54.0f, mw - 52.0f, FontWeight::Regular, 13.5f,
                                pluginReport_.usingUx0Tai ? Color::hex(0xfcd34d) : Color::hex(0x94a3b8));

    float ry = my + 84.0f;
    for (const auto& it : pluginReport_.items) {
        renderer_.drawRoundedRect(mx + 26.0f, ry, mw - 52.0f, 52.0f, 10.0f, Color::hex(0xffffff, 0.06f));
        renderer_.drawRoundedRectOutline(mx + 26.0f, ry, mw - 52.0f, 52.0f, 10.0f, 1.0f, Color::hex(0xffffff, 0.11f));

        renderer_.drawText(it.displayName, mx + 40.0f, ry + 8.0f, FontWeight::Bold, 15.0f, Color::hex(0xffffff));
        std::string sub = it.section + "  •  " + (it.matchedLine.empty() ? it.targetPath : it.matchedLine);
        renderer_.drawTextTruncated(sub, mx + 40.0f, ry + 29.0f, mw - 260.0f, FontWeight::Regular, 12.5f, Color::hex(0x94a3b8));

        const char* badge = I18n::tr("A instalar", "To install");
        Color badgeBg = Color::hex(0x0070d1, 0.36f);
        Color badgeFg = Color::hex(0x7dd3fc);
        if (it.status == PluginCheckStatus::AlreadyInstalled) {
            badge = I18n::tr("Ya instalado", "Installed");
            badgeBg = Color::hex(0x10b981, 0.24f);
            badgeFg = Color::hex(0x6ee7b7);
        } else if (it.status == PluginCheckStatus::CoveredByAlternative) {
            badge = I18n::tr("Cubierto (reF00D)", "Covered (reF00D)");
            badgeBg = Color::hex(0x10b981, 0.24f);
            badgeFg = Color::hex(0x6ee7b7);
        } else if (it.status == PluginCheckStatus::NeedsPathUpdate) {
            badge = I18n::tr("Actualizar ruta", "Update path");
            badgeBg = Color::hex(0xd97706, 0.28f);
            badgeFg = Color::hex(0xfcd34d);
        }

        const float bw = renderer_.measureText(badge, FontWeight::Bold, 12.5f) + 24.0f;
        renderer_.drawRoundedRect(mx + mw - 40.0f - bw, ry + 13.0f, bw, 26.0f, 13.0f, badgeBg);
        renderer_.drawText(badge, mx + mw - 40.0f - bw * 0.5f, ry + 19.0f, FontWeight::Bold, 12.5f, badgeFg, 0.5f);
        ry += 60.0f;
    }

    const float infoY = my + 330.0f;
    renderer_.drawRoundedRect(mx + 26.0f, infoY, mw - 52.0f, 66.0f, 10.0f,
                              pluginInstallDone_ ? Color::hex(0x10b981, 0.16f) : Color::hex(0x0070d1, 0.16f));
    renderer_.drawRoundedRectOutline(mx + 26.0f, infoY, mw - 52.0f, 66.0f, 10.0f, 1.0f,
                                     pluginInstallDone_ ? Color::hex(0x34d399, 0.36f) : Color::hex(0x38bdf8, 0.30f));

    if (!pluginInstallDone_) {
        renderer_.drawText(I18n::tr("Respaldo automático (.bak) y escritura atómica verificada",
                                    "Automatic backup (.bak) and verified atomic write"),
                           mx + 38.0f, infoY + 10.0f, FontWeight::Bold, 13.5f, Color::hex(0xffffff));
        renderer_.drawTextWrapped(
            I18n::tr("Mantén pulsado L durante el arranque si alguna vez necesitas omitir plugins.",
                     "Hold L during boot if you ever need to skip plugins."),
            mx + 38.0f, infoY + 31.0f, mw - 76.0f, 2, FontWeight::Regular, 12.5f, Color::hex(0xcbd5e1));
    } else {
        renderer_.drawTextTruncated(std::string(I18n::tr("Aplicado: ", "Applied: ")) + pluginResult_.summary,
                                    mx + 38.0f, infoY + 10.0f, mw - 76.0f, FontWeight::Bold, 13.5f, Color::hex(0x6ee7b7));
        renderer_.drawTextWrapped(
            I18n::tr("Reinicia tu PS Vita para activar los módulos en segundo plano.",
                     "Reboot your PS Vita to activate the background modules."),
            mx + 38.0f, infoY + 31.0f, mw - 76.0f, 2, FontWeight::Regular, 12.5f, Color::hex(0xe2e8f0));
    }

    const float btnY = my + mh - 60.0f;
    const std::string primaryLabel = pluginInstallDone_
        ? I18n::tr("Reiniciar PS Vita", "Reboot PS Vita")
        : I18n::tr("Instalar módulos", "Install modules");
    const std::string secondaryLabel = pluginInstallDone_
        ? I18n::tr("Más tarde", "Later")
        : I18n::tr("Omitir ahora", "Skip now");

    pluginPrimaryRect_ = {mx + 34.0f, btnY, 270.0f, 44.0f};
    if (pluginModalBtnFocus_ == 0) {
        renderer_.drawPS5PillFocusRing(pluginPrimaryRect_.x, pluginPrimaryRect_.y,
                                       pluginPrimaryRect_.w, pluginPrimaryRect_.h, renderer_.elapsedTime());
    }
    renderer_.drawRoundedRect(pluginPrimaryRect_.x, pluginPrimaryRect_.y,
                              pluginPrimaryRect_.w, pluginPrimaryRect_.h, 22.0f, Color::hex(0xffffff));
    renderer_.drawText(primaryLabel, pluginPrimaryRect_.x + pluginPrimaryRect_.w * 0.5f, btnY + 12.0f,
                       FontWeight::Bold, 17.0f, Color::hex(0x070a10), 0.5f);

    pluginSecondaryRect_ = {mx + 324.0f, btnY, 210.0f, 44.0f};
    if (pluginModalBtnFocus_ == 1) {
        renderer_.drawPS5PillFocusRing(pluginSecondaryRect_.x, pluginSecondaryRect_.y,
                                       pluginSecondaryRect_.w, pluginSecondaryRect_.h, renderer_.elapsedTime());
    }
    renderer_.drawRoundedRect(pluginSecondaryRect_.x, pluginSecondaryRect_.y,
                              pluginSecondaryRect_.w, pluginSecondaryRect_.h, 22.0f, Color::hex(0xffffff, 0.14f));
    renderer_.drawText(secondaryLabel, pluginSecondaryRect_.x + pluginSecondaryRect_.w * 0.5f, btnY + 12.5f,
                       FontWeight::Medium, 16.0f, Color::hex(0xffffff), 0.5f);
}

void PS5StoreUI::renderSyncNotification() {
    coverToastRect_ = {};

    SelfUpdateStatus ust = updater_.status();
    const bool showAppUpd = (ust.state == SelfUpdateState::Downloading ||
                             ust.state == SelfUpdateState::Installing ||
                             ust.state == SelfUpdateState::Installed);

    CatalogStatus st = catalogs_.status();
    const bool showCatActive = st.loading && st.isManualSync;
    const bool showCatDone = (!st.loading && syncDoneFlashTimer_ > 0.0f);

    const CoverPrefetchProgress cp = textures_.getBackgroundPrefetchProgress();
    const bool showCoverToast = (coverToastPhase_ != CoverToastPhase::Hidden) &&
                                (cp.total > 0 || coverToastIsDone_);

    if (!showAppUpd && !showCatActive && !showCatDone && !showCoverToast) return;

    const bool showCat = !showAppUpd && (showCatActive || showCatDone);
    const bool isCoverMode = !showAppUpd && !showCat;
    const bool showDone = showAppUpd ? (ust.state == SelfUpdateState::Installed)
                                     : (showCat ? showCatDone : (coverToastIsDone_ || !cp.active));

    const float baseW = 342.0f;
    const float baseH = 70.0f;
    const float targetX = SCREEN_W - kSidePad - baseW;
    const float targetY = kTopBarH + 8.0f;

    float drawX = targetX;
    float drawY = targetY;
    float drawW = baseW;
    float drawH = baseH;
    float alpha = 1.0f;
    float contentScale = 1.0f;

    if (showAppUpd) {
        alpha = 1.0f;
    } else if (showCat) {
        alpha = showCatActive ? 1.0f : std::min(1.0f, syncDoneFlashTimer_ * 1.8f);
    } else {
        // 260ms Slide-In (x: 960 -> targetX, ease-out) & 260ms Fold-Out into Top Downloads Icon!
        constexpr float kAnimSec = 0.26f;
        const float t = clampf(coverToastTimer_ / kAnimSec, 0.0f, 1.0f);
        if (coverToastPhase_ == CoverToastPhase::SlideIn) {
            const float easeOut = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
            drawX = lerpf(SCREEN_W + 14.0f, targetX, easeOut);
            alpha = easeOut;
        } else if (coverToastPhase_ == CoverToastPhase::Visible) {
            alpha = 1.0f;
            coverToastRect_ = {drawX, drawY, drawW, drawH};
        } else if (coverToastPhase_ == CoverToastPhase::FoldOut) {
            const float ease = t * t * (3.0f - 2.0f * t);
            const float startCx = targetX + baseW * 0.5f;
            const float startCy = targetY + baseH * 0.5f;
            const float cx = lerpf(startCx, topDlCenterX_, ease);
            const float cy = lerpf(startCy, topDlCenterY_, ease);
            contentScale = lerpf(1.0f, 0.26f, ease);
            drawW = baseW * contentScale;
            drawH = baseH * contentScale;
            drawX = cx - drawW * 0.5f;
            drawY = cy - drawH * 0.5f;
            alpha = 1.0f - ease;
        }
    }
    if (alpha <= 0.01f) return;

    renderer_.drawRoundedRect(drawX, drawY, drawW, drawH, 14.0f * contentScale, Color::hex(0x0e1628, 0.96f * alpha));
    renderer_.drawRoundedRectOutline(drawX, drawY, drawW, drawH, 14.0f * contentScale, 1.3f,
                                     showDone ? Color::hex(0x34d399, 0.65f * alpha)
                                              : Color::hex(0x38bdf8, 0.58f * alpha));

    // Only draw crisp text/icon when card isn't folded tiny into the Downloads icon
    if (contentScale < 0.72f) return;

    int pct = 100;
    std::string heading;
    std::string subLine;
    if (showAppUpd) {
        pct = std::max(1, std::min(100, ust.progressPct));
        heading = I18n::tr("Actualizando PS Vita Hub ", "Updating PS Vita Hub ") + ust.latestVersion;
        subLine = ust.statusText;
    } else if (showCat) {
        pct = showCatDone ? 100 : std::max(1, std::min(99, st.progressPct));
        heading = showCatDone
            ? (st.updatedAnyFeed ? I18n::tr("Catálogo actualizado ✓", "Catalog updated ✓")
                                 : I18n::tr("Catálogo al día ✓", "Catalog up to date ✓"))
            : I18n::tr("Sincronizando catálogo...", "Syncing catalog...");
        subLine = st.statusText;
    } else {
        pct = showDone ? 100 : std::max(0, std::min(99, cp.percent));
        if (showDone) {
            heading = I18n::tr("Portadas actualizadas ✓", "Covers updated ✓");
            subLine = I18n::tr("Caché persistente completada al 100%", "Persistent cache 100% ready");
        } else {
            heading = I18n::tr("Descargando portadas...", "Downloading covers...");
            subLine = std::to_string(cp.completed) + " / " + std::to_string(cp.total) +
                      I18n::tr(" • Toca para abrir Descargas", " • Tap to open Downloads");
        }
    }

    // Animated download icon circle on left of card
    const float icCx = drawX + 24.0f;
    const float icCy = drawY + 26.0f;
    const float bobY = (!showDone && isCoverMode) ? (std::sin(renderer_.elapsedTime() * 6.5f) * 2.0f) : 0.0f;
    renderer_.drawCircle(icCx, icCy, 13.0f,
                         showDone ? Color::hex(0x10b981, 0.25f * alpha) : Color::hex(0x0070d1, 0.32f * alpha), 20);
    if (showDone) {
        renderer_.drawCheckIcon(icCx, icCy, 13.0f, Color::hex(0x6ee7b7, alpha));
    } else {
        renderer_.drawDownloadIcon(icCx, icCy + bobY, 14.0f, Color::hex(0x7dd3fc, alpha));
    }

    renderer_.drawTextTruncated(heading, drawX + 44.0f, drawY + 10.0f, drawW - 102.0f,
                                FontWeight::Bold, 14.0f, Color::hex(0xffffff, alpha));
    renderer_.drawText(std::to_string(pct) + "%", drawX + drawW - 16.0f, drawY + 10.0f,
                       FontWeight::Bold, 14.5f,
                       showDone ? Color::hex(0x6ee7b7, alpha) : Color::hex(0x7dd3fc, alpha), 1.0f);

    renderer_.drawTextTruncated(subLine, drawX + 44.0f, drawY + 30.0f, drawW - 60.0f,
                                FontWeight::Regular, 12.0f, Color::hex(0x94a3b8, alpha));

    const float barW = drawW - 32.0f;
    renderer_.drawRoundedRect(drawX + 16.0f, drawY + 53.0f, barW, 6.0f, 3.0f, Color::hex(0xffffff, 0.14f * alpha));
    const float fillW = barW * (static_cast<float>(pct) / 100.0f);
    if (fillW > 2.0f) {
        renderer_.drawRoundedRectGradientH(drawX + 16.0f, drawY + 53.0f, fillW, 6.0f, 3.0f,
                                           showDone ? Color::hex(0x10b981, alpha) : Color::hex(0x0070d1, alpha),
                                           showDone ? Color::hex(0x6ee7b7, alpha) : Color::hex(0x7dd3fc, alpha));
    }
}

void PS5StoreUI::renderToast() {
    if (toastTimer_ <= 0.0f) return;
    const float alpha = std::min(1.0f, toastTimer_ * 2.5f);
    const float tw = 356.0f;
    const float th = 60.0f;
    const float tx = SCREEN_W - kSidePad - tw;
    const bool syncShowing = (catalogs_.status().loading && catalogs_.status().isManualSync) ||
                             (syncDoneFlashTimer_ > 0.0f) ||
                             (coverToastPhase_ != CoverToastPhase::Hidden);
    const float ty = (syncShowing ? (kTopBarH + 84.0f) : (kTopBarH + 8.0f)) - (1.0f - alpha) * 8.0f;

    renderer_.drawRoundedRect(tx, ty, tw, th, 14.0f, Color::hex(0x111827, 0.96f * alpha));
    renderer_.drawRoundedRectOutline(tx, ty, tw, th, 14.0f, 1.3f, Color::hex(0xffffff, 0.20f * alpha));

    renderer_.drawCircle(tx + 28.0f, ty + th * 0.5f, 15.0f, Color::hex(0x0070d1, alpha), 20);
    renderer_.drawDownloadIcon(tx + 28.0f, ty + th * 0.5f, 15.0f, Color::hex(0xffffff, alpha));

    renderer_.drawTextTruncated(toastTitle_, tx + 52.0f, ty + 10.0f, tw - 64.0f,
                                FontWeight::Bold, 14.5f, Color::hex(0xffffff, alpha));
    renderer_.drawTextTruncated(toastBody_, tx + 52.0f, ty + 31.0f, tw - 64.0f,
                                FontWeight::Regular, 13.0f, Color::hex(0xcbd5e1, alpha));
}

void PS5StoreUI::renderRebootRequiredModal() {
    if (!rebootModalOpen_ || !rebootStatus_.rebootRequired) return;

    renderer_.drawRect(0, 0, SCREEN_W, SCREEN_H, Color::rgba(0.02f, 0.03f, 0.06f, 0.78f));

    const float mw = 560.0f;
    const float mh = 236.0f;
    const float mx = (SCREEN_W - mw) * 0.5f;
    const float my = (SCREEN_H - mh) * 0.5f;

    renderer_.drawRoundedRect(mx, my, mw, mh, 18.0f, Color::hex(0x0d1424, 0.98f));
    renderer_.drawRoundedRectOutline(mx, my, mw, mh, 18.0f, 1.8f, Color::hex(0xf59e0b, 0.72f));

    // Amber alert badge
    renderer_.drawCircle(mx + 38.0f, my + 38.0f, 16.0f, Color::hex(0xf59e0b, 0.22f), 20);
    renderer_.drawText("!", mx + 38.0f, my + 24.0f, FontWeight::Bold, 22.0f, Color::hex(0xfbbf24), 0.5f);

    renderer_.drawText(I18n::tr("Reinicio de PS Vita necesario", "PS Vita reboot required"),
                       mx + 64.0f, my + 24.0f, FontWeight::Bold, 20.0f, Color::hex(0xffffff));

    std::string modLine = std::string(I18n::tr("Módulos actualizados: ", "Updated modules: ")) +
                          (rebootStatus_.pendingModules.empty() ? std::string("taiHEN") : rebootStatus_.modulesCsv());
    renderer_.drawRoundedRect(mx + 24.0f, my + 68.0f, mw - 48.0f, 34.0f, 9.0f, Color::hex(0xf59e0b, 0.14f));
    renderer_.drawRoundedRectOutline(mx + 24.0f, my + 68.0f, mw - 48.0f, 34.0f, 9.0f, 1.0f, Color::hex(0xf59e0b, 0.38f));
    renderer_.drawTextTruncated(modLine, mx + 36.0f, my + 77.0f, mw - 72.0f,
                                FontWeight::Medium, 13.5f, Color::hex(0xfde68a));

    renderer_.drawTextTruncated(
        I18n::tr("Reinicia tu consola una vez para que SceShell / taiHEN cargue los módulos nuevos.",
                 "Reboot your console once so SceShell / taiHEN loads the updated modules."),
        mx + 24.0f, my + 114.0f, mw - 48.0f, FontWeight::Regular, 13.5f, Color::hex(0xe2e8f0));
    renderer_.drawTextTruncated(
        I18n::tr("Este aviso desaparecerá automáticamente tras reiniciar una vez.",
                 "This notice will automatically disappear after one reboot."),
        mx + 24.0f, my + 136.0f, mw - 48.0f, FontWeight::Regular, 12.5f, Color::hex(0x94a3b8));

    const float btnW = 240.0f;
    const float btnH = 44.0f;
    const float btnY = my + mh - btnH - 22.0f;
    rebootNowRect_   = {mx + 26.0f, btnY, btnW, btnH};
    rebootLaterRect_ = {mx + mw - 26.0f - btnW, btnY, btnW, btnH};

    const bool nowFocus = (rebootModalFocus_ == 0);
    renderer_.drawRoundedRect(rebootNowRect_.x, rebootNowRect_.y, rebootNowRect_.w, rebootNowRect_.h, 22.0f,
                              nowFocus ? Color::hex(0xf59e0b) : Color::hex(0xf59e0b, 0.25f));
    if (nowFocus) {
        renderer_.drawRoundedRectOutline(rebootNowRect_.x - 2.0f, rebootNowRect_.y - 2.0f,
                                         rebootNowRect_.w + 4.0f, rebootNowRect_.h + 4.0f, 24.0f, 2.0f,
                                         Color::hex(0xfef3c7));
    }
    renderer_.drawText(I18n::tr("Reiniciar PS Vita ahora", "Reboot PS Vita now"),
                       rebootNowRect_.x + rebootNowRect_.w * 0.5f, rebootNowRect_.y + 12.0f,
                       FontWeight::Bold, 15.0f, nowFocus ? Color::hex(0x0b1120) : Color::hex(0xfef3c7), 0.5f);

    const bool laterFocus = (rebootModalFocus_ == 1);
    renderer_.drawRoundedRect(rebootLaterRect_.x, rebootLaterRect_.y, rebootLaterRect_.w, rebootLaterRect_.h, 22.0f,
                              laterFocus ? Color::hex(0xffffff) : Color::hex(0xffffff, 0.12f));
    renderer_.drawText(I18n::tr("Más tarde", "Later"),
                       rebootLaterRect_.x + rebootLaterRect_.w * 0.5f, rebootLaterRect_.y + 12.0f,
                       FontWeight::Bold, 15.0f, laterFocus ? Color::hex(0x0b1120) : Color::hex(0xe2e8f0), 0.5f);
}

void PS5StoreUI::renderRebootBadge() {
    rebootBadgeRect_ = {};
    if (!rebootStatus_.rebootRequired || rebootModalOpen_ || pluginModalOpen_ || drawerOpen_) return;

    const float bw = 210.0f;
    const float bh = 28.0f;
    const float bx = SCREEN_W - kSidePad - bw;
    const float by = SCREEN_H - kBottomBarH - bh - 10.0f;
    rebootBadgeRect_ = {bx, by, bw, bh};

    renderer_.drawRoundedRect(bx, by, bw, bh, 14.0f, Color::hex(0x451a03, 0.92f));
    renderer_.drawRoundedRectOutline(bx, by, bw, bh, 14.0f, 1.2f, Color::hex(0xf59e0b, 0.80f));
    renderer_.drawCircle(bx + 15.0f, by + bh * 0.5f, 5.0f, Color::hex(0xfbbf24), 12);
    renderer_.drawText(I18n::tr("Reinicio pendiente (tocar)", "Reboot pending (tap)"),
                       bx + 28.0f, by + 6.5f, FontWeight::Bold, 12.0f, Color::hex(0xfef3c7));
}

void PS5StoreUI::renderTaihenManagerBody(float topY) {
    taihenRowHits_.clear();
    const std::string cfgPath = PluginInstaller::getActiveConfigPath();
    std::string sub = std::string(I18n::tr("Archivo activo: ", "Active file: ")) + cfgPath +
                      I18n::tr("  •  × Activar/Desactivar  •  □ Eliminar", "  •  × Toggle  •  □ Remove");
    renderer_.drawText(sub, kSidePad, topY, FontWeight::Medium, 13.5f, Color::hex(0x94a3b8));

    float y = topY + 26.0f;
    if (configuredPlugins_.empty()) {
        renderer_.drawText(I18n::tr("No se encontraron plugins configurados en config.txt.",
                                    "No configured plugins found in config.txt."),
                           kSidePad, y + 16.0f, FontWeight::Regular, 15.0f, Color::hex(0xcbd5e1));
        return;
    }

    const int maxVisible = 7;
    int startIdx = std::max(0, taihenFocusIdx_ - maxVisible + 2);
    for (int i = startIdx; i < static_cast<int>(configuredPlugins_.size()) && (i - startIdx) < maxVisible; ++i) {
        const auto& p = configuredPlugins_[static_cast<size_t>(i)];
        const bool foc = (!gridToolbarFocused_ && i == taihenFocusIdx_);
        const float rowH = 44.0f;
        const float rowW = SCREEN_W - kSidePad * 2.0f;
        renderer_.drawRoundedRect(kSidePad, y, rowW, rowH, 10.0f,
                                  foc ? Color::hex(0x1e293b, 0.96f) : Color::hex(0xffffff, 0.06f));
        renderer_.drawRoundedRectOutline(kSidePad, y, rowW, rowH, 10.0f, foc ? 1.6f : 1.0f,
                                         foc ? Color::hex(0x38bdf8) : Color::hex(0xffffff, 0.10f));

        // Status pill
        const char* stLbl = p.enabled ? I18n::tr("ACTIVO", "ACTIVE") : I18n::tr("INACTIVO", "DISABLED");
        renderer_.drawRoundedRect(kSidePad + 10.0f, y + 10.0f, 76.0f, 24.0f, 12.0f,
                                  p.enabled ? Color::hex(0x10b981, 0.25f) : Color::hex(0x64748b, 0.25f));
        renderer_.drawText(stLbl, kSidePad + 48.0f, y + 16.0f, FontWeight::Bold, 11.0f,
                           p.enabled ? Color::hex(0x34d399) : Color::hex(0x94a3b8), 0.5f);

        // Plugin name + section
        renderer_.drawTextTruncated(p.filename + "  [" + p.section + "]",
                                    kSidePad + 98.0f, y + 7.0f, 460.0f,
                                    FontWeight::Bold, 15.0f, Color::hex(0xffffff));
        renderer_.drawTextTruncated(p.path, kSidePad + 98.0f, y + 25.0f, 460.0f,
                                    FontWeight::Regular, 11.5f, Color::hex(0x94a3b8));

        // Action buttons (Toggle + Remove)
        const float delW = 86.0f;
        const float togW = 114.0f;
        const float delX = kSidePad + rowW - delW - 10.0f;
        const float togX = delX - togW - 8.0f;
        UiRect togRect{togX, y + 8.0f, togW, 28.0f};
        UiRect delRect{delX, y + 8.0f, delW, 28.0f};

        renderer_.drawRoundedRect(togRect.x, togRect.y, togRect.w, togRect.h, 14.0f,
                                  p.enabled ? Color::hex(0xf59e0b, 0.24f) : Color::hex(0x10b981, 0.28f));
        renderer_.drawText(p.enabled ? I18n::tr("Desactivar", "Disable") : I18n::tr("Activar", "Enable"),
                           togRect.x + togRect.w * 0.5f, togRect.y + 7.0f, FontWeight::Bold, 12.0f,
                           Color::hex(0xffffff), 0.5f);

        renderer_.drawRoundedRect(delRect.x, delRect.y, delRect.w, delRect.h, 14.0f, Color::hex(0xef4444, 0.24f));
        renderer_.drawText(I18n::tr("Eliminar", "Remove"),
                           delRect.x + delRect.w * 0.5f, delRect.y + 7.0f, FontWeight::Bold, 12.0f,
                           Color::hex(0xfca5a5), 0.5f);

        taihenRowHits_.push_back({togRect, delRect, i});
        y += rowH + 7.0f;
    }
}

void PS5StoreUI::renderPluginBackupsBody(float topY) {
    taihenRowHits_.clear();
    const bool createFoc = (!gridToolbarFocused_ && taihenFocusIdx_ == 0);
    const float btnW = 330.0f;
    backupCreateRect_ = {kSidePad, topY, btnW, 38.0f};
    renderer_.drawRoundedRectGradientH(backupCreateRect_.x, backupCreateRect_.y,
                                       backupCreateRect_.w, backupCreateRect_.h, 19.0f,
                                       Color::hex(0x0070d1), Color::hex(0x38bdf8));
    if (createFoc) {
        renderer_.drawPS5PillFocusRing(backupCreateRect_.x, backupCreateRect_.y,
                                       backupCreateRect_.w, backupCreateRect_.h, renderer_.elapsedTime());
    }
    renderer_.drawText(I18n::tr("+ Crear copia de seguridad de config.txt", "+ Create config.txt backup now"),
                       backupCreateRect_.x + btnW * 0.5f, backupCreateRect_.y + 11.0f,
                       FontWeight::Bold, 14.0f, Color::hex(0xffffff), 0.5f);

    renderer_.drawText("ux0:data/PSVitaHub/backups/", kSidePad + btnW + 16.0f, topY + 11.0f,
                       FontWeight::Regular, 13.0f, Color::hex(0x94a3b8));

    float y = topY + 52.0f;
    if (configBackups_.empty()) {
        renderer_.drawText(I18n::tr("Aún no hay copias de seguridad guardadas. Pulsa × arriba para crear una.",
                                    "No backups saved yet. Press × above to create one."),
                           kSidePad, y + 10.0f, FontWeight::Regular, 14.5f, Color::hex(0xcbd5e1));
        return;
    }

    const int maxVisible = 6;
    for (int i = 0; i < static_cast<int>(configBackups_.size()) && i < maxVisible; ++i) {
        const auto& b = configBackups_[static_cast<size_t>(i)];
        const bool foc = (!gridToolbarFocused_ && taihenFocusIdx_ == i + 1);
        const float rowH = 44.0f;
        const float rowW = SCREEN_W - kSidePad * 2.0f;
        renderer_.drawRoundedRect(kSidePad, y, rowW, rowH, 10.0f,
                                  foc ? Color::hex(0x1e293b, 0.96f) : Color::hex(0xffffff, 0.06f));
        renderer_.drawRoundedRectOutline(kSidePad, y, rowW, rowH, 10.0f, foc ? 1.6f : 1.0f,
                                         foc ? Color::hex(0x38bdf8) : Color::hex(0xffffff, 0.10f));

        renderer_.drawText(b.label, kSidePad + 14.0f, y + 7.0f, FontWeight::Bold, 15.0f, Color::hex(0xffffff));
        renderer_.drawText(b.filename + "  •  " + CatalogManager::formatBytes(b.sizeBytes),
                           kSidePad + 14.0f, y + 25.0f, FontWeight::Regular, 12.0f, Color::hex(0x94a3b8));

        UiRect restRect{kSidePad + rowW - 134.0f, y + 8.0f, 122.0f, 28.0f};
        renderer_.drawRoundedRect(restRect.x, restRect.y, restRect.w, restRect.h, 14.0f,
                                  Color::hex(0x10b981, 0.28f));
        renderer_.drawText(I18n::tr("Restaurar", "Restore"),
                           restRect.x + restRect.w * 0.5f, restRect.y + 7.0f, FontWeight::Bold, 12.5f,
                           Color::hex(0x6ee7b7), 0.5f);

        taihenRowHits_.push_back({restRect, {}, i});
        y += rowH + 8.0f;
    }
}

void PS5StoreUI::renderReviewsModal() {
    if ((!reviewsModalOpen_ && reviewsModalAnim_ <= 0.005f) || !hubOpen_) return;

    const float u = 1.0f - reviewsModalAnim_;
    const float ease = 1.0f - u * u * u; // ease-out cubic (~200ms)
    const float rAlpha = ease;
    const float rScale = 0.92f + 0.08f * ease;

    renderer_.drawRect(0.0f, 0.0f, SCREEN_W, SCREEN_H, Color::hex(0x04070e, 0.80f * rAlpha));

    glPushMatrix();
    glTranslatef(SCREEN_W * 0.5f, SCREEN_H * 0.5f, 0.0f);
    glScalef(rScale, rScale, 1.0f);
    glTranslatef(-SCREEN_W * 0.5f, -SCREEN_H * 0.5f, 0.0f);

    const float mw = 740.0f;
    const float mh = 456.0f;
    const float mx = (SCREEN_W - mw) * 0.5f;
    const float my = (SCREEN_H - mh) * 0.5f;

    renderer_.drawRoundedRect(mx, my, mw, mh, 18.0f, Color::hex(0x0f172a, 0.98f * rAlpha));
    renderer_.drawRoundedRectOutline(mx, my, mw, mh, 18.0f, 1.5f, Color::hex(0x38bdf8, 0.45f * rAlpha));

    ItemReviewsData rev = reviews_.getCachedReviews(hubEntry_.id, reviewsLangFilter_, 4);
    std::string hdr = hubEntry_.title + " — " + I18n::tr("Valoraciones", "Reviews");
    renderer_.drawTextTruncated(hdr, mx + 22.0f, my + 16.0f, mw - 180.0f,
                                FontWeight::Bold, 20.0f, Color::hex(0xffffff));

    reviewCloseRect_ = {mx + mw - 110.0f, my + 14.0f, 90.0f, 30.0f};
    renderer_.drawRoundedRect(reviewCloseRect_.x, reviewCloseRect_.y, reviewCloseRect_.w, reviewCloseRect_.h,
                              15.0f, Color::hex(0xffffff, 0.14f));
    renderer_.drawText(I18n::tr("○ Cerrar", "○ Close"),
                       reviewCloseRect_.x + 45.0f, reviewCloseRect_.y + 7.0f,
                       FontWeight::Bold, 12.5f, Color::hex(0xffffff), 0.5f);

    // Summary with vector stars + Language Filter + Nickname pill
    if (rev.voteCount > 0) {
        renderer_.drawStarRating(mx + 22.0f, my + 48.0f, 16.0f, rev.avgRating, 1.0f);
        char sumBuf[64];
        sceClibSnprintf(sumBuf, sizeof(sumBuf), "%.2f / 5.0  (%d %s)",
                        rev.avgRating, rev.voteCount, I18n::tr("votos", "votes"));
        renderer_.drawText(sumBuf, mx + 126.0f, my + 48.0f, FontWeight::Bold, 14.5f, Color::hex(0xfbbf24));
    } else {
        renderer_.drawStarRating(mx + 22.0f, my + 48.0f, 16.0f, 0.0f, 1.0f);
        renderer_.drawText(I18n::tr("Sé el primero en valorar", "Be the first to rate"),
                           mx + 126.0f, my + 48.0f, FontWeight::Bold, 14.5f, Color::hex(0x94a3b8));
    }

    const char* langLbl = I18n::tr("Todos los idiomas", "All languages");
    if (reviewsLangFilter_ == "es") langLbl = I18n::tr("Español", "Spanish");
    if (reviewsLangFilter_ == "en") langLbl = I18n::tr("Inglés", "English");
    if (reviewsLangFilter_ == "fr") langLbl = I18n::tr("Francés", "French");
    const float lw = renderer_.measureText(langLbl, FontWeight::Bold, 12.0f) + 24.0f;
    reviewLangToggleRect_ = {mx + mw - lw - 20.0f, my + 46.0f, lw, 26.0f};
    renderer_.drawRoundedRect(reviewLangToggleRect_.x, reviewLangToggleRect_.y, lw, 26.0f, 13.0f,
                              Color::hex(0x0070d1, 0.28f));
    renderer_.drawText(langLbl, reviewLangToggleRect_.x + lw * 0.5f, reviewLangToggleRect_.y + 6.0f,
                       FontWeight::Bold, 12.0f, Color::hex(0xbae6fd), 0.5f);

    // Interactive Rating Composer Box (vector stars — ZERO "?" glyphs!)
    const float compY = my + 82.0f;
    renderer_.drawRoundedRect(mx + 20.0f, compY, mw - 40.0f, 102.0f, 12.0f, Color::hex(0xffffff, 0.06f));
    renderer_.drawText(I18n::tr("Tu puntuación:", "Your rating:"),
                       mx + 34.0f, compY + 12.0f, FontWeight::Medium, 13.5f, Color::hex(0xcbd5e1));

    for (int s = 0; s < 5; ++s) {
        const float sx = mx + 150.0f + s * 32.0f;
        reviewStarRects_[s] = {sx, compY + 6.0f, 28.0f, 28.0f};
        const bool filled = (s < reviewDraftStars_);
        renderer_.drawStar(sx + 14.0f, compY + 20.0f, 11.5f,
                           filled ? Color::hex(0xfbbf24) : Color::rgba(255, 255, 255, 0.25f));
    }

    std::string nickLbl = std::string(I18n::tr("Apodo: ", "Nick: ")) + reviews_.getNickname();
    const float nw = renderer_.measureText(nickLbl, FontWeight::Medium, 12.0f) + 20.0f;
    reviewNickRect_ = {mx + mw - nw - 32.0f, compY + 9.0f, nw, 26.0f};
    renderer_.drawRoundedRect(reviewNickRect_.x, reviewNickRect_.y, nw, 26.0f, 13.0f, Color::hex(0xffffff, 0.10f));
    renderer_.drawText(nickLbl, reviewNickRect_.x + 10.0f, reviewNickRect_.y + 6.0f,
                       FontWeight::Medium, 12.0f, Color::hex(0xe2e8f0));

    // Draft comment preview + Write / Submit buttons
    reviewWriteRect_ = {mx + 34.0f, compY + 46.0f, mw - 230.0f, 40.0f};
    renderer_.drawRoundedRect(reviewWriteRect_.x, reviewWriteRect_.y, reviewWriteRect_.w, reviewWriteRect_.h,
                              10.0f, Color::hex(0x070a10, 0.72f));
    renderer_.drawRoundedRectOutline(reviewWriteRect_.x, reviewWriteRect_.y, reviewWriteRect_.w, reviewWriteRect_.h,
                                     10.0f, 1.0f, Color::hex(0xffffff, 0.16f));
    std::string draftText = reviewDraftComment_.empty()
        ? I18n::tr("Pulsa △ o toca aquí para escribir un comentario (opcional)...",
                   "Press △ or tap here to write a comment (optional)...")
        : reviewDraftComment_;
    renderer_.drawTextTruncated(draftText, reviewWriteRect_.x + 12.0f, reviewWriteRect_.y + 12.0f,
                                reviewWriteRect_.w - 24.0f, FontWeight::Regular, 13.0f,
                                reviewDraftComment_.empty() ? Color::hex(0x64748b) : Color::hex(0xffffff));

    reviewSubmitRect_ = {mx + mw - 184.0f, compY + 46.0f, 152.0f, 40.0f};
    renderer_.drawRoundedRectGradientH(reviewSubmitRect_.x, reviewSubmitRect_.y,
                                       reviewSubmitRect_.w, reviewSubmitRect_.h, 20.0f,
                                       Color::hex(0x059669), Color::hex(0x10b981));
    renderer_.drawText(I18n::tr("× Publicar", "× Submit"),
                       reviewSubmitRect_.x + 76.0f, reviewSubmitRect_.y + 11.0f,
                       FontWeight::Bold, 14.0f, Color::hex(0xffffff), 0.5f);

    // Recent comments list
    float cy = compY + 116.0f;
    if (rev.comments.empty()) {
        renderer_.drawText(rev.loading
                               ? I18n::tr("Cargando comentarios de la comunidad...", "Loading community comments...")
                               : I18n::tr("Aún no hay comentarios para este juego.", "No comments yet for this game."),
                           mx + 24.0f, cy + 16.0f, FontWeight::Regular, 14.0f, Color::hex(0x94a3b8, rAlpha));
        glPopMatrix();
        return;
    }

    const int maxComments = 4;
    for (int i = 0; i < static_cast<int>(rev.comments.size()) && i < maxComments; ++i) {
        const auto& c = rev.comments[static_cast<size_t>(i)];
        renderer_.drawRoundedRect(mx + 20.0f, cy, mw - 40.0f, 54.0f, 10.0f, Color::hex(0xffffff, 0.05f * rAlpha));
        std::string langTag = c.lang;
        for (char& ch : langTag) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        char head[96];
        sceClibSnprintf(head, sizeof(head), "[%s] %s",
                        langTag.empty() ? "EN" : langTag.c_str(),
                        c.nickname.c_str());
        renderer_.drawText(head, mx + 32.0f, cy + 7.0f, FontWeight::Bold, 12.5f, Color::hex(0x7dd3fc, rAlpha));
        const float hw = renderer_.measureText(head, FontWeight::Bold, 12.5f);
        renderer_.drawStarRating(mx + 42.0f + hw, cy + 8.0f, 11.0f, static_cast<float>(c.rating), rAlpha);
        renderer_.drawTextTruncated(c.comment, mx + 32.0f, cy + 27.0f, mw - 64.0f,
                                    FontWeight::Regular, 13.5f, Color::hex(0xf1f5f9, rAlpha));
        cy += 60.0f;
    }
    glPopMatrix();
}

void PS5StoreUI::renderStorageOverlay() {
    if (!storageOpen_) return;

    renderer_.drawRect(0.0f, 0.0f, SCREEN_W, SCREEN_H, Color::hex(0x070a10, 0.97f));
    StorageReport rep = storage_.snapshot();

    // Header
    renderer_.drawText(I18n::tr("Almacenamiento y limpieza", "Storage & Cleanup"),
                       kSidePad, 18.0f, FontWeight::Bold, 24.0f, Color::hex(0xffffff));

    storageCloseRect_ = {SCREEN_W - kSidePad - 110.0f, 16.0f, 110.0f, 34.0f};
    renderer_.drawRoundedRect(storageCloseRect_.x, storageCloseRect_.y, storageCloseRect_.w, storageCloseRect_.h,
                              17.0f, Color::hex(0xffffff, 0.14f));
    renderer_.drawText(I18n::tr("Cerrar", "Close"), storageCloseRect_.x + 55.0f, storageCloseRect_.y + 9.0f,
                       FontWeight::Bold, 13.5f, Color::hex(0xffffff), 0.5f);

    // Big PS5 Free/Total Space summary for ux0: + ur0:/uma0:
    std::string bigLine = rep.ux0.available
        ? (CatalogManager::formatBytes(rep.ux0.freeBytes) + I18n::tr(" libres de ", " free of ") +
           CatalogManager::formatBytes(rep.ux0.totalBytes) + "  (ux0:)")
        : I18n::tr("Escaneando almacenamiento...", "Scanning storage...");
    renderer_.drawText(bigLine, kSidePad, 54.0f, FontWeight::Bold, 18.0f, Color::hex(0x38bdf8));

    std::string subMounts;
    if (rep.ur0.available) {
        subMounts += "ur0: " + CatalogManager::formatBytes(rep.ur0.freeBytes) + " / " + CatalogManager::formatBytes(rep.ur0.totalBytes);
    }
    if (rep.uma0.available) {
        if (!subMounts.empty()) subMounts += "   •   ";
        subMounts += "uma0: " + CatalogManager::formatBytes(rep.uma0.freeBytes) + " / " + CatalogManager::formatBytes(rep.uma0.totalBytes);
    }
    if (!subMounts.empty()) {
        renderer_.drawText(subMounts, SCREEN_W - kSidePad, 58.0f, FontWeight::Medium, 12.5f,
                           Color::hex(0x94a3b8), 1.0f);
    }

    // PS5 Multicolor Segmented Storage Bar (5 categories)
    const float barX = kSidePad;
    const float barY = 88.0f;
    const float barW = SCREEN_W - kSidePad * 2.0f;
    const float barH = 22.0f;
    renderer_.drawRoundedRect(barX, barY, barW, barH, 11.0f, Color::hex(0xffffff, 0.10f));

    const uint64_t denom = (rep.ux0.totalBytes > 0) ? rep.ux0.totalBytes : 1ULL;
    struct SegSpec { const char* lblEs; const char* lblEn; uint64_t bytes; uint32_t col; };
    SegSpec segs[5] = {
        {"Juegos / Ports Vita", "PS Vita Games & Ports", rep.vitaGamesBytes, 0x0070d1},
        {"PSP / PS1",           "PSP & PS1",             rep.pspPs1Bytes,    0x8b5cf6},
        {"ROMs / Emuladores",   "ROMs & Emulators",      rep.romsEmusBytes,  0x10b981},
        {"Caché PS Vita Hub",   "PS Vita Hub Cache",     rep.hubCacheBytes,  0x06b6d4},
        {"Basura / Temporales", "Junk & Temps",          rep.junkTempBytes,  0xef4444}
    };

    float curX = barX;
    for (int i = 0; i < 5; ++i) {
        if (segs[i].bytes == 0) continue;
        float sw = static_cast<float>(static_cast<double>(segs[i].bytes) / static_cast<double>(denom)) * barW;
        if (sw < 6.0f) sw = 6.0f;
        if (curX + sw > barX + barW) sw = std::max(0.0f, barX + barW - curX);
        if (sw > 1.0f) {
            renderer_.drawRoundedRect(curX, barY, sw, barH, 4.0f, Color::hex(segs[i].col));
            curX += sw + 2.0f;
        }
    }

    // Legend row
    float lx = kSidePad;
    const float ly = 120.0f;
    for (int i = 0; i < 5; ++i) {
        renderer_.drawCircle(lx + 6.0f, ly + 7.0f, 5.0f, Color::hex(segs[i].col), 12);
        std::string txt = std::string(I18n::tr(segs[i].lblEs, segs[i].lblEn)) + ": " +
                          CatalogManager::formatBytes(segs[i].bytes);
        renderer_.drawText(txt, lx + 16.0f, ly, FontWeight::Medium, 11.5f, Color::hex(0xe2e8f0));
        lx += renderer_.measureText(txt, FontWeight::Medium, 11.5f) + 28.0f;
    }

    // One-tap Cleaning Action Buttons
    const float btnY = 148.0f;
    const float btnH = 40.0f;
    const float b1W = 360.0f;
    storageCleanJunkRect_ = {kSidePad, btnY, b1W, btnH};
    if (storageFocusIdx_ == 0) renderer_.drawPS5PillFocusRing(kSidePad, btnY, b1W, btnH, renderer_.elapsedTime());
    renderer_.drawRoundedRectGradientH(kSidePad, btnY, b1W, btnH, 20.0f, Color::hex(0xdc2626), Color::hex(0xef4444));
    std::string b1Lbl = std::string(I18n::tr("Limpiar basura y temporales (", "Clean junk & temps (")) +
                        CatalogManager::formatBytes(rep.junkTempBytes) + ")";
    renderer_.drawText(b1Lbl, kSidePad + b1W * 0.5f, btnY + 12.0f, FontWeight::Bold, 13.5f, Color::hex(0xffffff), 0.5f);

    const float b2X = kSidePad + b1W + 16.0f;
    const float b2W = 320.0f;
    storageClearCacheRect_ = {b2X, btnY, b2W, btnH};
    if (storageFocusIdx_ == 1) renderer_.drawPS5PillFocusRing(b2X, btnY, b2W, btnH, renderer_.elapsedTime());
    renderer_.drawRoundedRect(b2X, btnY, b2W, btnH, 20.0f, Color::hex(0x0070d1, 0.35f));
    renderer_.drawRoundedRectOutline(b2X, btnY, b2W, btnH, 20.0f, 1.2f, Color::hex(0x38bdf8, 0.75f));
    std::string b2Lbl = std::string(I18n::tr("Vaciar caché de carátulas (", "Clear cover cache (")) +
                        CatalogManager::formatBytes(rep.hubCacheBytes) + ")";
    renderer_.drawText(b2Lbl, b2X + b2W * 0.5f, btnY + 12.0f, FontWeight::Bold, 13.5f, Color::hex(0xe0f2fe), 0.5f);

    // Quick Uninstaller Explorer (largest -> smallest)
    renderer_.drawText(I18n::tr("Elementos más grandes (ordenados por tamaño):", "Largest installed items (by size):"),
                       kSidePad, 202.0f, FontWeight::Bold, 15.0f, Color::hex(0xffffff));

    storageDelHits_.clear();
    float ry = 228.0f;
    const int maxRows = 6;
    const int startRow = std::max(0, (storageFocusIdx_ - 2) - maxRows + 2);
    for (int i = startRow; i < static_cast<int>(rep.largestItems.size()) && (i - startRow) < maxRows; ++i) {
        const auto& it = rep.largestItems[static_cast<size_t>(i)];
        const bool foc = (storageFocusIdx_ == i + 2);
        const float rw = SCREEN_W - kSidePad * 2.0f;
        const float rh = 44.0f;
        renderer_.drawRoundedRect(kSidePad, ry, rw, rh, 10.0f,
                                  foc ? Color::hex(0x1e293b, 0.96f) : Color::hex(0xffffff, 0.06f));
        renderer_.drawRoundedRectOutline(kSidePad, ry, rw, rh, 10.0f, foc ? 1.5f : 1.0f,
                                         foc ? Color::hex(0x38bdf8) : Color::hex(0xffffff, 0.10f));
        renderer_.drawTextTruncated(it.title, kSidePad + 14.0f, ry + 7.0f, 520.0f,
                                    FontWeight::Bold, 14.5f, Color::hex(0xffffff));
        renderer_.drawTextTruncated(it.category + "  •  " + it.path, kSidePad + 14.0f, ry + 25.0f, 520.0f,
                                    FontWeight::Regular, 11.5f, Color::hex(0x94a3b8));
        renderer_.drawText(CatalogManager::formatBytes(it.sizeBytes), kSidePad + rw - 134.0f, ry + 13.0f,
                           FontWeight::Bold, 14.0f, Color::hex(0x7dd3fc), 1.0f);

        UiRect delR{kSidePad + rw - 114.0f, ry + 8.0f, 102.0f, 28.0f};
        renderer_.drawRoundedRect(delR.x, delR.y, delR.w, delR.h, 14.0f, Color::hex(0xef4444, 0.28f));
        renderer_.drawText(I18n::tr("Borrar", "Delete"), delR.x + 51.0f, delR.y + 7.0f,
                           FontWeight::Bold, 12.5f, Color::hex(0xfca5a5), 0.5f);
        storageDelHits_.push_back({delR, i});
        ry += rh + 6.0f;
    }
}

void PS5StoreUI::renderVariantSelectorModal() {
    if (!variantModalOpen_ || !hubOpen_) return;

    renderer_.drawRect(0.0f, 0.0f, SCREEN_W, SCREEN_H, Color::hex(0x04070e, 0.80f));
    const float mw = 640.0f;
    const float mh = 340.0f;
    const float mx = (SCREEN_W - mw) * 0.5f;
    const float my = (SCREEN_H - mh) * 0.5f;

    renderer_.drawRoundedRect(mx, my, mw, mh, 16.0f, Color::hex(0x0f172a, 0.98f));
    renderer_.drawRoundedRectOutline(mx, my, mw, mh, 16.0f, 1.4f, Color::hex(0x38bdf8, 0.50f));
    renderer_.drawText(I18n::tr("Seleccionar versión / fuente", "Select version / source"),
                       mx + 22.0f, my + 18.0f, FontWeight::Bold, 20.0f, Color::hex(0xffffff));

    variantCloseRect_ = {mx + mw - 104.0f, my + 14.0f, 84.0f, 30.0f};
    renderer_.drawRoundedRect(variantCloseRect_.x, variantCloseRect_.y, 84.0f, 30.0f, 15.0f, Color::hex(0xffffff, 0.14f));
    renderer_.drawText(I18n::tr("Cerrar", "Close"), variantCloseRect_.x + 42.0f, variantCloseRect_.y + 7.0f,
                       FontWeight::Bold, 12.5f, Color::hex(0xffffff), 0.5f);

    variantRowRects_.clear();
    float ry = my + 64.0f;
    for (size_t i = 0; i < hubEntry_.variants.size() && i < 5; ++i) {
        const auto& v = hubEntry_.variants[i];
        const bool sel = (static_cast<int>(i) == variantModalIdx_);
        const bool active = (static_cast<int>(i) == hubEntry_.activeVariantIdx);
        UiRect r{mx + 20.0f, ry, mw - 40.0f, 48.0f};
        variantRowRects_.push_back(r);

        renderer_.drawRoundedRect(r.x, r.y, r.w, r.h, 11.0f,
                                  sel ? Color::hex(0xffffff) : Color::hex(0xffffff, 0.07f));
        std::string head = "v" + v.version + "  —  " + v.sourceName +
                           (i == 0 ? I18n::tr(" (Más reciente)", " (Newest)") : "");
        renderer_.drawTextTruncated(head, r.x + 14.0f, r.y + 7.0f, r.w - 130.0f,
                                    FontWeight::Bold, 14.5f, sel ? Color::hex(0x070a10) : Color::hex(0xffffff));
        std::string sub = v.sizeLabel + (v.versionDate.empty() ? "" : ("  •  " + v.versionDate));
        renderer_.drawTextTruncated(sub, r.x + 14.0f, r.y + 27.0f, r.w - 130.0f,
                                    FontWeight::Regular, 12.0f, sel ? Color::hex(0x334155) : Color::hex(0x94a3b8));
        if (active) {
            renderer_.drawText(I18n::tr("ACTIVA", "ACTIVE"), r.x + r.w - 14.0f, r.y + 16.0f,
                               FontWeight::Bold, 12.0f, sel ? Color::hex(0x059669) : Color::hex(0x34d399), 1.0f);
        }
        ry += 54.0f;
    }
}

void PS5StoreUI::renderSourcesStatusModal() {
    if (!sourcesModalOpen_) return;

    renderer_.drawRect(0.0f, 0.0f, SCREEN_W, SCREEN_H, Color::hex(0x000000, 0.80f));
    const float w = 640.0f;
    const float h = 370.0f;
    const float x = (SCREEN_W - w) * 0.5f;
    const float y = (SCREEN_H - h) * 0.5f;

    renderer_.drawRoundedRect(x, y, w, h, 16.0f, Color::hex(0x0b101b, 0.98f));
    renderer_.drawRoundedRectOutline(x, y, w, h, 16.0f, 1.5f, Color::hex(0x38bdf8, 0.45f));

    renderer_.drawText(I18n::tr("Estado de Catálogos y Fuentes", "Catalog Sources & Status"),
                       x + 24.0f, y + 20.0f, FontWeight::Bold, 20.0f, Color::hex(0xffffff));

    sourcesCloseRect_ = {x + w - 104.0f, y + 16.0f, 84.0f, 30.0f};
    renderer_.drawRoundedRect(sourcesCloseRect_.x, sourcesCloseRect_.y, sourcesCloseRect_.w, sourcesCloseRect_.h,
                              15.0f, Color::hex(0xffffff, 0.14f));
    renderer_.drawText(I18n::tr("Cerrar", "Close"), sourcesCloseRect_.x + 42.0f, sourcesCloseRect_.y + 8.0f,
                       FontWeight::Bold, 12.5f, Color::hex(0xffffff), 0.5f);

    CatalogStatus st = catalogs_.status();
    float ry = y + 66.0f;
    auto drawRow = [&](const char* name, size_t cnt, const std::string& detail, uint32_t col) {
        renderer_.drawRoundedRect(x + 24.0f, ry, w - 48.0f, 40.0f, 10.0f, Color::hex(0xffffff, 0.06f));
        renderer_.drawCircle(x + 42.0f, ry + 20.0f, 5.5f, Color::hex(col), 14);
        renderer_.drawText(name, x + 58.0f, ry + 11.0f, FontWeight::Bold, 15.0f, Color::hex(0xffffff));
        std::string rightTxt = std::to_string(cnt) + I18n::tr(" títulos", " titles");
        if (!detail.empty()) rightTxt += "  •  " + detail;
        renderer_.drawText(rightTxt, x + w - 40.0f, ry + 12.0f, FontWeight::Bold, 13.5f,
                           Color::hex(col), 1.0f);
        ry += 48.0f;
    };

    drawRow("PSVitaAlive", st.psVitaAliveCount, "OK", 0x38bdf8);
    drawRow("VitaDB", st.vitadbCount, st.vitadbStatus, st.vitadbCount > 0 ? 0x34d399 : 0xf87171);
    drawRow("VitaForge", st.vitaForgeCount, st.vitaForgeCount > 0 ? "OK" : "Sin caché", 0xa78bfa);

    // Quick Source Filter pills
    renderer_.drawText(I18n::tr("Filtrar catálogo por fuente:", "Filter catalog by source:"),
                       x + 24.0f, ry + 6.0f, FontWeight::Bold, 14.0f, Color::hex(0xe2e8f0));
    ry += 30.0f;

    static const char* const kLabels[4] = {"Todas", "PSVitaAlive", "VitaDB", "VitaForge"};
    static const char* const kKeys[4]   = {"", "PSVitaAlive", "VitaDB", "VitaForge"};
    const float pw = (w - 48.0f - 30.0f) / 4.0f;
    for (int i = 0; i < 4; ++i) {
        float px = x + 24.0f + i * (pw + 10.0f);
        sourcesFilterRects_[i] = {px, ry, pw, 36.0f};
        bool active = (activeSourceFilter_ == kKeys[i]);
        bool foc = (sourcesModalFocus_ == i);
        if (foc) renderer_.drawPS5PillFocusRing(px, ry, pw, 36.0f, renderer_.elapsedTime());
        renderer_.drawRoundedRect(px, ry, pw, 36.0f, 18.0f,
                                  active ? Color::hex(0x0070d1) : Color::hex(0xffffff, 0.12f));
        renderer_.drawText(kLabels[i], px + pw * 0.5f, ry + 10.0f, FontWeight::Bold, 13.0f,
                           Color::hex(0xffffff), 0.5f);
    }

    // Force Reload VitaDB Button
    ry += 52.0f;
    const float bw = 320.0f;
    const float bx = x + (w - bw) * 0.5f;
    sourcesReloadVdbRect_ = {bx, ry, bw, 40.0f};
    if (sourcesModalFocus_ == 4) renderer_.drawPS5PillFocusRing(bx, ry, bw, 40.0f, renderer_.elapsedTime());
    renderer_.drawRoundedRectGradientH(bx, ry, bw, 40.0f, 20.0f, Color::hex(0x059669), Color::hex(0x10b981));
    renderer_.drawText(I18n::tr("Forzar recarga de VitaDB", "Force reload VitaDB"),
                       bx + bw * 0.5f, ry + 12.0f, FontWeight::Bold, 14.0f, Color::hex(0xffffff), 0.5f);
}

void PS5StoreUI::render() {
    renderer_.drawBaseBackground();
    renderer_.drawParticles();

    if (!hubOpen_ || hubAnim_ < 0.99f) {
        if (activeTab_ < static_cast<int>(TopTab::Ports)) {
            renderHomeBrowseView(lastDt_);
        } else {
            renderGridTabView(lastDt_);
        }
        renderTopBar();
        renderFooterBar();
        renderTopOptionsPopover();
    }

    if (hubOpen_ || hubAnim_ > 0.01f) {
        renderGameHubView(lastDt_);
    }

    renderReviewsModal();
    renderVariantSelectorModal();
    renderStorageOverlay();
    renderSourcesStatusModal();
    renderCreditsModal();
    renderLegalModal();
    renderDownloadErrorModal();
    renderReportErrorModal();
    renderFavoritesOverlay();
    renderSearchOverlay();
    renderDownloadsDrawer(lastDt_);
    renderUninstallConfirmModal();
    renderLowSpaceModal();
    renderSyncMenuModal();
    renderPluginSetupModal();
    renderRebootBadge();
    renderRebootRequiredModal();
    renderSyncNotification();
    renderToast();

    if (bootSplashAlpha_ > 0.005f) {
        CatalogStatus st = catalogs_.status();
        const float prog = st.synced ? 1.0f : std::max(0.25f, static_cast<float>(st.progressPct) / 100.0f);
        const std::string statusMsg = st.synced
            ? I18n::tr("Catálogo listo", "Catalog ready")
            : I18n::tr("Cargando biblioteca local...", "Loading local library...");
        renderer_.drawBootSplash(prog, statusMsg, bootSplashAlpha_);
    }
}

} // namespace ps5
