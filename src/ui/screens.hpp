#pragma once

#include "input/touch_controller.hpp"
#include "net/catalog_manager.hpp"
#include "net/texture_cache.hpp"
#include "system/audio_bgm.hpp"
#include "system/bgdl_manager.hpp"
#include "system/plugin_installer.hpp"
#include "system/self_updater.hpp"
#include "ui/ps5_renderer.hpp"

#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <cstdint>
#include <string>
#include <vector>

namespace ps5 {

struct UiRect {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;

    bool contains(float px, float py) const {
        return w > 0.0f && h > 0.0f && px >= x && px <= (x + w) && py >= y && py <= (y + h);
    }
};

struct InputState {
    uint32_t buttons = 0;
    uint32_t prevButtons = 0;
    uint32_t pressed = 0;
    bool navUp = false;
    bool navDown = false;
    bool navLeft = false;
    bool navRight = false;

    bool touchTapped = false;
    float touchX = 0.0f;
    float touchY = 0.0f;
};

class PS5StoreUI {
public:
    PS5StoreUI(PS5Renderer& renderer,
               CatalogManager& catalogs,
               TextureCache& textures,
               BgdlManager& bgdl,
               AudioBgm& bgm,
               SelfUpdater& updater);

    void init();
    void update(float dt, const InputState& input);
    void render();

    bool isImeDialogActive() const { return imeActive_; }

private:
    enum class TopTab : int {
        Latest = 0,
        Collections = 1,
        Ports = 2,
        Utilities = 3,
        Explore = 4
    };

    static constexpr int kHomeRowCount = 6;
    static constexpr int kPlatformCardCount = 4;
    static constexpr int kGenreCardCount = 6;

    void refreshRowsFromCatalog();
    void rebuildGridForActiveTab();
    void syncInstalledFlags();
    void triggerDownloadCtaAnimation(const std::string& gameId, bool inHub);
    void prefetchNearbyCovers();
    void updateSystemInfo(float dt);
    void updateImeDialog();
    void openNativeImeKeyboard();

    void handleInput(const InputState& input);
    void handleTouchGestures(float dt);
    void handleTouchTap(float tx, float ty);
    void handleBackAction();
    void selectTopTab(int idx);
    void openSyncMenu();
    void applySyncMenuOption(int idx);
    void triggerManualSync(bool forceCovers = false);

    int findHomeRowAtY(float screenY) const;
    float computeHomeRowMaxScrollX(int row) const;

    void openGameHub(const CatalogEntry& entry);
    void closeGameHub();
    void advanceHubSlide(int delta);
    void openContextMenu();
    void applyContextMenuOption(int idx);
    void applyTopOptionsMenuItem(int idx);
    void openSearchOverlay(bool launchKeyboard);
    void closeSearchOverlay();
    void toggleFavoritesOverlay(int forceState = -1);
    void toggleDownloadsDrawer(int forceState = -1);
    void showToast(const std::string& title, const std::string& body);

    const CatalogEntry* getFocusedBrowseEntry() const;
    const std::vector<CatalogEntry>& getRowVector(int rowIdx) const;

    // Rendering sub-stages
    void renderTopBar();
    void renderTopOptionsPopover();
    void renderFooterBar();
    void renderHomeBrowseView(float dt);
    void renderGridTabView(float dt);
    void renderGameHubView(float dt);
    void renderSearchOverlay();
    void renderFavoritesOverlay();
    void renderDownloadsDrawer(float dt);
    void renderUninstallConfirmModal();
    void renderSyncMenuModal();
    void renderPluginSetupModal();
    void renderSyncNotification();
    void renderToast();

    void renderCoverCard(const CatalogEntry& entry, float x, float y, float w, float h,
                         bool focused, float focusScale, bool overlayMeta, bool useBackdrop = false);

    PS5Renderer& renderer_;
    CatalogManager& catalogs_;
    TextureCache& textures_;
    BgdlManager& bgdl_;
    AudioBgm& bgm_;
    SelfUpdater& updater_;

    // Navigation & view state
    TouchController touchCtrl_;
    bool touchScrollControl_ = false;
    int touchDragHomeRow_ = -1;
    int activeTab_ = 0;
    int focusedRow_ = 0;
    int focusedCol_ = 0;
    float rowScrollX_[kHomeRowCount] = {0, 0, 0, 0, 0, 0};
    float browseScrollY_ = 0.0f;
    float focusedTileScale_ = 1.0f;
    std::string lastFocusedId_;

    // Grid views (Ports / Utilities / Explore)
    int portsSubFilter_ = 0;       // 0=All, 1=Ports, 2=Homebrew
    int utilitiesSubFilter_ = 0;   // 0=All, 1=Utilities, 2=Plugins
    int explorePlatformIdx_ = -1;  // -1=All, 0=PS Vita, 1=PSP, 2=PS1, 3=Ports
    int exploreGenreIdx_ = -1;     // -1=All, 0=Action, 1=Racing, 2=RPG, 3=Platformer, 4=Indie, 5=Adventure
    int exploreFocusZone_ = 0;     // 0=Platforms row, 1=Genres row, 2=Results grid
    int explorePlatFocusIdx_ = 0;  // 0..3
    int exploreGenreFocusIdx_ = 0; // 0..5
    int gridFocusIdx_ = 0;
    float gridScrollY_ = 0.0f;
    std::vector<CatalogEntry> gridItems_;

    // Top-bar Options popover (•••)
    bool topOptionsOpen_ = false;
    int topOptionsIdx_ = 0;
    UiRect topOptionsItemRects_[5];
    bool notifiedAppUpdate_ = false;

