#include "system/plugin_installer.hpp"

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/power.h>

#include <algorithm>
#include <cctype>
#include <cstring>

namespace ps5 {

namespace {

bool fileExists(const std::string& path) {
    SceIoStat st{};
    return sceIoGetstat(path.c_str(), &st) >= 0 && !SCE_S_ISDIR(st.st_mode);
}

void ensureDir(const std::string& dir) {
    std::string cur;
    for (size_t i = 0; i < dir.size(); ++i) {
        cur.push_back(dir[i]);
        if (dir[i] == '/' && cur.size() > 4) {
            sceIoMkdir(cur.c_str(), 0777);
        }
    }
    if (!cur.empty()) sceIoMkdir(cur.c_str(), 0777);
}

std::string trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

std::string toLower(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) out.push_back(static_cast<char>(std::tolower(c)));
    return out;
}

std::string basenameLower(const std::string& line) {
    std::string cleaned = trim(line);
    size_t hash = cleaned.find('#');
    if (hash != std::string::npos) cleaned = trim(cleaned.substr(0, hash));
    size_t slash = cleaned.find_last_of("/\\:");
    std::string base = (slash != std::string::npos) ? cleaned.substr(slash + 1) : cleaned;
    return toLower(trim(base));
}

bool readTextFile(const std::string& path, std::string& out) {
    out.clear();
    SceUID fd = sceIoOpen(path.c_str(), SCE_O_RDONLY, 0);
    if (fd < 0) return false;
    char buf[4096];
    while (true) {
        int n = sceIoRead(fd, buf, sizeof(buf));
        if (n <= 0) break;
        out.append(buf, static_cast<size_t>(n));
    }
    sceIoClose(fd);
    return true;
}

bool writeTextFile(const std::string& path, const std::string& content) {
    SceUID fd = sceIoOpen(path.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) return false;
    size_t done = 0;
    while (done < content.size()) {
        int w = sceIoWrite(fd, content.data() + done, static_cast<SceSize>(content.size() - done));
        if (w <= 0) {
            sceIoClose(fd);
            return false;
        }
        done += static_cast<size_t>(w);
    }
    sceIoClose(fd);
    return true;
}

bool copyBinaryFile(const std::string& src, const std::string& dst) {
    SceIoStat srcSt{};
    if (sceIoGetstat(src.c_str(), &srcSt) < 0 || srcSt.st_size <= 0) {
        return false;
    }

    SceUID in = sceIoOpen(src.c_str(), SCE_O_RDONLY, 0);
    if (in < 0) return false;

    size_t slash = dst.find_last_of('/');
    if (slash != std::string::npos) ensureDir(dst.substr(0, slash));

    const std::string tmpDst = dst + ".tmp";
    SceUID out = sceIoOpen(tmpDst.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (out < 0) {
        sceIoClose(in);
        return false;
    }

    char buf[16 * 1024];
    bool ok = true;
    size_t totalBytes = 0;
    uint8_t magic[4] = {0, 0, 0, 0};
    while (true) {
        int n = sceIoRead(in, buf, sizeof(buf));
        if (n < 0) { ok = false; break; }
        if (n == 0) break;
        if (totalBytes == 0 && n >= 4) {
            std::memcpy(magic, buf, 4);
        }
        if (sceIoWrite(out, buf, static_cast<SceSize>(n)) != n) { ok = false; break; }
        totalBytes += static_cast<size_t>(n);
    }
    sceIoClose(in);
    sceIoClose(out);

    // Verify copied file is non-empty, matches source size, and has valid Vita SCE\0 binary header
    const bool validMagic = (magic[0] == 'S' && magic[1] == 'C' && magic[2] == 'E' && magic[3] == 0);
    if (!ok || totalBytes == 0 || static_cast<SceOff>(totalBytes) != srcSt.st_size || !validMagic) {
        sceIoRemove(tmpDst.c_str());
        return false;
    }

    sceIoRemove(dst.c_str());
    if (sceIoRename(tmpDst.c_str(), dst.c_str()) < 0) {
        sceIoRemove(tmpDst.c_str());
        return false;
    }

    // Final on-disk verification after atomic rename
    SceIoStat dstSt{};
    if (sceIoGetstat(dst.c_str(), &dstSt) < 0 || dstSt.st_size <= 0) {
        return false;
    }
    return true;
}

std::vector<std::string> splitLines(const std::string& content) {
    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos <= content.size()) {
        size_t nl = content.find('\n', pos);
        if (nl == std::string::npos) {
            std::string tail = content.substr(pos);
            if (!tail.empty() && tail.back() == '\r') tail.pop_back();
            if (pos < content.size()) lines.push_back(tail);
            break;
        }
        std::string ln = content.substr(pos, nl - pos);
        if (!ln.empty() && ln.back() == '\r') ln.pop_back();
        lines.push_back(ln);
        pos = nl + 1;
    }
    return lines;
}

std::string joinLines(const std::vector<std::string>& lines) {
    std::string out;
    for (const auto& l : lines) {
        out += l;
        out.push_back('\n');
    }
    return out;
}

// Append pluginPath at the VERY END of sectionHeader (preserving storagemgr.skprx / yamt.skprx order at top of *KERNEL)
void insertLineIntoSection(std::vector<std::string>& lines,
                           const std::string& sectionHeader,
                           const std::string& pluginPath) {
    const std::string targetSecLow = toLower(sectionHeader);
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string t = trim(lines[i]);
        if (t.empty() || t[0] == '#') continue;
        if (toLower(t) == targetSecLow) {
            // Find end of this section (just before the next '*' section header)
            size_t sectionEnd = i + 1;
            size_t lastActivePluginPos = i;
            while (sectionEnd < lines.size()) {
                std::string nt = trim(lines[sectionEnd]);
                if (!nt.empty() && nt[0] == '*') break;
                if (!nt.empty() && nt[0] != '#') {
                    lastActivePluginPos = sectionEnd;
                }
                ++sectionEnd;
            }
            // Insert immediately AFTER the last active plugin in the section
            size_t insertPos = lastActivePluginPos + 1;
            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(insertPos), pluginPath);
            return;
        }
    }

    // Section missing -> append cleanly
    if (!lines.empty() && !trim(lines.back()).empty()) {
        lines.push_back("");
    }
    lines.push_back(sectionHeader);
    lines.push_back(pluginPath);
}

