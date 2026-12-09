#pragma once

#include <atomic>

#include "input/touch_controller.hpp"
#include "net/catalog_manager.hpp"
#include "net/reviews_manager.hpp"
#include "net/texture_cache.hpp"
#include "net/trailer_manager.hpp"
#include "net/video_trailer_player.hpp"
#include "system/audio_bgm.hpp"
#include "system/bgdl_manager.hpp"
#include "system/plugin_installer.hpp"
#include "system/reboot_tracker.hpp"
#include "system/self_updater.hpp"
#include "system/storage_manager.hpp"
#include "ui/ps5_renderer.hpp"

#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <cstdint>
#include <string>
#include <unordered_set>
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
    void shutdownWorkers();
    void update(float dt, const InputState& input);
    void render();

    bool isImeDialogActive() const { return imeActive_; }
    bool shouldExit() const { return exitRequested_; }
    // Syncs rows from final merged catalog and requests/counts initial visible covers during splash
    int preloadInitialCovers(int maxCount, int& outTotal);

private:
    enum class TopTab : int {
        Latest = 0,
        Collections = 1,
        Ports = 2,
        Emulators = 3,
        Utilities = 4,
        Explore = 5
    };
    static constexpr int kTopTabCount = 6;

    enum class ImeMode : int {
        Search = 0,
        ReviewComment = 1,
        Nickname = 2,
        ReportSteps = 3
    };

    enum class SortMode : int {
        Latest = 0,
        AlphaAZ = 1,
        SizeDesc = 2,
        SizeAsc = 3,
        InstalledFirst = 4
    };

    static constexpr int kHomeRowCount = 6;
    static constexpr int kPlatformCardCount = 4;
    static constexpr int kGenreCardCount = 16;

    void refreshRowsFromCatalog();
    static constexpr int kPortsChipCount = 3;
    bool isPortsTab() const;
    void applyGridFilter(int index);
    void rebuildGridForActiveTab(bool keepPage = false);
    void rebuildSearchResults(bool keepPage = false);
    bool changeCatalogPage(bool search, bool forward);
    CatalogPage catalogPageQuery(size_t offset) const;
    void syncInstalledFlags();
    void refreshActiveConfigPlugins();
    void tryStartDownload(const CatalogEntry& entry, DownloadMode mode, bool inHub);
    void installMissingRequiredPluginsForHub();
    void cycleSortMode();
    const char* sortModeLabel() const;
    void triggerDownloadCtaAnimation(const std::string& gameId, bool inHub);
    void prefetchNearbyCovers();
    void updateSystemInfo(float dt);
    void updateImeDialog();
    void openNativeImeKeyboard(ImeMode mode = ImeMode::Search);
    void launchInstalledGame(const CatalogEntry& entry);
    void launchOfficialTrailer();
    void openReviewsModal();
    void refreshTaihenManagerData();
    void renderReviewsModal();
    void renderTaihenManagerBody(float topY);
    void renderPluginBackupsBody(float topY);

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
    void renderCreditsModal();
    void renderLegalModal();
    void renderReportErrorModal();
    void renderDownloadErrorModal();
    void openReportModalForEntry(const CatalogEntry& entry, const std::string& preDetail = "");
    void reviewPublicReport(const BgdlManager::DownloadFailureInfo& payload);
    void submitErrorReportAsync();
    void pollErrorReport();
    void renderStorageOverlay();
    void renderVariantSelectorModal();
    void renderFooterBar();
    void renderHomeBrowseView(float dt);
    void renderGridTabView(float dt);
    void renderGenreRow(float y, float& scrollX, int selected, int focused, UiRect* hits);
    void revealGenre(float& scrollX, int index);
    void renderCatalogCategoryCard(const UiRect& rect, const char* label, const char* subtitle,
                                   uint32_t color, uint32_t background, uint32_t accent,
                                   bool selected, bool focused);
    void renderGameHubView(float dt);
    void renderSearchOverlay();
    void renderFavoritesOverlay();
    void renderDownloadsDrawer(float dt);
    void renderUninstallConfirmModal();
    void renderLowSpaceModal();
    void renderSyncMenuModal();
    void renderPluginSetupModal();
    void renderRebootRequiredModal();
    void renderRebootBadge();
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

    // Grid views (Ports / Emulators / Utilities / Explore)
    int portsSubFilter_ = 0;       // 0=All, 1=Ports, 2=Homebrew
    int portsGenreIdx_ = -1;
    int portsGenreFocusIdx_ = 0;
    float portsGenreScrollX_ = 0.0f;
    float exploreGenreScrollX_ = 0.0f;
    int emuSubFilter_ = 0;         // Index into the emulator system filters
    int utilitiesSubFilter_ = 0;   // 0=All, 1=Utilities, 2=Plugins, 3=taiHEN Manager, 4=Backups
    int explorePlatformIdx_ = -1;  // -1=All, 0=PS Vita, 1=PSP, 2=PS1, 3=Ports
    int exploreGenreIdx_ = -1;     // -1=All, 0=Action, 1=Racing, 2=RPG, 3=Platformer, 4=Indie, 5=Adventure
    int exploreFocusZone_ = 0;     // 0=Platforms row, 1=Genres row, 2=Sort pill, 3=Results grid
    int explorePlatFocusIdx_ = 0;  // 0..3
    int exploreGenreFocusIdx_ = 0;
    int gridFocusIdx_ = 0;
    float gridScrollY_ = 0.0f;
    SortMode sortMode_ = SortMode::Latest;
    bool gridToolbarFocused_ = false; // Ports/Utilities top filter + sort toolbar focus
    int gridToolbarIdx_ = 0;          // 0..2=filter chips, 3=sort pill
    bool searchSortFocused_ = false;  // Search overlay sort pill focus
    UiRect sortPillRect_;
    UiRect searchSortPillRect_;
    std::vector<CatalogEntry> gridItems_;
    size_t gridPageOffset_ = 0;
    size_t gridTotal_ = 0;
    UiRect catalogPrevRect_;
    UiRect catalogNextRect_;

    // Top-bar Options popover (••• / SELECT), Storage Manager & Credits modal
    bool topOptionsOpen_ = false;
    int topOptionsIdx_ = 0;
    static constexpr int kTopOptionsCount = 11;
    UiRect topOptionsItemRects_[kTopOptionsCount];
    bool notifiedAppUpdate_ = false;
    bool creditsModalOpen_ = false;
    UiRect creditsCloseRect_;
    bool legalModalOpen_ = false;
    bool legalFirstRunMode_ = false;
    bool exitRequested_ = false;
    UiRect legalAcceptRect_;
    UiRect legalExitRect_;

    // PS5-style Storage & Junk Cleaner overlay
    StorageManager storage_;
    bool storageOpen_ = false;
    int storageFocusIdx_ = 0; // 0=Clean Junk, 1=Clear Cache, 2..N=Largest items
    UiRect storageCloseRect_;
    UiRect storageCleanJunkRect_;
    UiRect storageClearCacheRect_;
    struct StorageDelHit {
        UiRect rect;
        int idx = 0;
    };
    std::vector<StorageDelHit> storageDelHits_;

    // Multi-source version / variant selector modal inside Game Hub "•••"
    bool variantModalOpen_ = false;
    int variantModalIdx_ = 0;
    UiRect variantCloseRect_;
    std::vector<UiRect> variantRowRects_;

    // Favorites overlay
    bool favoritesOpen_ = false;
    std::vector<CatalogEntry> favoriteItems_;
    int favFocusIdx_ = 0;
    float favScrollY_ = 0.0f;
    UiRect favCloseRect_;

    // Game Hub state + PS5 Store 5-section vertical scroll + fullscreen media viewer
    bool hubOpen_ = false;
    float hubAnim_ = 0.0f;
    float hubScrollY_ = 0.0f;
    float hubTargetScrollY_ = 0.0f;
    int hubSectionIdx_ = 0;          // 0=Hero, 1=Media, 2=News, 3=Reviews, 4=GameInfo
    int hubMediaFocusIdx_ = 0;
    int hubFullscreenMediaIdx_ = -1; // >=0 when viewing a screenshot fullscreen
    int hubLastFullscreenMediaIdx_ = -1;
    float hubTrailerModalAnim_ = 0.0f;
    bool hubTrailerPendingStop_ = false;
    float hubImgModalAnim_ = 0.0f;
    float reviewsModalAnim_ = 0.0f;
    float hubDescScrollY_ = 0.0f;
    std::string reviewsLangFilter_ = "all"; // "all", "es", "en", "fr"
    UiRect hubLangFilterRects_[4];
    std::vector<UiRect> hubMediaCardRects_;
    UiRect hubMenuRects_[6];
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

    // Insufficient ux0: space modal
    bool lowSpaceModalOpen_ = false;
    uint64_t lowSpaceNeedBytes_ = 0;
    uint64_t lowSpaceFreeBytes_ = 0;
    std::string lowSpaceTitle_;
    UiRect lowSpaceOkRect_;

    // Download/Update error alert modal + 1-tap Report Error modal (-> Cloudflare Worker -> Private GitHub Issues)
    bool dlErrorModalOpen_ = false;
    BgdlManager::DownloadFailureInfo dlErrorInfo_;
    UiRect dlErrorReportRect_;
    UiRect dlErrorCloseRect_;

    bool reportModalOpen_ = false;
    int reportModalIdx_ = 0;
    bool reportConfirming_ = false;
    int reportFocus_ = 0;
    std::string reportSteps_;
    std::string reportCode_;
    std::string reportState_;
    int reportProgress_ = -1;
    SceUID reportThreadId_ = -1;
    std::atomic<int> reportResult_{0};
    UiRect reportStepsRect_;
    UiRect reportSendRect_;
    BgdlManager::DownloadFailureInfo reportDraft_;
    UiRect reportOptionRects_[5];
    UiRect reportCloseRect_;

    // Real-time active taiHEN config.txt plugin set (refreshed on boot & after installs)
    std::unordered_set<std::string> activeConfigPlugins_;
    UiRect hubInstallReqPluginRect_;
    bool hubHasMissingInstallablePlugin_ = false;
    std::string hubFirstMissingPlugin_;
    void refreshHubPluginRequirement();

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
    size_t searchPageOffset_ = 0;
    size_t searchTotal_ = 0;
    int searchFocusIdx_ = 0;
    float searchScrollY_ = 0.0f;
    bool imeActive_ = false;
    ImeMode imeMode_ = ImeMode::Search;
    uint16_t imeInputBuf_[300] = {0};
    uint16_t imeTitleBuf_[64] = {0};

    // YouTube Official Trailers (SceAvPlayer embedded live video + fallback) & Cloudflare Global Reviews
    TrailerManager trailers_;
    VideoTrailerPlayer videoTrailer_;
    ReviewsManager reviews_;
    std::string hubTrailerVideoId_;
    bool hubTrailerFullscreen_ = false;
    bool hubVideoStartedForId_ = false;
    UiRect hubTrailerRect_;
    UiRect hubReviewsRect_;
    bool reviewsModalOpen_ = false;
    int reviewDraftStars_ = 5;
    std::string reviewDraftComment_;
    UiRect reviewStarRects_[5];
    UiRect reviewLangToggleRect_;
    UiRect reviewWriteRect_;
    UiRect reviewSubmitRect_;
    UiRect reviewNickRect_;
    UiRect reviewCloseRect_;

    // AutoPlugin-style taiHEN manager & config.txt backups
    std::vector<ConfiguredPluginEntry> configuredPlugins_;
    std::vector<ConfigBackupEntry> configBackups_;
    int taihenFocusIdx_ = 0;
    float taihenScrollY_ = 0.0f;
    UiRect backupCreateRect_;
    struct TaihenRowHit {
        UiRect toggleRect;
        UiRect deleteRect;
        int idx = 0;
    };
    std::vector<TaihenRowHit> taihenRowHits_;

    // Armored taiHEN first-run plugin setup modal
    bool pluginModalOpen_ = false;
    bool pluginInstallDone_ = false;
    int pluginModalBtnFocus_ = 0;
    PluginAuditReport pluginReport_;
    PluginInstallResult pluginResult_;

    // Automatic reboot-required detector (disappears permanently after 1 Vita reboot)
    RebootStatus rebootStatus_;
    bool rebootModalOpen_ = false;
    int rebootModalFocus_ = 0; // 0=Reboot now, 1=Later
    UiRect rebootNowRect_;
    UiRect rebootLaterRect_;
    UiRect rebootBadgeRect_;

    // Sync menu modal (START: Sync new items / Force refresh all covers)
    bool syncMenuOpen_ = false;
    int syncMenuIdx_ = 0;
    UiRect syncMenuRects_[2];
    bool pendingForceCoverRefresh_ = false;

    // Sync & background cover caching floating notification banner (top-right)
    enum class CoverToastPhase : int {
        Hidden = 0,
        SlideIn,  // 260ms ease-out slide from x=960 -> targetX
        Visible,  // 3.5s active (or 1.5s after 100%)
        FoldOut   // 260ms glide + contract into top Downloads icon
    };
    CoverToastPhase coverToastPhase_ = CoverToastPhase::Hidden;
    float coverToastTimer_ = 0.0f;
    bool coverToastShownForBatch_ = false;
    bool coverToastIsDone_ = false;
    float topDlCenterX_ = 814.0f;
    float topDlCenterY_ = 22.0f;
    UiRect coverToastRect_;

    float syncDoneFlashTimer_ = 0.0f;
    bool wasCoverPrefetchActive_ = false;
    uint32_t lastSyncGen_ = 0;
    uint32_t lastInstalledCacheVer_ = 0;

    // Dynamic touch hitboxes (1:1 synced with render coordinates)
    UiRect topTabRects_[kTopTabCount];
    UiRect topSearchRect_;
    UiRect topFavRect_;
    UiRect topDownloadsRect_;
    UiRect topOptionsRect_;
    UiRect heroCtaRect_;
    UiRect heroMoreRect_;
    UiRect gridChipRects_[kPortsChipCount + kGenreCardCount];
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
    UiRect footerSyncRect_;
    UiRect footerOptRect_;

    UiRect drawerCloseRect_;
    UiRect drawerClearHistRect_;
    UiRect drawerCoverPauseRect_;
    UiRect drawerCoverRefreshRect_;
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
    uint64_t lastPrefetchSig_ = 0;

    // Custom PS Vita Hub boot splash state
    float bootSplashTimer_ = 0.0f;
    float bootSplashAlpha_ = 1.0f;

    // Catalog Sources Diagnostic Modal & Quick Source Filter
    bool sourcesModalOpen_ = false;
    int sourcesModalFocus_ = 0; // 0..3 = All/PSVitaAlive/VitaDB/VitaForge, 4 = Force reload VitaDB
    std::string activeSourceFilter_;
    UiRect sourcesFilterRects_[4];
    UiRect sourcesReloadVdbRect_;
    UiRect sourcesCloseRect_;
    void renderSourcesStatusModal();
};

} // namespace ps5