    // Favorites overlay
    bool favoritesOpen_ = false;
    std::vector<CatalogEntry> favoriteItems_;
    int favFocusIdx_ = 0;
    float favScrollY_ = 0.0f;
    UiRect favCloseRect_;

    // Game Hub state + dynamic Ken Burns gallery slideshow
    bool hubOpen_ = false;
    float hubAnim_ = 0.0f;
    CatalogEntry hubEntry_;
    std::vector<std::string> hubGalleryUrls_;
    int hubSlideIdx_ = 0;
    int hubPrevSlideIdx_ = -1;
    float hubSlideTimer_ = 0.0f;
    float hubCrossfadeTimer_ = 0.0f;
    float hubKenBurnsTime_ = 0.0f;
    int hubButtonFocus_ = 0; // 0=CTA, 1=More(•••), 2=Favorite, 3=Cancel/Uninstall
    bool hubMenuOpen_ = false;
    int hubMenuIdx_ = 0;     // 0=Full, 1=BaseOnly, 2=Regen zRIF
    DownloadMode selectedMode_ = DownloadMode::FullPackage;

    // Uninstall confirmation modal
    bool uninstallModalOpen_ = false;
    int uninstallModalFocus_ = 1; // 0=Confirm, 1=Cancel
    UiRect uninstallConfirmRect_;
    UiRect uninstallCancelRect_;

    // Immediate non-blocking CTA animation (70ms contraction 1.0->0.90 + 150ms bounce 0.90->1.03->1.0)
    float ctaAnimTimer_ = -1.0f;
    float ctaConfirmTimer_ = 0.0f;
    std::string ctaAnimGameId_;
    bool ctaAnimInHub_ = false;
    float lastDt_ = 1.0f / 60.0f;

    // Downloads Drawer state
    bool drawerOpen_ = false;
    float drawerAnim_ = 0.0f;
    float drawerScrollY_ = 0.0f;
    int drawerFocusIdx_ = 0;

    // Search overlay & Vita IME dialog
    bool searchOpen_ = false;
    std::string searchQuery_;
    std::vector<CatalogEntry> searchResults_;
    int searchFocusIdx_ = 0;
    float searchScrollY_ = 0.0f;
    bool imeActive_ = false;
    uint16_t imeInputBuf_[128] = {0};
    uint16_t imeTitleBuf_[64] = {0};

    // Armored taiHEN first-run plugin setup modal
    bool pluginModalOpen_ = false;
    bool pluginInstallDone_ = false;
    int pluginModalBtnFocus_ = 0;
    PluginAuditReport pluginReport_;
    PluginInstallResult pluginResult_;

    // Sync menu modal (START: Sync new items / Force refresh all covers)
    bool syncMenuOpen_ = false;
    int syncMenuIdx_ = 0;
    UiRect syncMenuRects_[2];
    bool pendingForceCoverRefresh_ = false;

    // Sync & background cover caching floating notification banner (top-right)
    float syncDoneFlashTimer_ = 0.0f;
    float coverDoneFlashTimer_ = 0.0f;
    bool wasCoverPrefetchActive_ = false;
    uint32_t lastSyncGen_ = 0;
    uint32_t lastInstalledCacheVer_ = 0;

    // Dynamic touch hitboxes (1:1 synced with render coordinates)
    UiRect topTabRects_[5];
    UiRect topSearchRect_;
    UiRect topFavRect_;
    UiRect topDownloadsRect_;
    UiRect topOptionsRect_;
    UiRect heroCtaRect_;
    UiRect heroMoreRect_;
    UiRect gridChipRects_[7];
    int gridChipCount_ = 0;
    UiRect platformCardRects_[kPlatformCardCount];
    UiRect genreCardRects_[kGenreCardCount];

    struct BrowseHit {
        UiRect rect;
        int row = 0;
        int col = 0;
    };
    std::vector<BrowseHit> browseCardHits_;

    UiRect hubBackRect_;
    UiRect hubDownloadsRect_;
    UiRect hubCtaRect_;
    UiRect hubUninstallRect_;
    UiRect hubMoreRect_;
    UiRect hubFavRect_;
    UiRect hubCancelRect_;
    UiRect hubProgRect_;
    UiRect hubMenuRects_[3];
    UiRect footerSyncRect_;
    UiRect footerOptRect_;

    UiRect drawerCloseRect_;
    UiRect drawerClearHistRect_;
    struct DrawerActionHit {
        UiRect rect;
        std::string taskKey;
        bool isCancel = true;
    };
    std::vector<DrawerActionHit> drawerActionHits_;

    UiRect pluginPrimaryRect_;
    UiRect pluginSecondaryRect_;

    // Toast notification
    std::string toastTitle_;
    std::string toastBody_;
    float toastTimer_ = 0.0f;

    // Cached catalog rows
    std::vector<CatalogEntry> row0MustSee_;
    std::vector<CatalogEntry> row1Bento_;
    std::vector<CatalogEntry> row2Vita_;
    std::vector<CatalogEntry> row3Ports_;
    std::vector<CatalogEntry> row4Utilities_;
    std::vector<CatalogEntry> row5Classics_;

    // System status HUD (real clock & ux0: free space)
    std::string clockText_ = "00:00";
    std::string ux0FreeText_ = "-- GB";
    float sysPollAccum_ = 0.0f;
    float bgdlPollAccum_ = 0.0f;

    // Custom PS Vita Hub boot splash state
    float bootSplashTimer_ = 0.0f;
    float bootSplashAlpha_ = 1.0f;
};

} // namespace ps5