std::string buildCleanDefaultConfig() {
    return
        "# taiHEN configuration generated by PS Vita Hub\n"
        "*KERNEL\n"
        "\n"
        "*main\n"
        "\n"
        "*NPXS10015\n"
        "ur0:tai/henkaku.suprx\n"
        "\n"
        "*NPXS10016\n"
        "ur0:tai/henkaku.suprx\n"
        "\n"
        "*ALL\n";
}

} // namespace

PluginAuditReport PluginInstaller::auditSystem() {
    PluginAuditReport report;

    // 1) Smart active taiHEN path detection (taiHEN prioritizes ux0:tai/config.txt if present)
    if (fileExists("ux0:tai/config.txt")) {
        report.activeConfigPath = "ux0:tai/config.txt";
        report.targetPluginDir = "ur0:tai"; // Keep binaries safely on ur0:tai so SD swaps never break boot
        report.usingUx0Tai = true;
        report.configFileExists = true;
    } else {
        report.activeConfigPath = "ur0:tai/config.txt";
        report.targetPluginDir = "ur0:tai";
        report.usingUx0Tai = false;
        report.configFileExists = fileExists("ur0:tai/config.txt");
    }

    std::string configContent;
    if (report.configFileExists) {
        readTextFile(report.activeConfigPath, configContent);
    }
    const auto lines = splitLines(configContent);

    auto makeItem = [&](const char* name, const char* file, const char* sec) {
        PluginAuditItem it;
        it.displayName = name;
        it.filename = file;
        it.section = sec;
        it.bundledSource = std::string("app0:plugins/") + file;
        it.targetPath = report.targetPluginDir + "/" + file;
        it.bundledBinaryAvailable = fileExists(it.bundledSource);
        return it;
    };

    PluginAuditItem nonpdrm = makeItem("NoNpDrm (Licencias PKG)", "nonpdrm.skprx", "*KERNEL");
    PluginAuditItem syscall6 = makeItem("0syscall6 (Compatibilidad FW)", "0syscall6.skprx", "*KERNEL");
    PluginAuditItem itls = makeItem("iTLS-Enso (HTTPS TLS 1.2)", "itls.skprx", "*KERNEL");
    PluginAuditItem daemon = makeItem("PS Vita Hub Daemon (Proxy BGDL)", "psvitahub_daemon.suprx", "*main");

    // 2) Line-by-line case-insensitive audit ignoring comments & whitespace
    bool hasLegacyDaemon = false;
    std::string currentSection;
    for (const auto& rawLine : lines) {
        const std::string t = trim(rawLine);
        if (t.empty() || t[0] == '#') continue;
        if (t[0] == '*') {
            currentSection = toLower(t);
            continue;
        }

        const std::string base = basenameLower(t);

        if (base == "nonpdrm.skprx") {
            nonpdrm.status = PluginCheckStatus::AlreadyInstalled;
            nonpdrm.matchedLine = t;
        } else if (base == "0syscall6.skprx") {
            syscall6.status = PluginCheckStatus::AlreadyInstalled;
            syscall6.matchedLine = t;
        } else if (base == "ref00d.skprx") {
            // Mutual exclusion: never install 0syscall6 if reF00D is already active!
            if (syscall6.status == PluginCheckStatus::Missing) {
                syscall6.status = PluginCheckStatus::CoveredByAlternative;
                syscall6.matchedLine = t;
            }
        } else if (base == "itls.skprx") {
            itls.status = PluginCheckStatus::AlreadyInstalled;
            itls.matchedLine = t;
        } else if (base == "ps5store_daemon.suprx") {
            // Legacy daemon from previous PS5 Store builds: mark for automatic cleanup/migration
            hasLegacyDaemon = true;
            if (daemon.status == PluginCheckStatus::Missing) {
                daemon.status = PluginCheckStatus::NeedsPathUpdate;
                daemon.matchedLine = t + " -> migrar";
            }
        } else if (base == "psvitahub_daemon.suprx" && currentSection == "*main") {
            if (toLower(t) == toLower(daemon.targetPath) && fileExists(daemon.targetPath)) {
                daemon.status = PluginCheckStatus::AlreadyInstalled;
            } else {
                daemon.status = PluginCheckStatus::NeedsPathUpdate;
            }
            daemon.matchedLine = t;
        }
    }

    if (hasLegacyDaemon && daemon.status == PluginCheckStatus::AlreadyInstalled) {
        // Still trigger clean removal of orphaned legacy ps5store_daemon.suprx line
        daemon.status = PluginCheckStatus::NeedsPathUpdate;
    }

    report.items = {nonpdrm, syscall6, itls, daemon};
    report.needsInstallOrUpdate = false;
    for (const auto& it : report.items) {
        if ((it.status == PluginCheckStatus::Missing || it.status == PluginCheckStatus::NeedsPathUpdate) &&
            it.bundledBinaryAvailable) {
            report.needsInstallOrUpdate = true;
            break;
        }
    }
    return report;
}

