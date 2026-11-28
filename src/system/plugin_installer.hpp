#pragma once

#include <string>
#include <vector>

namespace ps5 {

enum class PluginCheckStatus : int {
    Missing = 0,
    AlreadyInstalled = 1,
    CoveredByAlternative = 2, // e.g., reF00D.skprx covers 0syscall6.skprx
    NeedsPathUpdate = 3       // e.g., ps5store_daemon.suprx present under an older path
};

struct PluginAuditItem {
    std::string displayName;     // e.g., "NoNpDrm (Licencias PKG)"
    std::string filename;        // e.g., "nonpdrm.skprx"
    std::string section;         // "*KERNEL" or "*main"
    std::string bundledSource;   // "app0:plugins/nonpdrm.skprx"
    std::string targetPath;      // "ur0:tai/nonpdrm.skprx"
    std::string matchedLine;     // Existing matching line in config.txt if found
    PluginCheckStatus status = PluginCheckStatus::Missing;
    bool bundledBinaryAvailable = false;
};

struct PluginAuditReport {
    std::string activeConfigPath; // "ux0:tai/config.txt" if present, else "ur0:tai/config.txt"
    std::string targetPluginDir;  // "ur0:tai" (or "ux0:tai" if active)
    bool usingUx0Tai = false;
    bool configFileExists = false;
    bool needsInstallOrUpdate = false;
    std::vector<PluginAuditItem> items;
};

struct PluginInstallResult {
    bool ok = false;
    bool rebootRequired = false;
    std::string backupPath;
    std::string summary;
    std::string errorMessage;
};

class PluginInstaller {
public:
    static PluginAuditReport auditSystem();
    static PluginInstallResult installMissingPlugins(const PluginAuditReport& report);
    static PluginInstallResult installDownloadedPlugin(const std::string& downloadedFilePath,
                                                       const std::string& filename,
                                                       const std::string& section);
    static bool isPluginInstalledOnDisk(const std::string& filename);
    static void requestSafeReboot();
};

} // namespace ps5
