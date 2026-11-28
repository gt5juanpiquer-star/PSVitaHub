#pragma once

#include "system/vita_mutex.hpp"
#include <psp2/kernel/threadmgr.h>
#include <atomic>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace ps5 {

enum class PlatformKind : int {
    PSVita = 0,
    Port = 1,
    Homebrew = 2,
    PSP = 3,
    PS1 = 4,
    Utility = 5,
    Plugin = 6
};

struct CatalogLink {
    std::string type;        // "Download", "Game Files", "Data Files", "DLC", "Update"
    std::string name;        // "VPK", "PKG US", "PKG EU", "Data Files"
    std::string url;
    std::string region;      // "US", "EU", "JP", "ASIA"
    std::string titleId;
    std::string contentId;
    std::string extractPath; // e.g., "ux0:data/gtasa/"
    std::string zrif;        // optional inline zRIF
    uint64_t sizeBytes = 0;
    bool recommended = false;
};

struct CatalogEntry {
    std::string id;
    std::string titleId;
    std::string contentId;
    std::string title;
    std::string publisher;
    std::string description;
    std::string version;
    std::string versionDate;
    std::string requirements;
    std::string category;
    std::string sourceJson;

    PlatformKind platform = PlatformKind::PSVita;
    uint64_t sizeBytes = 0;
    std::string sizeLabel;

    std::string coverUrl;
    std::string iconUrl;
    std::string backdropUrl; // pic0 or first screenshot
    std::vector<std::string> screenshotUrls; // up to 6 screenshots / banners for Game Hub gallery

    std::string primaryUrl;      // Best VPK, PKG or SKPRX/SUPRX download URL
    std::string dataFilesUrl;    // Associated Data Files (.zip) URL if present
    std::string dataExtractPath; // Exact ux0:data/... destination for Data Files
    std::string zrif;            // Optional inline zRIF license for PKG installs
    std::string pluginFilename;  // e.g. "kubridge.skprx" for PlatformKind::Plugin
    std::string pluginSection;   // e.g. "*KERNEL", "*main", "*ALL"
    uint64_t dataFilesSizeBytes = 0;
    bool isInstalled = false;    // RAM-cached installed flag (zero per-frame disk I/O)
    bool hasUpdate = false;      // RAM-cached update available flag
    std::string installedVersion;// RAM-cached APP_VER from ux0:app/<TID>/sce_sys/param.sfo

    std::vector<CatalogLink> links;

    const char* platformTag() const {
        switch (platform) {
            case PlatformKind::PSVita:   return "PS VITA";
            case PlatformKind::Port:     return "PORT";
            case PlatformKind::Homebrew: return "HOMEBREW";
            case PlatformKind::PSP:      return "PSP";
            case PlatformKind::PS1:      return "PS1";
            case PlatformKind::Utility:  return "UTILITY";
            case PlatformKind::Plugin:   return "PLUGIN";
        }
        return "PS VITA";
    }

    std::string formatLabel() const {
        if (platform == PlatformKind::Plugin) {
            return "taiHEN Plugin (" + (pluginSection.empty() ? std::string("*KERNEL") : pluginSection) + ")";
        }
        if (platform == PlatformKind::Utility) {
            return "VPK (Utility)";
        }
        if (platform == PlatformKind::Port || platform == PlatformKind::Homebrew) {
            if (!dataFilesUrl.empty()) {
                return dataExtractPath.empty()
                    ? "VPK + Data Files"
                    : ("VPK + Data Files (" + dataExtractPath + ")");
            }
            return "VPK (Homebrew)";
        }
        if (platform == PlatformKind::PSP) return "PKG + NoPspEmuDrm";
        if (platform == PlatformKind::PS1) return "PKG PSOne Classic";
        return "PKG + zRIF (NoNpDrm)";
    }

    std::string coverCacheKey() const {
        switch (platform) {
            case PlatformKind::PS1:
                return "ps1_" + (!titleId.empty() ? titleId : id);
            case PlatformKind::PSVita:
                return "vita_" + (!titleId.empty() ? titleId : id);
            case PlatformKind::PSP:
                return "psp_" + (!titleId.empty() ? titleId : id);
            case PlatformKind::Port:
                return "port_" + id;
            case PlatformKind::Homebrew:
                return "hb_" + id;
            case PlatformKind::Utility:
                return "util_" + id;
            case PlatformKind::Plugin:
                return "plug_" + id;
        }
        return id;
    }