PluginInstallResult PluginInstaller::installMissingPlugins(const PluginAuditReport& report) {
    PluginInstallResult res;

    // Never create ux0:tai/config.txt when ur0:tai/config.txt is the active config
    // (creating ux0:tai/config.txt overrides ur0:tai/ and can unmount SD2Vita on reboot!)
    if (!report.usingUx0Tai && report.activeConfigPath != "ur0:tai/config.txt") {
        res.errorMessage = "Ruta de configuración taiHEN inválida";
        return res;
    }

    // Ensure ur0:tai exists (never touch ux0:tai unless ux0:tai/config.txt was already active)
    ensureDir(report.targetPluginDir);

    // 1) Load or initialize config.txt
    std::string originalContent;
    if (fileExists(report.activeConfigPath)) {
        if (!readTextFile(report.activeConfigPath, originalContent)) {
            res.errorMessage = "No se pudo leer " + report.activeConfigPath;
            return res;
        }
        // Safe backup: prefer .bak; if user already has a .bak, preserve it and write .psvitahub.bak!
        std::string bakPath = report.activeConfigPath + ".bak";
        if (fileExists(bakPath)) {
            bakPath = report.activeConfigPath + ".psvitahub.bak";
        }
        if (!writeTextFile(bakPath, originalContent)) {
            res.errorMessage = "No se pudo crear copia de seguridad en " + bakPath;
            return res;
        }
        res.backupPath = bakPath;
    } else {
        originalContent = buildCleanDefaultConfig();
    }

    std::vector<std::string> lines = splitLines(originalContent);
    int installedCount = 0;

    // 1b) Clean any orphaned legacy ps5store_daemon.suprx entries from config.txt and disk
    bool cleanedLegacy = false;
    {
        std::vector<std::string> cleanedLines;
        cleanedLines.reserve(lines.size());
        for (const auto& ln : lines) {
            const std::string t = trim(ln);
            if (!t.empty() && t[0] != '#' && t[0] != '*' && basenameLower(t) == "ps5store_daemon.suprx") {
                cleanedLegacy = true;
                continue;
            }
            cleanedLines.push_back(ln);
        }
        if (cleanedLegacy) {
            lines = std::move(cleanedLines);
        }
        if (fileExists("ur0:tai/ps5store_daemon.suprx")) {
            sceIoRemove("ur0:tai/ps5store_daemon.suprx");
        }
        if (fileExists("ux0:tai/ps5store_daemon.suprx")) {
            sceIoRemove("ux0:tai/ps5store_daemon.suprx");
        }
    }

    // 2) Copy binaries, verify non-empty valid SCE file on disk BEFORE adding to config.txt
    for (const auto& item : report.items) {
        if (item.status == PluginCheckStatus::AlreadyInstalled ||
            item.status == PluginCheckStatus::CoveredByAlternative) {
            continue;
        }
        if (!item.bundledBinaryAvailable) {
            res.errorMessage = "Binario no encontrado en paquete: " + item.bundledSource;
            return res;
        }

        // Copy binary safely (atomic .tmp -> target + size > 0 & SCE\0 header verification)
        if (!copyBinaryFile(item.bundledSource, item.targetPath)) {
            res.errorMessage = "Copia o verificación fallida para " + item.targetPath + " (config.txt intacto)";
            return res;
        }

        // Double-check destination exists with size > 0 before modifying config.txt
        SceIoStat verifySt{};
        if (sceIoGetstat(item.targetPath.c_str(), &verifySt) < 0 || verifySt.st_size <= 0) {
            res.errorMessage = "Archivo vacío tras copia: " + item.targetPath + " (abortado)";
            return res;
        }

        if (item.status == PluginCheckStatus::NeedsPathUpdate) {
            // Update existing psvitahub_daemon.suprx line in-place under *main without duplicating
            bool replaced = false;
            std::string curSec;
            for (auto& ln : lines) {
                std::string t = trim(ln);
                if (t.empty() || t[0] == '#') continue;
                if (t[0] == '*') { curSec = toLower(t); continue; }
                if (curSec == "*main" && basenameLower(t) == toLower(item.filename)) {
                    ln = item.targetPath;
                    replaced = true;
                    break;
                }
            }
            if (!replaced) {
                insertLineIntoSection(lines, item.section, item.targetPath);
            }
        } else {
            insertLineIntoSection(lines, item.section, item.targetPath);
        }
        ++installedCount;
    }

    if (installedCount == 0 && !cleanedLegacy) {
        res.ok = true;
        res.rebootRequired = false;
        res.summary = "Todos los plugins necesarios ya estaban configurados.";
        return res;
    }

    // 3) Atomic write to config.txt.tmp -> verify non-empty & contains *KERNEL -> rename over config.txt
    const std::string newConfig = joinLines(lines);
    const std::string tmpPath = report.activeConfigPath + ".tmp";

    if (!writeTextFile(tmpPath, newConfig)) {
        res.errorMessage = "Error escribiendo archivo temporal " + tmpPath;
        return res;
    }

    std::string verifyBuf;
    if (!readTextFile(tmpPath, verifyBuf) ||
        verifyBuf.empty() ||
        toLower(verifyBuf).find("*kernel") == std::string::npos) {
        sceIoRemove(tmpPath.c_str());
        res.errorMessage = "Verificación de integridad fallida (falta *KERNEL); abortado sin cambios.";
        return res;
    }

    sceIoRemove(report.activeConfigPath.c_str());
    if (sceIoRename(tmpPath.c_str(), report.activeConfigPath.c_str()) < 0) {
        // Restore backup automatically if rename failed
        if (!res.backupPath.empty()) {
            writeTextFile(report.activeConfigPath, originalContent);
        }
        sceIoRemove(tmpPath.c_str());
        res.errorMessage = "No se pudo reemplazar atómicamente " + report.activeConfigPath;
        return res;
    }

    sceIoSync("ur0:", 0);
    if (report.usingUx0Tai) sceIoSync("ux0:", 0);

    res.ok = true;
    res.rebootRequired = true;
    res.summary = std::to_string(installedCount) + " módulo(s) instalados en " + report.activeConfigPath;
    return res;
}

