#include "ui/screens.hpp"
#include "common/logger.hpp"
#include "common/version.hpp"
#include "system/i18n.hpp"

#include <psp2/common_dialog.h>
#include <psp2/ime_dialog.h>
#include <psp2/kernel/clib.h>
#include <psp2/rtc.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ps5 {

namespace {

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

static const CategoryCardSpec kGenreCards[6] = {
    {"action",     "Acción",      "Action",     0x991b1b, 0x180a10, 0xf87171},
    {"racing",     "Conducción",  "Racing",     0xb45309, 0x1a1108, 0xfbbf24},
    {"rpg",        "RPG",         "RPG",        0x6d28d9, 0x130c26, 0xc4b5fd},
    {"platformer", "Plataformas", "Platformer", 0x047857, 0x071d18, 0x34d399},
    {"indie",      "Indie",       "Indie",      0x0f766e, 0x071d20, 0x5eead4},
    {"adventure",  "Aventura",    "Adventure",  0x1d4ed8, 0x0a1428, 0x93c5fd}
};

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
        uint16_t cp = in[i];
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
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
        case 3: return I18n::tr("Utilidades", "Utilities");
        case 4: return I18n::tr("Explorar", "Browse");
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

void PS5StoreUI::init() {
    touchCtrl_.init();
    refreshRowsFromCatalog();
    updateSystemInfo(10.0f);

    pluginReport_ = PluginInstaller::auditSystem();
    if (pluginReport_.needsInstallOrUpdate) {
        pluginModalOpen_ = true;
        pluginInstallDone_ = false;
        pluginModalBtnFocus_ = 0;
    }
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

    rebuildGridForActiveTab();
    if (searchOpen_) {
        searchResults_ = catalogs_.search(searchQuery_, 120);
    }
    if (favoritesOpen_) {
        favoriteItems_ = catalogs_.getFavoritesList(120);
    }
    syncInstalledFlags();

    const auto& curRow = getRowVector(focusedRow_);
    if (!curRow.empty() && focusedCol_ >= static_cast<int>(curRow.size())) {
        focusedCol_ = static_cast<int>(curRow.size()) - 1;
    }
}

void PS5StoreUI::rebuildGridForActiveTab() {
    if (activeTab_ == static_cast<int>(TopTab::Ports)) {
        auto all = catalogs_.getRowPortsAndHomebrew(300);
        gridItems_.clear();
        for (const auto& e : all) {
            if (portsSubFilter_ == 0 ||
                (portsSubFilter_ == 1 && e.platform == PlatformKind::Port) ||
                (portsSubFilter_ == 2 && e.platform == PlatformKind::Homebrew)) {
                gridItems_.push_back(e);
            }
        }
    } else if (activeTab_ == static_cast<int>(TopTab::Utilities)) {
        gridItems_.clear();
        if (utilitiesSubFilter_ == 0 || utilitiesSubFilter_ == 2) {
            auto p = catalogs_.getRowPlugins(60);
            gridItems_.insert(gridItems_.end(), p.begin(), p.end());
        }
        if (utilitiesSubFilter_ == 0 || utilitiesSubFilter_ == 1) {
            auto u = catalogs_.getRowUtilities(260);
            gridItems_.insert(gridItems_.end(), u.begin(), u.end());
        }
    } else if (activeTab_ == static_cast<int>(TopTab::Explore)) {
        const std::string platKey = (explorePlatformIdx_ >= 0 && explorePlatformIdx_ < kPlatformCardCount)
            ? kPlatformCards[explorePlatformIdx_].key : "";
        const std::string genreKey = (exploreGenreIdx_ >= 0 && exploreGenreIdx_ < kGenreCardCount)
            ? kGenreCards[exploreGenreIdx_].key : "";
        gridItems_ = catalogs_.getExploreFiltered(platKey, genreKey, 300);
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
    sysPollAccum_ += dt;
    if (sysPollAccum_ >= 2.0f) {
        sysPollAccum_ = 0.0f;
        SceDateTime time{};
        if (sceRtcGetCurrentClockLocalTime(&time) >= 0) {
            char clk[16];
            sceClibSnprintf(clk, sizeof(clk), "%02u:%02u",
                            static_cast<unsigned>(time.hour),
                            static_cast<unsigned>(time.minute));
            clockText_ = clk;
        }
        uint64_t freeB = BgdlManager::getUx0FreeBytes();
        ux0FreeText_ = (freeB > 0) ? CatalogManager::formatBytes(freeB) : "ux0:";
    }

    bgdlPollAccum_ += dt;
    if (bgdlPollAccum_ >= 1.5f) {
        bgdlPollAccum_ = 0.0f;
        bgdl_.pollNativeBgdlTasks();
    }
}

void PS5StoreUI::openNativeImeKeyboard() {
    if (imeActive_) return;

    SceImeDialogParam param;
    sceImeDialogParamInit(&param);
    utf8ToUtf16(I18n::tr("Buscar en PS Vita Hub", "Search PS Vita Hub"), imeTitleBuf_, 64);
    utf8ToUtf16(searchQuery_, imeInputBuf_, 128);

    param.supportedLanguages = 0;
    param.languagesForced = SCE_FALSE;
    param.type = SCE_IME_TYPE_BASIC_LATIN;
    param.option = 0;
    param.title = imeTitleBuf_;
    param.maxTextLength = 64;
    param.initialText = imeInputBuf_;
    param.inputTextBuffer = imeInputBuf_;

    if (sceImeDialogInit(&param) >= 0) {
        imeActive_ = true;
    }
}

void PS5StoreUI::updateImeDialog() {
    if (!imeActive_) return;
    SceCommonDialogStatus st = sceImeDialogGetStatus();
    if (st == SCE_COMMON_DIALOG_STATUS_FINISHED) {
        SceImeDialogResult res{};
        sceImeDialogGetResult(&res);
        if (res.button == SCE_IME_DIALOG_BUTTON_ENTER) {
            searchQuery_ = utf16ToUtf8(imeInputBuf_);
            searchResults_ = catalogs_.search(searchQuery_, 120);
            syncInstalledFlags();
            searchFocusIdx_ = 0;
            searchScrollY_ = 0.0f;
        }
        sceImeDialogTerm();
        imeActive_ = false;
    }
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
    activeTab_ = (idx + 5) % 5;
    if (activeTab_ == static_cast<int>(TopTab::Latest)) {
        focusedRow_ = 0;
        focusedCol_ = 0;
    } else if (activeTab_ == static_cast<int>(TopTab::Collections)) {
        focusedRow_ = 1;
        focusedCol_ = 0;
    } else {
        exploreFocusZone_ = (activeTab_ == static_cast<int>(TopTab::Explore)) ? 0 : 2;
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

    // Populate dynamic Ken Burns gallery slides & prefetch them in background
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
    for (size_t i = 0; i < hubGalleryUrls_.size(); ++i) {
        textures_.prefetchTexture(hubEntry_.id + "_gal_" + std::to_string(i), hubGalleryUrls_[i], false);
    }
    hubSlideIdx_ = 0;
    hubPrevSlideIdx_ = -1;
    hubSlideTimer_ = 0.0f;
    hubCrossfadeTimer_ = 0.0f;
    hubKenBurnsTime_ = 0.0f;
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
    hubMenuOpen_ = false;
}

void PS5StoreUI::openContextMenu() {
    hubMenuOpen_ = !hubMenuOpen_;
    hubMenuIdx_ = 0;
}

void PS5StoreUI::applyContextMenuOption(int idx) {
    hubMenuIdx_ = idx;
    hubMenuOpen_ = false;
    if (idx == 0) {
        selectedMode_ = DownloadMode::FullPackage;
        showToast(I18n::tr("Paquete completo", "Full package"),
                  I18n::tr("Juego + Data Files seleccionados", "Game + Data Files selected"));
    } else if (idx == 1) {
        selectedMode_ = DownloadMode::BaseOnly;
        showToast(I18n::tr("Solo ejecutable", "Base package only"),
                  I18n::tr("Solo VPK / PKG base seleccionado", "Base VPK / PKG only selected"));
    } else {
        std::string msg;
        bgdl_.regenerateZrifLicense(hubEntry_, msg);
        showToast(I18n::tr("Licencia NoNpDrm", "NoNpDrm License"), msg);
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
    }
}

void PS5StoreUI::openSearchOverlay(bool launchKeyboard) {
    topOptionsOpen_ = false;
    touchScrollControl_ = false;
    touchCtrl_.cancelInertia();
    favoritesOpen_ = false;
    searchOpen_ = true;
    drawerOpen_ = false;
    searchResults_ = catalogs_.search(searchQuery_, 120);
    syncInstalledFlags();
    searchFocusIdx_ = 0;
    searchScrollY_ = 0.0f;
    if (launchKeyboard) {
        openNativeImeKeyboard();
    }
}

void PS5StoreUI::closeSearchOverlay() {
    searchOpen_ = false;
}

void PS5StoreUI::toggleFavoritesOverlay(int forceState) {
    topOptionsOpen_ = false;
    if (forceState == 0) favoritesOpen_ = false;
    else if (forceState == 1) favoritesOpen_ = true;
    else favoritesOpen_ = !favoritesOpen_;

    if (favoritesOpen_) {
        touchScrollControl_ = false;
        touchCtrl_.cancelInertia();
        searchOpen_ = false;
        drawerOpen_ = false;
        favoriteItems_ = catalogs_.getFavoritesList(120);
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
        bgdl_.pollNativeBgdlTasks();
        drawerScrollY_ = 0.0f;
        drawerFocusIdx_ = 0;
    }
}

void PS5StoreUI::handleBackAction() {
    if (syncMenuOpen_) { syncMenuOpen_ = false; return; }
    if (uninstallModalOpen_) { uninstallModalOpen_ = false; return; }
    if (pluginModalOpen_) { pluginModalOpen_ = false; return; }
    if (topOptionsOpen_) { topOptionsOpen_ = false; return; }
    if (favoritesOpen_) { favoritesOpen_ = false; return; }
    if (searchOpen_) { closeSearchOverlay(); return; }
    if (drawerOpen_) { toggleDownloadsDrawer(0); return; }
    if (hubOpen_) {
        if (hubMenuOpen_) { hubMenuOpen_ = false; return; }
        closeGameHub();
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
    if (topOptionsOpen_) {
        for (int i = 0; i < 5; ++i) {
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
        if (hitRect(tx, ty, kSidePad, 18.0f, 760.0f, 48.0f)) {
            openNativeImeKeyboard();
            return;
        }
        if (hitRect(tx, ty, 800.0f, 18.0f, 134.0f, 48.0f)) {
            closeSearchOverlay();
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
                closeSearchOverlay();
                openGameHub(searchResults_[i]);
                return;
            }
        }
        return;
    }

    // 4) Game Hub touch
    if (hubOpen_) {
        if (hubBackRect_.contains(tx, ty)) { closeGameHub(); return; }
        if (hubDownloadsRect_.contains(tx, ty)) { toggleDownloadsDrawer(1); return; }
        if (hubMenuOpen_) {
            for (int i = 0; i < 3; ++i) {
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
            // Instant 0 ms tactile animation + non-blocking worker enqueue!
            triggerDownloadCtaAnimation(hubEntry_.id, true);
            std::string immMsg;
            if (!bgdl_.enqueueDownloadAsync(hubEntry_, selectedMode_, immMsg)) {
                ctaConfirmTimer_ = 0.0f;
                showToast(I18n::tr("Descarga", "Download"), immMsg);
            }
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

    // 5) Top Bar touch
    if (ty <= kTopBarH + 4.0f) {
        for (int i = 0; i < 5; ++i) {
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
                    if (activeTab_ == static_cast<int>(TopTab::Ports)) portsSubFilter_ = i;
                    else utilitiesSubFilter_ = i;
                    gridFocusIdx_ = 0;
                    gridScrollY_ = 0.0f;
                    rebuildGridForActiveTab();
                    syncInstalledFlags();
                    return;
                }
            }
        }

        const int cols = 5;
        const float cellW = kTileSize + kTileGap;
        const float cellH = kTileSize + 24.0f;
        const float gridTop = isExplore ? 334.0f : 148.0f;
        const float clipTop = isExplore ? (kTopBarH + 2.0f) : 128.0f;
        const float gridY0 = gridTop - gridScrollY_;
        if (ty >= clipTop && ty <= SCREEN_H - kBottomBarH) {
            for (size_t i = 0; i < gridItems_.size(); ++i) {
                int r = static_cast<int>(i) / cols;
                int c = static_cast<int>(i) % cols;
                float cx = kGridSidePad + c * cellW;
                float cy = gridY0 + r * cellH;
                if (cy + kTileSize < clipTop || cy > SCREEN_H - kBottomBarH) continue;
                if (hitRect(tx, ty, cx, cy, kTileSize, kTileSize)) {
                    gridFocusIdx_ = static_cast<int>(i);
                    exploreFocusZone_ = 2;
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
            triggerDownloadCtaAnimation(focused->id, false);
            std::string immMsg;
            if (!bgdl_.enqueueDownloadAsync(*focused, DownloadMode::FullPackage, immMsg)) {
                ctaConfirmTimer_ = 0.0f;
                showToast(I18n::tr("Descarga", "Download"), immMsg);
            }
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

    if (tf.tapped) {
        handleTouchTap(tf.x, tf.y);
        return;
    }

    // Modal popups only accept taps (no background drag)
    if (pluginModalOpen_ || uninstallModalOpen_ || syncMenuOpen_ || topOptionsOpen_) {
        touchCtrl_.notifyOverscrollActive(false);
        return;
    }

    const bool dragH = (tf.state == TouchState::DraggingH);
    const bool dragV = (tf.state == TouchState::DraggingV);
    const bool inertH = (tf.state == TouchState::Inertia && tf.activeAxis == TouchAxis::Horizontal);
    const bool inertV = (tf.state == TouchState::Inertia && tf.activeAxis == TouchAxis::Vertical);
    const float cellH = kTileSize + 24.0f;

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
        if (dragV || inertV) {
            const bool isExplore = (activeTab_ == static_cast<int>(TopTab::Explore));
            const float gridTop = isExplore ? 334.0f : 148.0f;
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

    // 0c) Top-bar Options popover (•••)
    if (topOptionsOpen_) {
        if (input.pressed & SCE_CTRL_CIRCLE) { topOptionsOpen_ = false; return; }
        if (input.navUp) topOptionsIdx_ = (topOptionsIdx_ + 4) % 5;
        if (input.navDown) topOptionsIdx_ = (topOptionsIdx_ + 1) % 5;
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
        const int total = static_cast<int>(searchResults_.size());
        const int cols = 5;
        if (total > 0) {
            if (input.navRight && searchFocusIdx_ + 1 < total) ++searchFocusIdx_;
            if (input.navLeft && searchFocusIdx_ > 0) --searchFocusIdx_;
            if (input.navDown && searchFocusIdx_ + cols < total) searchFocusIdx_ += cols;
            if (input.navUp && searchFocusIdx_ - cols >= 0) searchFocusIdx_ -= cols;
            if (input.pressed & SCE_CTRL_CROSS) {
                CatalogEntry chosen = searchResults_[static_cast<size_t>(searchFocusIdx_)];
                closeSearchOverlay();
                openGameHub(chosen);
            }
        }
        return;
    }

    // 4) Game Hub
    if (hubOpen_) {
        if (hubMenuOpen_) {
            if (input.navUp) hubMenuIdx_ = (hubMenuIdx_ + 2) % 3;
            if (input.navDown) hubMenuIdx_ = (hubMenuIdx_ + 1) % 3;
            if (input.pressed & SCE_CTRL_CROSS) applyContextMenuOption(hubMenuIdx_);
            return;
        }

        DownloadTaskInfo dlInfo;
        const bool isDownloading = bgdl_.findTaskForGame(hubEntry_.id, dlInfo) &&
                                   dlInfo.state != TaskState::Completed &&
                                   dlInfo.state != TaskState::Failed;
        const bool canUninstall = hubEntry_.isInstalled && hubEntry_.platform != PlatformKind::Plugin;
        const bool hasFourthBtn = isDownloading || canUninstall;
        const int maxBtn = hasFourthBtn ? 3 : 2;
        if (hubButtonFocus_ > maxBtn) hubButtonFocus_ = maxBtn;

        if (input.pressed & SCE_CTRL_LTRIGGER) { advanceHubSlide(-1); return; }
        if (input.pressed & SCE_CTRL_RTRIGGER) { advanceHubSlide(+1); return; }

        if (input.navRight) hubButtonFocus_ = std::min(maxBtn, hubButtonFocus_ + 1);
        if (input.navLeft) hubButtonFocus_ = std::max(0, hubButtonFocus_ - 1);
        if (input.pressed & SCE_CTRL_CROSS) {
            if (hubButtonFocus_ == 0) {
                // Immediate 0 ms animation + async worker enqueue!
                triggerDownloadCtaAnimation(hubEntry_.id, true);
                std::string immMsg;
                if (!bgdl_.enqueueDownloadAsync(hubEntry_, selectedMode_, immMsg)) {
                    ctaConfirmTimer_ = 0.0f;
                    showToast(I18n::tr("Descarga", "Download"), immMsg);
                }
            } else if (hubButtonFocus_ == 1) {
                openContextMenu();
            } else if (hubButtonFocus_ == 2) {
                catalogs_.toggleFavorite(hubEntry_.id);
                showToast(I18n::tr("Favoritos", "Favorites"),
                          catalogs_.isFavorite(hubEntry_.id)
                              ? I18n::tr("Añadido a favoritos", "Added to favorites")
                              : I18n::tr("Eliminado de favoritos", "Removed from favorites"));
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

    // 7) L1 / R1 switches Top Bar tabs
    if (input.pressed & SCE_CTRL_LTRIGGER) { selectTopTab(activeTab_ - 1); return; }
    if (input.pressed & SCE_CTRL_RTRIGGER) { selectTopTab(activeTab_ + 1); return; }

    // 8) Grid Tabs navigation (Ports / Utilities / Explore)
    if (activeTab_ >= static_cast<int>(TopTab::Ports)) {
        const bool isExplore = (activeTab_ == static_cast<int>(TopTab::Explore));
        if (isExplore && exploreFocusZone_ == 0) {
            if (input.navRight && explorePlatFocusIdx_ + 1 < kPlatformCardCount) ++explorePlatFocusIdx_;
            if (input.navLeft && explorePlatFocusIdx_ > 0) --explorePlatFocusIdx_;
            if (input.navDown) {
                exploreFocusZone_ = 1;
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
            if (input.navUp) {
                exploreFocusZone_ = 0;
            }
            if (input.navDown && !gridItems_.empty()) {
                exploreFocusZone_ = 2;
            }
            if (input.pressed & SCE_CTRL_CROSS) {
                exploreGenreIdx_ = (exploreGenreIdx_ == exploreGenreFocusIdx_) ? -1 : exploreGenreFocusIdx_;
                gridFocusIdx_ = 0;
                gridScrollY_ = 0.0f;
                rebuildGridForActiveTab();
                syncInstalledFlags();
            }
            return;
        }

        const int total = static_cast<int>(gridItems_.size());
        const int cols = 5;
        if (total > 0) {
            if (input.navRight && gridFocusIdx_ + 1 < total) ++gridFocusIdx_;
            if (input.navLeft && gridFocusIdx_ > 0) --gridFocusIdx_;
            if (input.navDown && gridFocusIdx_ + cols < total) gridFocusIdx_ += cols;
            if (input.navUp) {
                if (gridFocusIdx_ - cols >= 0) {
                    gridFocusIdx_ -= cols;
                } else if (isExplore) {
                    exploreFocusZone_ = 1;
                }
            }
            if (input.pressed & SCE_CTRL_CROSS) {
                openGameHub(gridItems_[static_cast<size_t>(gridFocusIdx_)]);
            }
        } else if (isExplore && input.navUp) {
            exploreFocusZone_ = 1;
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
    lastDt_ = clampf(dt, 0.001f, 0.05f);
    updateSystemInfo(lastDt_);
    updateImeDialog();

    // Surface async worker notifications (BGDL handoff / plugin install / async uninstall / errors)
    std::string asyncMsg;
    if (bgdl_.popAsyncNotification(asyncMsg)) {
        showToast(I18n::tr("PS Vita Hub", "PS Vita Hub"), asyncMsg);
        syncInstalledFlags();
    }
    const uint32_t instVer = bgdl_.installedCacheVersion();
    if (instVer != lastInstalledCacheVer_) {
        lastInstalledCacheVer_ = instVer;
        syncInstalledFlags();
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
    if (st.synced && st.syncGeneration != lastSyncGen_) {
        lastSyncGen_ = st.syncGeneration;
        bgdl_.refreshInstalledCache();
        refreshRowsFromCatalog();

        // Automatically download all missing covers on boot, on differential updates, or on forced refresh!
        const bool forceNow = pendingForceCoverRefresh_;
        pendingForceCoverRefresh_ = false;
        if (!forceNow) {
            textures_.seedBackgroundCatalogPrefetch(catalogs_.getAllCoverPairs(), false);
        }
        if (st.isManualSync) {
            syncDoneFlashTimer_ = 2.6f;
        }
    }
    if (syncDoneFlashTimer_ > 0.0f) {
        syncDoneFlashTimer_ = std::max(0.0f, syncDoneFlashTimer_ - lastDt_);
    }

    // Track background cover download completion for smooth fade-out notification
    const CoverPrefetchProgress cp = textures_.getBackgroundPrefetchProgress();
    if (cp.active) {
        wasCoverPrefetchActive_ = true;
        coverDoneFlashTimer_ = 0.0f;
    } else if (wasCoverPrefetchActive_) {
        wasCoverPrefetchActive_ = false;
        coverDoneFlashTimer_ = 2.6f;
    }
    if (coverDoneFlashTimer_ > 0.0f) {
        coverDoneFlashTimer_ = std::max(0.0f, coverDoneFlashTimer_ - lastDt_);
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

    // Row 2 (y=42..74): Scaled 22px PS5 Store navigation tabs with crisp 1px rectangular focus outline
    float tabX = kSidePad;
    const float tabY = 42.0f;
    const float tabH = 31.0f;
    for (int i = 0; i < 5; ++i) {
        const bool active = (i == activeTab_);
        const char* lbl = tabLabel(i);
        const FontWeight w = active ? FontWeight::Bold : FontWeight::Medium;
        const float tw = renderer_.measureText(lbl, w, 22.0f);
        const float boxW = tw + 22.0f;

        if (active) {
            renderer_.drawRoundedRect(tabX, tabY, boxW, tabH, 4.0f, Color::hex(0xffffff, 0.09f));
            renderer_.drawRoundedRectOutline(tabX, tabY, boxW, tabH, 4.0f, 1.2f, Color::hex(0xffffff, 0.94f));
        }
        renderer_.drawText(lbl, tabX + 11.0f, tabY + 4.0f, w, 22.0f,
                           active ? Color::hex(0xffffff) : Color::hex(0xffffff, 0.64f));

        topTabRects_[i] = {tabX - 2.0f, tabY - 3.0f, boxW + 4.0f, tabH + 6.0f};
        tabX += boxW + 10.0f;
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
    if (activeDlCount > 0) {
        const float prog = bgdl_.overallActiveProgress();
        const float startA = -1.5707963f;
        const float endA = startA + std::max(0.15f, prog) * 6.2831853f;
        renderer_.drawArc(dlCx, btnCy, 17.0f, 2.2f, startA, endA, Color::hex(0x0070d1), 28);
        renderer_.drawCircle(dlCx + 12.0f, btnCy - 11.0f, 8.5f, Color::hex(0x0070d1), 16);
        renderer_.drawCircleOutline(dlCx + 12.0f, btnCy - 11.0f, 9.0f, 1.4f, Color::hex(0x070a10), 16);
        renderer_.drawText(std::to_string(std::min(99, activeDlCount)), dlCx + 12.0f, btnCy - 17.0f,
                           FontWeight::Bold, 11.0f, Color::hex(0xffffff), 0.5f);
    }

    const float favCx = dlCx - 42.0f;
    topFavRect_ = {favCx - 20.0f, btnCy - 20.0f, 40.0f, 40.0f};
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

    const float popW = 310.0f;
    const float popH = 228.0f;
    const float popX = SCREEN_W - kSidePad - popW;
    const float popY = kTopBarH + 4.0f;

    renderer_.drawRoundedRect(popX, popY, popW, popH, 14.0f, Color::hex(0x0e1525, 0.98f));
    renderer_.drawRoundedRectOutline(popX, popY, popW, popH, 14.0f, 1.3f, Color::hex(0xffffff, 0.22f));

    SelfUpdateStatus ust = updater_.status();
    std::string updLabel = (ust.state == SelfUpdateState::UpdateAvailable)
        ? (std::string(I18n::tr("Actualizar PS Vita Hub -> ", "Update PS Vita Hub -> ")) + ust.latestVersion)
        : (std::string("PS Vita Hub v" APP_VERSION_STR " • ") + I18n::tr("Buscar act.", "Check update"));

    std::string items[5] = {
        std::string(I18n::tr("Música ambiente: ", "Ambient music: ")) +
            (bgm_.isMuted() ? I18n::tr("Desactivada", "Muted") : I18n::tr("Activada", "On")),
        std::string(I18n::tr("Idioma: ", "Language: ")) +
            (I18n::isSpanish() ? "Español (ES)" : "English (EN)"),
        I18n::tr("Sincronizar catálogo y portadas", "Sync catalog & covers"),
        I18n::tr("Auditoría de plugins taiHEN", "taiHEN plugins audit"),
        updLabel
    };

    for (int i = 0; i < 5; ++i) {
        const bool sel = (i == topOptionsIdx_);
        const float oy = popY + 10.0f + i * 42.0f;
        topOptionsItemRects_[i] = {popX + 8.0f, oy, popW - 16.0f, 38.0f};
        if (sel) {
            renderer_.drawRoundedRect(topOptionsItemRects_[i].x, topOptionsItemRects_[i].y,
                                      topOptionsItemRects_[i].w, topOptionsItemRects_[i].h, 9.0f, Color::hex(0xffffff));
        }
        if (i == 0) {
            renderer_.drawSpeakerIcon(popX + 24.0f, oy + 19.0f, 15.0f,
                                      sel ? Color::hex(0x070a10) : Color::hex(0x38bdf8), bgm_.isMuted());
            renderer_.drawTextTruncated(items[i], popX + 40.0f, oy + 11.0f, popW - 52.0f,
                                        sel ? FontWeight::Bold : FontWeight::Medium, 14.0f,
                                        sel ? Color::hex(0x070a10) : Color::hex(0xf1f5f9));
        } else {
            const Color txCol = sel ? Color::hex(0x070a10)
                : ((i == 4 && ust.state == SelfUpdateState::UpdateAvailable) ? Color::hex(0x7dd3fc) : Color::hex(0xf1f5f9));
            renderer_.drawTextTruncated(items[i], popX + 18.0f, oy + 11.0f, popW - 36.0f,
                                        sel ? FontWeight::Bold : FontWeight::Medium, 14.0f, txCol);
        }
    }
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

    drawKeyPill("START", I18n::tr("Sincronizar", "Sync"), &footerSyncRect_);
    drawKeyPill("SELECT", I18n::tr("Opciones", "Options"), &footerOptRect_);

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

void PS5StoreUI::renderGridTabView(float dt) {
    const bool isExplore = (activeTab_ == static_cast<int>(TopTab::Explore));
    const bool isUtilities = (activeTab_ == static_cast<int>(TopTab::Utilities));
    const int cols = 5;
    const float cellW = kTileSize + kTileGap;
    const float cellH = kTileSize + 24.0f;

    if (isExplore) {
        // Unified scrollable flow in Explore:
        // Block 1 (Platforms) -> 24px gap -> Block 2 (Genres) -> 24px gap -> Results Grid.
        // Everything scrolls smoothly together inside strict glScissor below TopBar (ZERO overlaps!).
        const float platHdrY = kTopBarH + 10.0f;     // 88
        const float platCardY = platHdrY + 26.0f;    // 114
        const float platCardH = 58.0f;               // bottom = 172
        const float genreHdrY = platCardY + platCardH + 24.0f; // 196 (24px margin!)
        const float genreCardY = genreHdrY + 26.0f;  // 222
        const float genreCardH = 58.0f;              // bottom = 280
        const float resHdrY = genreCardY + genreCardH + 24.0f; // 304 (24px margin!)
        const float gridTop = resHdrY + 30.0f;       // 334 (30px clearance before covers!)

        if (!touchScrollControl_) {
            const int focusedRow = gridFocusIdx_ / cols;
            float targetScrollY = 0.0f;
            if (exploreFocusZone_ == 2) {
                const float rowTop = gridTop + focusedRow * cellH;
                const float rowBot = rowTop + kTileSize + 14.0f;
                const float minScrollForBottom = std::max(0.0f, rowBot - kContentSafeBottom);
                const float comfyTop = std::max(0.0f, rowTop - (kTopBarH + 24.0f));
                targetScrollY = (focusedRow == 0) ? minScrollForBottom : std::max(minScrollForBottom, comfyTop);
            }
            gridScrollY_ = lerpf(gridScrollY_, targetScrollY, expSmoothAlpha(dt, 14.0f));
        }

        gridChipCount_ = 0;
        const float clipTop = kTopBarH + 2.0f;
        renderer_.pushScissor(0.0f, clipTop, SCREEN_W, SCREEN_H - clipTop - kBottomBarH);

        // --- Block 1: Plataformas (PS Vita, PSP, PS1, Ports) ---
        const float pHdrDrawY = platHdrY - gridScrollY_;
        const float pCardDrawY = platCardY - gridScrollY_;
        if (pCardDrawY + platCardH + 12.0f >= clipTop) {
            renderer_.drawText(I18n::tr("Plataformas", "Platforms"), kSidePad, pHdrDrawY,
                               FontWeight::Bold, 19.0f, Color::hex(0xffffff));
            const float pGap = 14.0f;
            const float pW = (SCREEN_W - kSidePad * 2.0f - pGap * (kPlatformCardCount - 1)) /
                             static_cast<float>(kPlatformCardCount);
            for (int i = 0; i < kPlatformCardCount; ++i) {
                const float cx = kSidePad + i * (pW + pGap);
                const bool selected = (explorePlatformIdx_ == i);
                const bool focused = (exploreFocusZone_ == 0 && explorePlatFocusIdx_ == i);
                platformCardRects_[i] = {cx, pCardDrawY, pW, platCardH};

                if (focused) {
                    renderer_.drawPS5DoubleFocusRing(cx, pCardDrawY, pW, platCardH, 11.0f, renderer_.elapsedTime());
                } else if (selected) {
                    renderer_.drawRoundedRectOutline(cx - 2.0f, pCardDrawY - 2.0f, pW + 4.0f, platCardH + 4.0f,
                                                     13.0f, 2.2f, Color::hex(0x38bdf8));
                }
                renderer_.drawRoundedRectGradientH(cx, pCardDrawY, pW, platCardH, 11.0f,
                                                   Color::hex(kPlatformCards[i].c2),
                                                   Color::hex(kPlatformCards[i].c1));
                renderer_.drawAmbientGlow(cx + pW * 0.84f, pCardDrawY + platCardH * 0.30f, pW * 0.48f,
                                          Color::hex(kPlatformCards[i].accent), 0.45f);
                renderer_.drawGradientRectV(cx, pCardDrawY + platCardH * 0.32f, pW, platCardH * 0.68f,
                                            Color::hex(0x04070e, 0.0f), Color::hex(0x04070e, 0.72f));

                const char* pLbl = I18n::tr(kPlatformCards[i].labelEs, kPlatformCards[i].labelEn);
                renderer_.drawText(pLbl, cx + 14.0f, pCardDrawY + 18.0f,
                                   FontWeight::Bold, 19.0f, Color::hex(0xffffff));
                if (selected) {
                    renderer_.drawCircle(cx + pW - 18.0f, pCardDrawY + platCardH * 0.5f, 9.0f,
                                         Color::hex(0x38bdf8, 0.95f), 16);
                    renderer_.drawCheckIcon(cx + pW - 18.0f, pCardDrawY + platCardH * 0.5f, 10.5f,
                                            Color::hex(0x070a10));
                }
            }
        } else {
            for (int i = 0; i < kPlatformCardCount; ++i) platformCardRects_[i] = {};
        }

        // --- Block 2: Géneros (Acción, Conducción, RPG, Plataformas, Indie, Aventura) ---
        const float gHdrDrawY = genreHdrY - gridScrollY_;
        const float gCardDrawY = genreCardY - gridScrollY_;
        if (gCardDrawY + genreCardH + 12.0f >= clipTop) {
            renderer_.drawText(I18n::tr("Géneros", "Genres"), kSidePad, gHdrDrawY,
                               FontWeight::Bold, 19.0f, Color::hex(0xffffff));
            const float gGap = 12.0f;
            const float gW = (SCREEN_W - kSidePad * 2.0f - gGap * (kGenreCardCount - 1)) /
                             static_cast<float>(kGenreCardCount);
            for (int i = 0; i < kGenreCardCount; ++i) {
                const float cx = kSidePad + i * (gW + gGap);
                const bool selected = (exploreGenreIdx_ == i);
                const bool focused = (exploreFocusZone_ == 1 && exploreGenreFocusIdx_ == i);
                genreCardRects_[i] = {cx, gCardDrawY, gW, genreCardH};

                if (focused) {
                    renderer_.drawPS5DoubleFocusRing(cx, gCardDrawY, gW, genreCardH, 10.0f, renderer_.elapsedTime());
                } else if (selected) {
                    renderer_.drawRoundedRectOutline(cx - 2.0f, gCardDrawY - 2.0f, gW + 4.0f, genreCardH + 4.0f,
                                                     12.0f, 2.2f, Color::hex(0x38bdf8));
                }
                renderer_.drawRoundedRectGradientH(cx, gCardDrawY, gW, genreCardH, 10.0f,
                                                   Color::hex(kGenreCards[i].c2),
                                                   Color::hex(kGenreCards[i].c1));
                renderer_.drawAmbientGlow(cx + gW * 0.80f, gCardDrawY + genreCardH * 0.28f, gW * 0.58f,
                                          Color::hex(kGenreCards[i].accent), 0.42f);
                renderer_.drawGradientRectV(cx, gCardDrawY + genreCardH * 0.30f, gW, genreCardH * 0.70f,
                                            Color::hex(0x04070e, 0.0f), Color::hex(0x04070e, 0.76f));

                const char* gLbl = I18n::tr(kGenreCards[i].labelEs, kGenreCards[i].labelEn);
                renderer_.drawTextTruncated(gLbl, cx + 10.0f, gCardDrawY + 20.0f, gW - 20.0f,
                                            FontWeight::Bold, 15.5f, Color::hex(0xffffff));
                if (selected) {
                    renderer_.drawCircle(cx + gW - 14.0f, gCardDrawY + 14.0f, 7.5f,
                                         Color::hex(0x38bdf8, 0.95f), 14);
                    renderer_.drawCheckIcon(cx + gW - 14.0f, gCardDrawY + 14.0f, 9.0f,
                                            Color::hex(0x070a10));
                }
            }
        } else {
            for (int i = 0; i < kGenreCardCount; ++i) genreCardRects_[i] = {};
        }

        // --- Block 3: Results Header + 5-Column Cover Grid ---
        const float rHdrDrawY = resHdrY - gridScrollY_;
        if (rHdrDrawY + 28.0f >= clipTop && rHdrDrawY <= SCREEN_H - kBottomBarH) {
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
            std::string cntStr = std::to_string(gridItems_.size()) + I18n::tr(" títulos", " titles");
            renderer_.drawText(cntStr, SCREEN_W - kSidePad, rHdrDrawY + 2.0f,
                               FontWeight::Medium, 15.0f, Color::hex(0x94a3b8), 1.0f);
        }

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
                if (exploreFocusZone_ == 2 && static_cast<int>(i) == gridFocusIdx_) {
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

    // --- Ports & Utilities Tabs: Fixed Opaque Top Header + Strict Scissored Grid (28px+ clearance) ---
    const float headerY = kTopBarH + 10.0f; // 88..116
    const float headerBandBottom = 128.0f;  // Strict opaque header barrier
    const float gridTop = 148.0f;           // 32px clearance below title & 20px below scissor line!

    if (!touchScrollControl_) {
        const int focusedRow = gridFocusIdx_ / cols;
        const float rowBottom = gridTop + (focusedRow + 1) * cellH;
        const float minScrollForBottom = std::max(0.0f, rowBottom - kContentSafeBottom);
        const float rowTopTarget = std::max(0.0f, focusedRow * cellH - 8.0f);
        const float targetScrollY = (focusedRow == 0) ? 0.0f : std::max(minScrollForBottom, rowTopTarget);
        gridScrollY_ = lerpf(gridScrollY_, targetScrollY, expSmoothAlpha(dt, 14.0f));
    }

    // 1) Render scissored 5-column cover grid strictly below y=128
    renderer_.pushScissor(0.0f, headerBandBottom, SCREEN_W, SCREEN_H - headerBandBottom - kBottomBarH);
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
        if (static_cast<int>(i) == gridFocusIdx_) {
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
    renderer_.popScissor();

    // 2) Draw fixed opaque #070a10 header band ABOVE grid so covers can NEVER bleed into section title
    renderer_.drawRect(0.0f, kTopBarH, SCREEN_W, headerBandBottom - kTopBarH, Color::hex(0x070a10, 0.98f));
    renderer_.drawGradientRectV(0.0f, headerBandBottom, SCREEN_W, 12.0f,
                                Color::hex(0x070a10, 0.85f), Color::hex(0x070a10, 0.0f));
    renderer_.drawRect(kSidePad, headerBandBottom - 1.0f, SCREEN_W - kSidePad * 2.0f, 1.0f,
                       Color::hex(0xffffff, 0.09f));

    const char* title = isUtilities
        ? I18n::tr("Utilidades y Plugins (ur0:tai/)", "Utilities & Plugins (ur0:tai/)")
        : I18n::tr("Ports y Homebrew", "Ports & Homebrew");
    renderer_.drawText(title, kSidePad, headerY, FontWeight::Bold, 24.0f, Color::hex(0xffffff));

    gridChipCount_ = 3;
    const char* chipLabels[3] = {};
    int activeChip = 0;
    if (activeTab_ == static_cast<int>(TopTab::Ports)) {
        chipLabels[0] = I18n::tr("Todos", "All");
        chipLabels[1] = "Ports";
        chipLabels[2] = "Homebrew";
        activeChip = portsSubFilter_;
    } else {
        chipLabels[0] = I18n::tr("Todos", "All");
        chipLabels[1] = I18n::tr("Utilidades", "Utilities");
        chipLabels[2] = "Plugins";
        activeChip = utilitiesSubFilter_;
    }

    float totalChipsW = 0.0f;
    float chipWidths[3] = {};
    for (int i = 0; i < gridChipCount_; ++i) {
        chipWidths[i] = renderer_.measureText(chipLabels[i], FontWeight::Medium, 13.5f) + 24.0f;
        totalChipsW += chipWidths[i] + 8.0f;
    }
    float chipX = SCREEN_W - kSidePad - totalChipsW + 8.0f;
    for (int i = 0; i < gridChipCount_; ++i) {
        const bool act = (i == activeChip);
        renderer_.drawRoundedRect(chipX, headerY, chipWidths[i], 28.0f, 14.0f,
                                  act ? Color::hex(0xffffff) : Color::hex(0xffffff, 0.11f));
        renderer_.drawText(chipLabels[i], chipX + chipWidths[i] * 0.5f, headerY + 6.5f,
                           act ? FontWeight::Bold : FontWeight::Medium, 13.5f,
                           act ? Color::hex(0x070a10) : Color::hex(0xe2e8f0), 0.5f);
        gridChipRects_[i] = {chipX, headerY - 2.0f, chipWidths[i], 32.0f};
        chipX += chipWidths[i] + 8.0f;
    }
}

void PS5StoreUI::renderGameHubView(float dt) {
    (void)dt;
    if (hubAnim_ <= 0.01f) return;

    const float alpha = hubAnim_;
    Color c1, c2, c3;
    PS5Renderer::computeDeterministicPalette(hubEntry_.id, c1, c2, c3);
    GLuint coverTex = textures_.requestTexture(hubEntry_.coverCacheKey(), hubEntry_.coverUrl, true, &c1, &c2);

    renderer_.drawRect(0.0f, 0.0f, SCREEN_W, SCREEN_H, Color::hex(0x070a10, alpha));

    // Dynamic PS5 Ken Burns Gallery Backdrop (0.8s smooth crossfade every 4s + slow zoom/pan)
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
            ? clampf(1.0f - (hubCrossfadeTimer_ / kHubCrossfadeDuration), 0.0f, 1.0f)
            : 1.0f;
        const float curProg = (hubGalleryUrls_.size() > 1)
            ? clampf(hubSlideTimer_ / kHubSlideDuration, 0.0f, 1.0f)
            : kbFallback;
        const int curDir = (hubSlideIdx_ % 2 == 0) ? 1 : -1;

        if (prevSlideTex != 0 && fadeT < 0.999f) {
            const int prevDir = (hubPrevSlideIdx_ % 2 == 0) ? 1 : -1;
            renderer_.drawKenBurnsBackdrop(prevSlideTex, 0.0f, 0.0f, SCREEN_W, SCREEN_H,
                                           1.0f, prevDir, alpha * 0.92f * (1.0f - fadeT));
        } else if (fadeT < 0.999f) {
            renderer_.drawBlurredCoverBackdrop(coverTex, 0.0f, 0.0f, SCREEN_W, SCREEN_H,
                                               c1, c2, alpha * (1.0f - fadeT), kbFallback);
        }
        renderer_.drawKenBurnsBackdrop(curSlideTex, 0.0f, 0.0f, SCREEN_W, SCREEN_H,
                                       curProg, curDir, alpha * 0.92f * fadeT);
    } else {
        // Cover-only titles still get smooth continuous Ken Burns zoom/pan motion
        renderer_.drawBlurredCoverBackdrop(coverTex, 0.0f, 0.0f, SCREEN_W, SCREEN_H,
                                           c1, c2, alpha, kbFallback);
    }
    renderer_.drawHubScrim();

    if (coverTex != 0) {
        const float cSize = 158.0f;
        const float cx = SCREEN_W - kSidePad - cSize;
        const float cy = 74.0f;
        renderer_.drawRoundedRect(cx - 3.0f, cy - 3.0f, cSize + 6.0f, cSize + 6.0f, 13.0f,
                                  Color::hex(0xffffff, 0.16f * alpha));
        renderer_.drawRoundedImage(coverTex, cx, cy, cSize, cSize, 10.0f, {1, 1, 1, alpha});
    }

    // Top Game Hub bar
    const char* backLbl = I18n::tr("Volver a PS Vita Hub", "Back to PS Vita Hub");
    const float backW = renderer_.measureText(backLbl, FontWeight::Medium, 15.0f) + 58.0f;
    hubBackRect_ = {kSidePad, 12.0f, backW, 40.0f};
    renderer_.drawRoundedRect(hubBackRect_.x, hubBackRect_.y, hubBackRect_.w, hubBackRect_.h,
                              20.0f, Color::hex(0xffffff, 0.14f * alpha));
    renderer_.drawPsButtonGlyph(kSidePad + 22.0f, 32.0f, 19.0f, PsButton::Circle, Color::hex(0xffffff, alpha));
    renderer_.drawText(backLbl, kSidePad + 40.0f, 24.0f, FontWeight::Medium, 15.0f, Color::hex(0xffffff, alpha));

    const std::string idPill = !hubEntry_.titleId.empty() ? hubEntry_.titleId : hubEntry_.pluginFilename;
    if (!idPill.empty()) {
        const float tidW = renderer_.measureText(idPill, FontWeight::Medium, 14.0f) + 26.0f;
        renderer_.drawRoundedRect(SCREEN_W - 84.0f - tidW, 16.0f, tidW, 32.0f, 16.0f,
                                  Color::hex(0x000000, 0.58f * alpha));
        renderer_.drawRoundedRectOutline(SCREEN_W - 84.0f - tidW, 16.0f, tidW, 32.0f, 16.0f, 1.0f,
                                         Color::hex(0xffffff, 0.18f * alpha));
        renderer_.drawText(idPill, SCREEN_W - 84.0f - tidW * 0.5f, 24.0f,
                           FontWeight::Medium, 14.0f, Color::hex(0xe2e8f0, alpha), 0.5f);
    }

    const float dlCx = SCREEN_W - 46.0f;
    hubDownloadsRect_ = {dlCx - 24.0f, 8.0f, 48.0f, 48.0f};
    renderer_.drawCircle(dlCx, 32.0f, 19.0f, Color::hex(0xffffff, 0.14f * alpha), 24);
    renderer_.drawDownloadIcon(dlCx, 32.0f, 18.0f, Color::hex(0xffffff, alpha));

    // Main content block (shifted slightly up so action row + progress bar + spec cards breathe cleanly)
    const float yBase = 88.0f + (1.0f - alpha) * 18.0f;
    const std::string ptag = hubEntry_.platformTag();
    const float tagW = renderer_.measureText(ptag, FontWeight::Bold, 12.5f) + 18.0f;
    renderer_.drawRoundedRect(kSidePad, yBase, tagW, 24.0f, 6.0f, Color::hex(0xffffff, alpha));
    renderer_.drawText(ptag, kSidePad + 9.0f, yBase + 5.0f, FontWeight::Bold, 12.5f, Color::hex(0x070a10, alpha));

    float pubX = kSidePad + tagW + 12.0f;
    if (hubEntry_.hasUpdate) {
        std::string upBadge = std::string(I18n::tr("Actualización: v", "Update: v")) +
                              hubEntry_.installedVersion + " -> v" + hubEntry_.version;
        const float uw = renderer_.measureText(upBadge, FontWeight::Bold, 12.0f) + 18.0f;
        renderer_.drawRoundedRect(pubX, yBase, uw, 24.0f, 12.0f, Color::hex(0x0070d1, 0.92f * alpha));
        renderer_.drawRoundedRectOutline(pubX, yBase, uw, 24.0f, 12.0f, 1.0f, Color::hex(0x7dd3fc, 0.85f * alpha));
        renderer_.drawText(upBadge, pubX + 9.0f, yBase + 5.0f, FontWeight::Bold, 12.0f, Color::hex(0xffffff, alpha));
        pubX += uw + 12.0f;
    }
    renderer_.drawTextTruncated(hubEntry_.publisher, pubX, yBase + 2.0f, 460.0f,
                                FontWeight::Medium, 17.5f, Color::hex(0xe2e8f0, alpha));

    renderer_.drawTextTruncated(hubEntry_.title, kSidePad, yBase + 30.0f, 680.0f,
                                FontWeight::Bold, 40.0f, Color::hex(0xffffff, alpha));

    renderer_.drawTextWrapped(hubEntry_.description, kSidePad, yBase + 80.0f, 650.0f, 2,
                              FontWeight::Regular, 17.0f, Color::hex(0xcbd5e1, 0.95f * alpha), 1.24f);

    const bool isVpkOnlyPort = (hubEntry_.platform == PlatformKind::Port || hubEntry_.platform == PlatformKind::Homebrew) &&
                               hubEntry_.dataFilesUrl.empty();
    const bool isPlugin = (hubEntry_.platform == PlatformKind::Plugin);
    if (isVpkOnlyPort || isPlugin) {
        const char* note = isPlugin
            ? I18n::tr("Instalación directa en ur0:tai/ y registro seguro en config.txt (.bak)",
                       "Direct install to ur0:tai/ with safe config.txt backup (.bak)")
            : I18n::tr("Solo ejecutable VPK — Requiere archivos de datos propios",
                       "VPK executable only — Requires your own game data files");
        const float nw = renderer_.measureText(note, FontWeight::Medium, 12.5f) + 22.0f;
        const Color bgCol = isPlugin ? Color::hex(0x0070d1, 0.22f * alpha) : Color::hex(0xf59e0b, 0.18f * alpha);
        const Color brCol = isPlugin ? Color::hex(0x38bdf8, 0.45f * alpha) : Color::hex(0xfbbf24, 0.42f * alpha);
        const Color txCol = isPlugin ? Color::hex(0xbae6fd, alpha) : Color::hex(0xfde68a, alpha);
        renderer_.drawRoundedRect(kSidePad, yBase + 118.0f, nw, 22.0f, 11.0f, bgCol);
        renderer_.drawRoundedRectOutline(kSidePad, yBase + 118.0f, nw, 22.0f, 11.0f, 1.0f, brCol);
        renderer_.drawText(note, kSidePad + 11.0f, yBase + 122.0f, FontWeight::Medium, 12.5f, txCol);
    }

    // PS5 Action Row
    const float actY = (isVpkOnlyPort || isPlugin) ? (yBase + 148.0f) : (yBase + 134.0f);
    DownloadTaskInfo dlInfo;
    const bool hasTask = bgdl_.findTaskForGame(hubEntry_.id, dlInfo);
    const bool isDownloading = hasTask && dlInfo.state != TaskState::Completed && dlInfo.state != TaskState::Failed;
    const bool installed = hubEntry_.isInstalled;
    const bool isConfirming = (ctaAnimInHub_ && ctaConfirmTimer_ > 0.0f && ctaAnimGameId_ == hubEntry_.id);

    std::string ctaText = I18n::tr("Descargar", "Download");
    if (isConfirming) {
        ctaText = isPlugin ? I18n::tr("Instalando ✓", "Installing ✓") : I18n::tr("En cola ✓", "Queued ✓");
    } else if (isDownloading) {
        ctaText = (dlInfo.state == TaskState::Queued)
            ? I18n::tr("En cola ✓", "Queued ✓")
            : I18n::tr("Descargando...", "Downloading...");
    } else if (hubEntry_.hasUpdate) {
        ctaText = std::string(I18n::tr("Actualizar a v", "Update to v")) + hubEntry_.version;
    } else if (isPlugin) {
        ctaText = installed ? I18n::tr("Reinstalar Plugin", "Reinstall Plugin")
                            : I18n::tr("Instalar Plugin", "Install Plugin");
    } else if (installed || (hasTask && dlInfo.state == TaskState::Completed)) {
        ctaText = I18n::tr("Reinstalar", "Reinstall");
    }

    const float baseCtaW = std::max(198.0f, renderer_.measureText(ctaText, FontWeight::Bold, 20.0f) + 56.0f);
    hubCtaRect_ = {kSidePad, actY, baseCtaW, 48.0f};
    const float cScale = (ctaAnimInHub_ && ctaAnimGameId_ == hubEntry_.id)
                             ? computeCtaPulseScale(ctaAnimTimer_) : 1.0f;
    const float drawCtaW = baseCtaW * cScale;
    const float drawCtaH = 48.0f * cScale;
    const float drawCtaX = kSidePad - (drawCtaW - baseCtaW) * 0.5f;
    const float drawCtaY = actY - (drawCtaH - 48.0f) * 0.5f;

    if (hubButtonFocus_ == 0 && !hubMenuOpen_ && !uninstallModalOpen_) {
        renderer_.drawPS5PillFocusRing(drawCtaX, drawCtaY, drawCtaW, drawCtaH, renderer_.elapsedTime());
    }
    if (ctaAnimInHub_ && ctaAnimGameId_ == hubEntry_.id && ctaAnimTimer_ >= 0.0f && ctaAnimTimer_ < 0.26f) {
        const float t = ctaAnimTimer_ / 0.26f;
        const float grow = t * 22.0f;
        const float rAlpha = (1.0f - t) * 0.90f * alpha;
        Color ripCol = {lerpf(0.0f, 1.0f, t), lerpf(0.44f, 1.0f, t), lerpf(0.82f, 1.0f, t), rAlpha};
        renderer_.drawRoundedRectOutline(drawCtaX - grow, drawCtaY - grow * 0.5f,
                                         drawCtaW + grow * 2.0f, drawCtaH + grow,
                                         24.0f + grow * 0.5f, 3.0f * (1.0f - t * 0.55f), ripCol);
    }

    if (isConfirming || hubEntry_.hasUpdate) {
        renderer_.drawRoundedRectGradientH(drawCtaX, drawCtaY, drawCtaW, drawCtaH, drawCtaH * 0.5f,
                                           Color::hex(0x0070d1, alpha), Color::hex(0x38bdf8, alpha));
        renderer_.drawText(ctaText, drawCtaX + drawCtaW * 0.5f, drawCtaY + (drawCtaH - 20.0f) * 0.5f,
                           FontWeight::Bold, 20.0f, Color::hex(0xffffff, alpha), 0.5f);
    } else {
        renderer_.drawRoundedRect(drawCtaX, drawCtaY, drawCtaW, drawCtaH, drawCtaH * 0.5f, Color::hex(0xffffff, alpha));
        renderer_.drawText(ctaText, drawCtaX + drawCtaW * 0.5f, drawCtaY + (drawCtaH - 20.0f) * 0.5f,
                           FontWeight::Bold, 20.0f, Color::hex(0x070a10, alpha), 0.5f);
    }

    // "•••" button
    const float moreX = kSidePad + baseCtaW + 18.0f;
    const float moreCx = moreX + 23.0f;
    const float btnCy = actY + 23.0f;
    hubMoreRect_ = {moreCx - 27.0f, btnCy - 27.0f, 54.0f, 54.0f};
    if (hubButtonFocus_ == 1 && !hubMenuOpen_ && !uninstallModalOpen_) {
        renderer_.drawPS5FocusRing(moreX, actY, 46.0f, 46.0f, 23.0f, renderer_.elapsedTime());
    }
    renderer_.drawCircle(moreCx, btnCy, 23.0f,
                         (hubButtonFocus_ == 1 || hubMenuOpen_) ? Color::hex(0xffffff, alpha) : Color::hex(0xffffff, 0.16f * alpha), 28);
    renderer_.drawMoreDotsIcon(moreCx, btnCy, 21.0f,
                               (hubButtonFocus_ == 1 || hubMenuOpen_) ? Color::hex(0x070a10, alpha) : Color::hex(0xffffff, alpha));

    // Favorite button
    const float favX = moreX + 64.0f;
    const float favCx = favX + 23.0f;
    hubFavRect_ = {favCx - 26.0f, btnCy - 26.0f, 52.0f, 52.0f};
    const bool isFav = catalogs_.isFavorite(hubEntry_.id);
    if (hubButtonFocus_ == 2 && !hubMenuOpen_ && !uninstallModalOpen_) {
        renderer_.drawPS5FocusRing(favX, actY, 46.0f, 46.0f, 23.0f, renderer_.elapsedTime());
    }
    renderer_.drawCircle(favCx, btnCy, 23.0f,
                         (hubButtonFocus_ == 2) ? Color::hex(0xffffff, alpha) : Color::hex(0xffffff, 0.16f * alpha), 28);
    renderer_.drawHeartIcon(favCx, btnCy, 20.0f,
                            isFav ? Color::hex(0xef4444, alpha)
                                  : ((hubButtonFocus_ == 2) ? Color::hex(0x070a10, alpha) : Color::hex(0xffffff, alpha)),
                            isFav);

    // 4th Action Button: Cancel or Uninstall
    hubCancelRect_ = {};
    hubUninstallRect_ = {};
    hubProgRect_ = {};
    if (isDownloading) {
        const float cancelX = favX + 64.0f;
        const float cancelW = 136.0f;
        hubCancelRect_ = {cancelX, actY, cancelW, 46.0f};
        if (hubButtonFocus_ == 3 && !hubMenuOpen_ && !uninstallModalOpen_) {
            renderer_.drawPS5PillFocusRing(cancelX, actY, cancelW, 46.0f, renderer_.elapsedTime());
        }
        renderer_.drawRoundedRect(cancelX, actY, cancelW, 46.0f, 23.0f,
                                  (hubButtonFocus_ == 3) ? Color::hex(0xef4444, alpha) : Color::hex(0xef4444, 0.30f * alpha));
        renderer_.drawRoundedRectOutline(cancelX, actY, cancelW, 46.0f, 23.0f, 1.4f, Color::hex(0xf87171, 0.75f * alpha));
        renderer_.drawText(I18n::tr("✕ Cancelar", "✕ Cancel"), cancelX + cancelW * 0.5f, actY + 13.5f,
                           FontWeight::Bold, 16.5f, Color::hex(0xffffff, alpha), 0.5f);

        // Generous 34px vertical gap below the 48px action buttons (actY + 48 + 34 = actY + 82) -> zero overlap!
        const float progY = actY + 82.0f;
        const float progW = SCREEN_W - kSidePad * 2.0f;
        hubProgRect_ = {kSidePad, progY, progW, 56.0f};
        renderer_.drawRoundedRect(kSidePad, progY, progW, 56.0f, 12.0f, Color::hex(0xffffff, 0.09f * alpha));
        renderer_.drawRoundedRectOutline(kSidePad, progY, progW, 56.0f, 12.0f, 1.0f, Color::hex(0xffffff, 0.16f * alpha));
        renderer_.drawTextTruncated(dlInfo.statusText, kSidePad + 16.0f, progY + 10.0f, progW - 100.0f,
                                    FontWeight::Medium, 15.0f, Color::hex(0xffffff, alpha));
        renderer_.drawText(std::to_string(dlInfo.progressPct) + "%", kSidePad + progW - 16.0f, progY + 10.0f,
                           FontWeight::Bold, 15.5f, Color::hex(0x7dd3fc, alpha), 1.0f);
        renderer_.drawRoundedRect(kSidePad + 16.0f, progY + 36.0f, progW - 32.0f, 8.0f, 4.0f, Color::hex(0xffffff, 0.16f));
        const float fillW = (progW - 32.0f) * (static_cast<float>(dlInfo.progressPct) / 100.0f);
        if (fillW > 2.0f) {
            renderer_.drawRoundedRectGradientH(kSidePad + 16.0f, progY + 36.0f, fillW, 8.0f, 4.0f,
                                               Color::hex(0x0070d1), Color::hex(0xffffff));
        }
    } else if (installed && !isPlugin) {
        const float unX = favX + 64.0f;
        const float unW = 148.0f;
        hubUninstallRect_ = {unX, actY, unW, 46.0f};
        if (hubButtonFocus_ == 3 && !hubMenuOpen_ && !uninstallModalOpen_) {
            renderer_.drawPS5PillFocusRing(unX, actY, unW, 46.0f, renderer_.elapsedTime());
        }
        renderer_.drawRoundedRect(unX, actY, unW, 46.0f, 23.0f,
                                  (hubButtonFocus_ == 3) ? Color::hex(0xdc2626, alpha) : Color::hex(0xef4444, 0.24f * alpha));
        renderer_.drawRoundedRectOutline(unX, actY, unW, 46.0f, 23.0f, 1.4f, Color::hex(0xf87171, 0.72f * alpha));
        renderer_.drawText(I18n::tr("Desinstalar", "Uninstall"), unX + unW * 0.5f, actY + 13.5f,
                           FontWeight::Bold, 16.5f, Color::hex(0xffffff, alpha), 0.5f);
    }

    // Discreet PS5 gallery slide indicator dots + L1/R1 hint when multiple screenshots exist
    if (hubGalleryUrls_.size() > 1) {
        const int n = static_cast<int>(hubGalleryUrls_.size());
        float totalW = 0.0f;
        for (int i = 0; i < n; ++i) totalW += (i == hubSlideIdx_ ? 22.0f : 7.0f) + 6.0f;
        const float indY = 406.0f;
        float ix = SCREEN_W - kSidePad - totalW;
        renderer_.drawText("L1 / R1", ix - 58.0f, indY - 3.0f, FontWeight::Bold, 12.0f, Color::hex(0xcbd5e1, 0.78f * alpha));
        for (int i = 0; i < n; ++i) {
            const bool act = (i == hubSlideIdx_);
            const float dw = act ? 22.0f : 7.0f;
            renderer_.drawRoundedRect(ix, indY, dw, 7.0f, 3.5f,
                                      act ? Color::hex(0xffffff, 0.95f * alpha) : Color::hex(0xffffff, 0.34f * alpha));
            ix += dw + 6.0f;
        }
    }

    // Bottom Row: 4 Spec Cards (spaciously separated below download progress bar)
    const float cardY = 428.0f;
    const float cardH = 98.0f;
    const float cardGap = 12.0f;
    const float cardW = (SCREEN_W - kSidePad * 2.0f - cardGap * 3.0f) / 4.0f;

    struct SpecCard {
        const char* eyebrow;
        std::string mainVal;
        std::string subVal;
        Color subColor;
    };
    const std::string dataStatus = isPlugin
        ? ("taiHEN " + (hubEntry_.pluginSection.empty() ? std::string("*KERNEL") : hubEntry_.pluginSection))
        : (hubEntry_.dataFilesUrl.empty()
               ? I18n::tr("Sin Data Files", "No Data Files")
               : ("Data: " + CatalogManager::formatBytes(hubEntry_.dataFilesSizeBytes)));

    const std::string verSub = !hubEntry_.installedVersion.empty()
        ? (std::string(I18n::tr("Instalada: v", "Installed: v")) + hubEntry_.installedVersion)
        : (hubEntry_.versionDate.empty() ? "PSVitaAlive" : hubEntry_.versionDate);

    SpecCard cards[4] = {
        {I18n::tr("VERSIÓN", "VERSION"), "v" + hubEntry_.version, verSub,
         hubEntry_.hasUpdate ? Color::hex(0x38bdf8, alpha) : Color::hex(0x6ee7b7, alpha)},
        {I18n::tr("TAMAÑO Y RUTA", "SIZE & PATH"), hubEntry_.sizeLabel, hubEntry_.installPathLabel(),
         Color::hex(0xcbd5e1, alpha)},
        {I18n::tr("FORMATO / DATA", "FORMAT / DATA"), hubEntry_.formatLabel(), dataStatus,
         Color::hex(0x7dd3fc, alpha)},
        {I18n::tr("ID / REQUISITOS", "ID / REQS"), idPill.empty() ? hubEntry_.id : idPill,
         hubEntry_.requirements, Color::hex(0x94a3b8, alpha)}
    };

    for (int i = 0; i < 4; ++i) {
        const float cx = kSidePad + i * (cardW + cardGap);
        renderer_.drawRoundedRect(cx, cardY, cardW, cardH, 12.0f, Color::hex(0xffffff, 0.08f * alpha));
        renderer_.drawRoundedRectOutline(cx, cardY, cardW, cardH, 12.0f, 1.0f, Color::hex(0xffffff, 0.13f * alpha));
        renderer_.drawText(cards[i].eyebrow, cx + 14.0f, cardY + 12.0f, FontWeight::Bold, 11.5f, Color::hex(0x94a3b8, alpha));
        renderer_.drawTextTruncated(cards[i].mainVal, cx + 14.0f, cardY + 34.0f, cardW - 28.0f,
                                    FontWeight::Bold, 16.5f, Color::hex(0xffffff, alpha));
        renderer_.drawTextTruncated(cards[i].subVal, cx + 14.0f, cardY + 64.0f, cardW - 28.0f,
                                    FontWeight::Regular, 13.0f, cards[i].subColor);
    }

    // Contextual PS5 Popover Menu for "•••"
    if (hubMenuOpen_) {
        const float popW = 330.0f;
        const float popH = 148.0f;
        const float popX = std::min(moreX, SCREEN_W - kSidePad - popW);
        const float popY = actY - popH - 12.0f;
        renderer_.drawRoundedRect(popX, popY, popW, popH, 14.0f, Color::hex(0x111827, 0.98f));
        renderer_.drawRoundedRectOutline(popX, popY, popW, popH, 14.0f, 1.4f, Color::hex(0xffffff, 0.22f));

        const char* kOpts[3] = {
            I18n::tr("Descargar Juego + Data Files", "Download Game + Data Files"),
            I18n::tr("Solo VPK / PKG base", "Base VPK / PKG only"),
            I18n::tr("Regenerar licencia zRIF (work.bin)", "Regenerate zRIF license (work.bin)")
        };
        for (int i = 0; i < 3; ++i) {
            const bool sel = (i == hubMenuIdx_);
            const float oy = popY + 10.0f + i * 44.0f;
            hubMenuRects_[i] = {popX + 8.0f, oy, popW - 16.0f, 40.0f};
            if (sel) {
                renderer_.drawRoundedRect(hubMenuRects_[i].x, hubMenuRects_[i].y,
                                          hubMenuRects_[i].w, hubMenuRects_[i].h, 10.0f, Color::hex(0xffffff));
            }
            renderer_.drawTextTruncated(kOpts[i], popX + 20.0f, oy + 11.0f, popW - 40.0f,
                                        sel ? FontWeight::Bold : FontWeight::Medium, 15.0f,
                                        sel ? Color::hex(0x070a10) : Color::hex(0xf1f5f9));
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
        ? (std::to_string(searchResults_.size()) + I18n::tr(" títulos • △ Teclado • ✕ Abrir", " titles • △ Keyboard • ✕ Open"))
        : (std::to_string(searchResults_.size()) + I18n::tr(" resultados para \"", " results for \"") + searchQuery_ + "\"");
    renderer_.drawText(stLine, kSidePad, 78.0f, FontWeight::Regular, 14.0f, Color::hex(0x94a3b8));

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
        if (static_cast<int>(i) == searchFocusIdx_) { drawFocused = static_cast<int>(i); continue; }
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
        renderer_.drawText(I18n::tr("Aún no tienes favoritos guardados", "No saved favorites yet"),
                           SCREEN_W * 0.5f, 240.0f, FontWeight::Medium, 18.0f, Color::hex(0x94a3b8), 0.5f);
        renderer_.drawText(I18n::tr("Pulsa el corazón dentro de cualquier juego para añadirlo aquí",
                                    "Tap the heart icon inside any title to save it here"),
                           SCREEN_W * 0.5f, 272.0f, FontWeight::Regular, 14.0f, Color::hex(0x64748b), 0.5f);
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

    const auto tasks = bgdl_.getTasksSnapshot();
    renderer_.pushScissor(panelX, 72.0f, kDrawerW, SCREEN_H - 130.0f);

    if (tasks.empty()) {
        renderer_.drawText(I18n::tr("Sin descargas activas", "No active downloads"),
                           panelX + kDrawerW * 0.5f, 224.0f, FontWeight::Medium, 16.0f, Color::hex(0x94a3b8), 0.5f);
        renderer_.drawText(I18n::tr("Las descargas en curso aparecerán aquí", "Active downloads will appear here"),
                           panelX + kDrawerW * 0.5f, 252.0f, FontWeight::Regular, 13.5f, Color::hex(0x64748b), 0.5f);
    } else {
        float iy = 80.0f - drawerScrollY_;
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
    SelfUpdateStatus ust = updater_.status();
    const bool showAppUpd = (ust.state == SelfUpdateState::Downloading ||
                             ust.state == SelfUpdateState::Installing ||
                             ust.state == SelfUpdateState::Installed);

    CatalogStatus st = catalogs_.status();
    const bool showCatActive = st.loading && st.isManualSync;
    const bool showCatDone = (!st.loading && syncDoneFlashTimer_ > 0.0f);

    const CoverPrefetchProgress cp = textures_.getBackgroundPrefetchProgress();
    const bool showCovActive = cp.active && cp.total > 0;
    const bool showCovDone = (!cp.active && coverDoneFlashTimer_ > 0.0f);

    if (!showAppUpd && !showCatActive && !showCatDone && !showCovActive && !showCovDone) return;

    const bool showCat = !showAppUpd && (showCatActive || showCatDone);
    const bool showDone = showAppUpd ? (ust.state == SelfUpdateState::Installed)
                                     : (showCat ? showCatDone : showCovDone);
    const float alpha = showAppUpd ? 1.0f
        : (showCat ? (showCatActive ? 1.0f : std::min(1.0f, syncDoneFlashTimer_ * 1.8f))
                   : (showCovActive ? 0.96f : std::min(1.0f, coverDoneFlashTimer_ * 1.8f)));

    const float w = 342.0f;
    const float h = 68.0f;
    const float x = SCREEN_W - kSidePad - w;
    const float y = kTopBarH + 8.0f;

    renderer_.drawRoundedRect(x, y, w, h, 14.0f, Color::hex(0x0e1628, 0.95f * alpha));
    renderer_.drawRoundedRectOutline(x, y, w, h, 14.0f, 1.3f,
                                     showDone ? Color::hex(0x34d399, 0.60f * alpha)
                                              : Color::hex(0x38bdf8, 0.52f * alpha));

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
        pct = showCovDone ? 100 : std::max(0, std::min(99, cp.percent));
        if (showCovDone) {
            heading = I18n::tr("Portadas actualizadas ✓", "Covers cached ✓");
            subLine = I18n::tr("Caché persistente lista en ux0:", "Persistent cache ready on ux0:");
        } else {
            heading = std::string(I18n::tr("Descargando portadas: ", "Downloading covers: ")) +
                      std::to_string(cp.completed) + " / " + std::to_string(cp.total);
            subLine = cp.forceMode
                ? I18n::tr("Actualización completa en segundo plano", "Full background refresh")
                : I18n::tr("Guardando en ux0:data/PSVitaHub/cache/", "Saving to ux0:data/PSVitaHub/cache/");
        }
    }

    renderer_.drawTextTruncated(heading, x + 16.0f, y + 11.0f, w - 76.0f,
                                FontWeight::Bold, 14.0f, Color::hex(0xffffff, alpha));
    renderer_.drawText(std::to_string(pct) + "%", x + w - 16.0f, y + 11.0f,
                       FontWeight::Bold, 14.5f,
                       showDone ? Color::hex(0x6ee7b7, alpha) : Color::hex(0x7dd3fc, alpha), 1.0f);

    renderer_.drawTextTruncated(subLine, x + 16.0f, y + 31.0f, w - 32.0f,
                                FontWeight::Regular, 12.0f, Color::hex(0x94a3b8, alpha));

    const float barW = w - 32.0f;
    renderer_.drawRoundedRect(x + 16.0f, y + 51.0f, barW, 6.0f, 3.0f, Color::hex(0xffffff, 0.14f * alpha));
    const float fillW = barW * (static_cast<float>(pct) / 100.0f);
    if (fillW > 2.0f) {
        renderer_.drawRoundedRectGradientH(x + 16.0f, y + 51.0f, fillW, 6.0f, 3.0f,
                                           showDone ? Color::hex(0x10b981, alpha) : Color::hex(0x0070d1, alpha),
                                           showDone ? Color::hex(0x6ee7b7, alpha) : Color::hex(0xffffff, alpha));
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
                             textures_.getBackgroundPrefetchProgress().active ||
                             (coverDoneFlashTimer_ > 0.0f);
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

    renderFavoritesOverlay();
    renderSearchOverlay();
    renderDownloadsDrawer(lastDt_);
    renderUninstallConfirmModal();
    renderSyncMenuModal();
    renderPluginSetupModal();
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