    std::string installPathLabel() const {
        if (platform == PlatformKind::Plugin) {
            return "ur0:tai/" + (pluginFilename.empty() ? (id + ".skprx") : pluginFilename);
        }
        if (!dataExtractPath.empty()) return dataExtractPath;
        if (!titleId.empty()) {
            if (platform == PlatformKind::PSP || platform == PlatformKind::PS1) {
                return "ux0:pspemu/PSP/GAME/" + titleId;
            }
            return "ux0:app/" + titleId;
        }
        return "ux0:app/" + id;
    }
};

struct CatalogStatus {
    bool loading = false;
    bool synced = false;
    bool isManualSync = false;
    bool updatedAnyFeed = false;
    int progressPct = 0;
    uint32_t syncGeneration = 0;
    std::string statusText;
    size_t vitaCount = 0;
    size_t portCount = 0;
    size_t homebrewCount = 0;
    size_t utilityCount = 0;
    size_t pluginCount = 0;
    size_t pspCount = 0;
    size_t ps1Count = 0;
};

struct FeedSyncMeta {
    std::string etag;
    std::string lastModified;
    std::string sha256;
};

class CatalogManager {
public:
    static constexpr const char* kBaseUrl =
        "https://raw.githubusercontent.com/VegettoSan/PSVitaAlive/main/";
    static constexpr const char* kCacheDir = "ux0:data/PSVitaHub/catalogs";

    CatalogManager() = default;
    ~CatalogManager();

    void startAsyncSync(bool forceRefresh = false);
    void shutdown();

    CatalogStatus status() const;

    // Thread-safe catalog queries (returns shared copies for UI rendering)
    std::vector<CatalogEntry> getRowMustSee(size_t maxItems = 12) const;
    std::vector<CatalogEntry> getRowVitaFeatured(size_t maxItems = 40) const;
    std::vector<CatalogEntry> getRowPortsAndHomebrew(size_t maxItems = 40) const;
    std::vector<CatalogEntry> getRowUtilities(size_t maxItems = 80) const;
    std::vector<CatalogEntry> getRowPlugins(size_t maxItems = 40) const;
    std::vector<CatalogEntry> getRowClassicsPspPs1(size_t maxItems = 40) const;
    std::vector<CatalogEntry> getFiltered(int platformFilter, size_t maxItems = 240) const;
    std::vector<CatalogEntry> getByCategoryCard(const std::string& categoryKey, size_t maxItems = 120) const;
    std::vector<CatalogEntry> getExploreFiltered(const std::string& platformKey,
                                                 const std::string& genreKey,
                                                 size_t maxItems = 300) const;
    std::vector<CatalogEntry> getFavoritesList(size_t maxItems = 120) const;
    std::vector<CatalogEntry> search(const std::string& query, size_t maxItems = 120) const;
    std::vector<std::pair<std::string, std::string>> getAllCoverPairs() const;
    bool findById(const std::string& id, CatalogEntry& out) const;

    // Favorites persistence (ux0:data/PSVitaHub/favorites.txt)
    bool isFavorite(const std::string& id) const;
    size_t favoritesCount() const;
    void toggleFavorite(const std::string& id);

    // Helpers
    static std::string formatBytes(uint64_t bytes);

private:
    static int syncThreadEntry(SceSize args, void* argp);
    void runSync();

    bool downloadFileToDiskConditional(const std::string& url,
                                       const std::string& destPath,
                                       FeedSyncMeta& inOutMeta,
                                       bool& outChanged);
    bool parseCatalogJsonFile(const std::string& path,
                              const std::string& sourceName,
                              PlatformKind defaultPlatform,
                              std::vector<CatalogEntry>& out);
    void appendCuratedPlugins(std::vector<CatalogEntry>& out);
    void loadSeedFallback();
    void loadFavorites();
    void saveFavorites() const;

    mutable VitaMutex mutex_;
    std::vector<CatalogEntry> allItems_;
    std::unordered_set<std::string> favorites_;
    CatalogStatus status_;

    SceUID threadId_ = -1;
    std::atomic<bool> syncRunning_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> forceRefresh_{false};
};

} // namespace ps5