bool PluginInstaller::isPluginInstalledOnDisk(const std::string& filename) {
    if (filename.empty()) return false;
    return fileExists("ur0:tai/" + filename) || fileExists("ux0:tai/" + filename);
}

PluginInstallResult PluginInstaller::installDownloadedPlugin(const std::string& downloadedFilePath,
                                                             const std::string& filename,
                                                             const std::string& section) {
    PluginInstallResult res;
    if (downloadedFilePath.empty() || filename.empty()) {
        res.errorMessage = "Ruta o nombre de plugin inválido";
        return res;
    }

    const bool usingUx0 = fileExists("ux0:tai/config.txt");
    const std::string activeConfig = usingUx0 ? "ux0:tai/config.txt" : "ur0:tai/config.txt";
    const std::string targetDir = "ur0:tai";
    const std::string targetPath = targetDir + "/" + filename;
    const std::string secHeader = section.empty() ? "*KERNEL" : section;

    ensureDir(targetDir);

    // 1) Copy & validate SCE\0 binary header atomically into ur0:tai/<filename>
    if (!copyBinaryFile(downloadedFilePath, targetPath)) {
        res.errorMessage = "Binario inválido o corrupto (cabecera SCE requerida): " + filename;
        return res;
    }

    // 2) Load active config.txt & create safe backup
    std::string originalContent;
    if (fileExists(activeConfig)) {
        if (!readTextFile(activeConfig, originalContent)) {
            res.errorMessage = "No se pudo leer " + activeConfig;
            return res;
        }
        std::string bakPath = activeConfig + ".bak";
        if (fileExists(bakPath)) bakPath = activeConfig + ".psvitahub.bak";
        if (!writeTextFile(bakPath, originalContent)) {
            res.errorMessage = "No se pudo respaldar " + activeConfig;
            return res;
        }
        res.backupPath = bakPath;
    } else {
        originalContent = buildCleanDefaultConfig();
    }

    std::vector<std::string> lines = splitLines(originalContent);
    const std::string wantedBase = toLower(filename);
    bool alreadyRegistered = false;
    for (auto& ln : lines) {
        const std::string t = trim(ln);
        if (t.empty() || t[0] == '#' || t[0] == '*') continue;
        if (basenameLower(t) == wantedBase) {
            ln = targetPath; // Update path cleanly without duplicating
            alreadyRegistered = true;
            break;
        }
    }
    if (!alreadyRegistered) {
        insertLineIntoSection(lines, secHeader, targetPath);
    }

    // 3) Atomic write + *KERNEL integrity verification
    const std::string newConfig = joinLines(lines);
    const std::string tmpPath = activeConfig + ".tmp";
    if (!writeTextFile(tmpPath, newConfig)) {
        res.errorMessage = "Error escribiendo " + tmpPath;
        return res;
    }
    std::string verifyBuf;
    if (!readTextFile(tmpPath, verifyBuf) || verifyBuf.empty() ||
        toLower(verifyBuf).find("*kernel") == std::string::npos) {
        sceIoRemove(tmpPath.c_str());
        res.errorMessage = "Verificación *KERNEL fallida; config.txt intacto";
        return res;
    }

    sceIoRemove(activeConfig.c_str());
    if (sceIoRename(tmpPath.c_str(), activeConfig.c_str()) < 0) {
        if (!res.backupPath.empty()) writeTextFile(activeConfig, originalContent);
        sceIoRemove(tmpPath.c_str());
        res.errorMessage = "No se pudo actualizar " + activeConfig;
        return res;
    }

    sceIoSync("ur0:", 0);
    if (usingUx0) sceIoSync("ux0:", 0);

    res.ok = true;
    res.rebootRequired = true;
    res.summary = filename + " instalado en " + targetPath + " (" + secHeader + ")";
    return res;
}

void PluginInstaller::requestSafeReboot() {
    sceIoSync("ur0:", 0);
    sceIoSync("ux0:", 0);
    scePowerRequestColdReset();
}

} // namespace ps5
