#include "system/self_updater.hpp"
#include "common/logger.hpp"
#include "common/version.hpp"
#include "system/boot_log.hpp"
#include "system/head_template.hpp"
#include "system/i18n.hpp"
#include "system/reboot_tracker.hpp"

#include <curl/curl.h>
#include <openssl/sha.h>
#include <psp2/appmgr.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/promoterutil.h>
#include <psp2/sysmodule.h>

#include "json.hpp"
#include "unzip.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <vector>

namespace ps5 {

namespace {

using Json = nlohmann::json;

void parseSemverTuple(const std::string& raw, int out[3]) {
    out[0] = out[1] = out[2] = 0;
    size_t i = 0;
    while (i < raw.size() && !std::isdigit(static_cast<unsigned char>(raw[i]))) ++i;
    for (int part = 0; part < 3 && i < raw.size(); ++part) {
        int val = 0;
        while (i < raw.size() && std::isdigit(static_cast<unsigned char>(raw[i]))) {
            val = val * 10 + (raw[i] - '0');
            ++i;
        }
        out[part] = val;
        if (i < raw.size() && raw[i] == '.') ++i;
    }
}

void makeDirs(const std::string& path) {
    std::string cur;
    for (size_t i = 0; i < path.size(); ++i) {
        cur.push_back(path[i]);
        if (path[i] == '/' && cur.size() > 4) sceIoMkdir(cur.c_str(), 0777);
    }
    if (!cur.empty()) sceIoMkdir(cur.c_str(), 0777);
}

void removeTree(const std::string& path) {
    SceIoStat st{};
    if (sceIoGetstat(path.c_str(), &st) < 0) return;
    if (!SCE_S_ISDIR(st.st_mode)) {
        sceIoRemove(path.c_str());
        return;
    }
    SceUID dfd = sceIoDopen(path.c_str());
    if (dfd >= 0) {
        SceIoDirent ent{};
        while (sceIoDread(dfd, &ent) > 0) {
            if (std::strcmp(ent.d_name, ".") == 0 || std::strcmp(ent.d_name, "..") == 0) continue;
            removeTree(path + "/" + ent.d_name);
        }
        sceIoDclose(dfd);
    }
    sceIoRmdir(path.c_str());
}

void fpkgHmacUpdate(const uint8_t* data, size_t len, uint8_t out[16]) {
    SHA_CTX ctx;
    uint8_t sha1[20], buf[64];
    SHA1_Init(&ctx);
    SHA1_Update(&ctx, data, len);
    SHA1_Final(sha1, &ctx);

    std::memset(buf, 0, sizeof(buf));
    std::memcpy(&buf[0], &sha1[4], 8);
    std::memcpy(&buf[8], &sha1[4], 8);
    std::memcpy(&buf[16], &sha1[12], 4);
    buf[20] = sha1[16]; buf[21] = sha1[1]; buf[22] = sha1[2]; buf[23] = sha1[3];
    std::memcpy(&buf[24], &buf[16], 8);

    SHA1_Init(&ctx);
    SHA1_Update(&ctx, buf, sizeof(buf));
    SHA1_Final(sha1, &ctx);
    std::memcpy(out, sha1, 16);
}

bool buildUpdateHeadBin(const std::string& stageDir) {
    const std::string sfoPath = stageDir + "/sce_sys/param.sfo";
    SceUID fd = sceIoOpen(sfoPath.c_str(), SCE_O_RDONLY, 0);
    if (fd < 0) return false;
    SceIoStat st{};
    if (sceIoGetstat(sfoPath.c_str(), &st) < 0 || st.st_size < 0x14 || st.st_size > 64 * 1024) {
        sceIoClose(fd);
        return false;
    }
    std::vector<uint8_t> sfo(static_cast<size_t>(st.st_size));
    int rd = sceIoRead(fd, sfo.data(), static_cast<SceSize>(sfo.size()));
    sceIoClose(fd);
    if (rd != static_cast<int>(sfo.size())) return false;

    std::string titleId = "PSVITAHUB";
    auto rdLE16 = [&](size_t off) -> uint16_t {
        return static_cast<uint16_t>(sfo[off]) | static_cast<uint16_t>(sfo[off + 1] << 8);
    };
    auto rdLE32 = [&](size_t off) -> uint32_t {
        return static_cast<uint32_t>(sfo[off]) | (static_cast<uint32_t>(sfo[off + 1]) << 8) |
               (static_cast<uint32_t>(sfo[off + 2]) << 16) | (static_cast<uint32_t>(sfo[off + 3]) << 24);
    };
    if (std::memcmp(sfo.data(), "\0PSF", 4) == 0) {
        uint32_t keyOff = rdLE32(8), dataOff = rdLE32(12), count = rdLE32(16);
        for (uint32_t i = 0; i < count && 0x14 + (i + 1) * 16 <= sfo.size(); ++i) {
            size_t e = 0x14 + i * 16;
            uint16_t k = rdLE16(e);
            uint32_t dlen = rdLE32(e + 4), doff = rdLE32(e + 12);
            if (keyOff + k < sfo.size() && dataOff + doff + dlen <= sfo.size()) {
                if (std::strcmp(reinterpret_cast<const char*>(&sfo[keyOff + k]), "TITLE_ID") == 0) {
                    std::string v(reinterpret_cast<const char*>(&sfo[dataOff + doff]), dlen);
                    while (!v.empty() && v.back() == '\0') v.pop_back();
                    if (!v.empty()) titleId = v;
                    break;
                }
            }
        }
    }

    std::string contentId = "IV0000-" + titleId + "_00-0000000000000000";
    contentId.resize(36, '0');

    std::vector<uint8_t> head(head_template::data, head_template::data + head_template::size);
    std::memcpy(&head[0x30], contentId.data(), 36);
    uint8_t hmac[16];
    fpkgHmacUpdate(&head[0x00], 0x100, hmac);
    std::memcpy(&head[0x100], hmac, 16);
    fpkgHmacUpdate(&head[0x190], 0x280, hmac);
    std::memcpy(&head[0x410], hmac, 16);

    makeDirs(stageDir + "/sce_sys/package");
    const std::string headPath = stageDir + "/sce_sys/package/head.bin";
    SceUID outFd = sceIoOpen(headPath.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (outFd < 0) return false;
    int wr = sceIoWrite(outFd, head.data(), static_cast<SceSize>(head.size()));
    sceIoClose(outFd);
    return wr == static_cast<int>(head.size());
}

size_t curlWriteStrCb(void* ptr, size_t size, size_t nmemb, void* ud) {
    auto* str = static_cast<std::string*>(ud);
    const size_t tot = size * nmemb;
    if (!str || str->size() + tot > 512 * 1024) return 0;
    str->append(static_cast<const char*>(ptr), tot);
    return tot;
}

} // namespace

SelfUpdater::~SelfUpdater() {
    shutdown();
}

bool SelfUpdater::isRemoteVersionNewer(const std::string& remoteTag) {
    int rem[3] = {0, 0, 0};
    parseSemverTuple(remoteTag, rem);
    const int cur[3] = {APP_VERSION_MAJOR, APP_VERSION_MINOR, APP_VERSION_PATCH};
    for (int i = 0; i < 3; ++i) {
        if (rem[i] != cur[i]) return rem[i] > cur[i];
    }
    return false;
}

SelfUpdateStatus SelfUpdater::status() const {
    VitaLockGuard lock(mutex_);
    return status_;
}

void SelfUpdater::joinFinishedThreads() {
    if (checkThreadId_ >= 0 && !checkRunning_.load()) {
        SceUInt to = 200000;
        sceKernelWaitThreadEnd(checkThreadId_, nullptr, &to);
        sceKernelDeleteThread(checkThreadId_);
        checkThreadId_ = -1;
    }
    if (installThreadId_ >= 0 && !installRunning_.load()) {
        SceUInt to = 200000;
        sceKernelWaitThreadEnd(installThreadId_, nullptr, &to);
        sceKernelDeleteThread(installThreadId_);
        installThreadId_ = -1;
    }
}

void SelfUpdater::shutdown() {
    stopRequested_ = true;
    if (checkThreadId_ >= 0) {
        sceKernelWaitThreadEnd(checkThreadId_, nullptr, nullptr);
        sceKernelDeleteThread(checkThreadId_);
        checkThreadId_ = -1;
    }
    if (installThreadId_ >= 0) {
        sceKernelWaitThreadEnd(installThreadId_, nullptr, nullptr);
        sceKernelDeleteThread(installThreadId_);
        installThreadId_ = -1;
    }
}

void SelfUpdater::checkAsync() {
    if (checkRunning_.load() || installRunning_.load()) return;
    joinFinishedThreads();

    {
        VitaLockGuard lock(mutex_);
        status_.state = SelfUpdateState::Checking;
        status_.statusText = I18n::tr("Comprobando actualizaciones de PS Vita Hub...",
                                      "Checking for PS Vita Hub updates...");
    }

    stopRequested_ = false;
    checkRunning_ = true;
    SelfUpdater* self = this;
    checkThreadId_ = sceKernelCreateThread(
        "VitaHubUpdChk",
        checkThreadEntry,
        0x10000100,
        0x20000, // 128 KB stack for HTTPS TLS + JSON
        0,
        0,
        nullptr
    );
    if (checkThreadId_ >= 0) {
        sceKernelStartThread(checkThreadId_, sizeof(self), &self);
    } else {
        checkRunning_ = false;
    }
}

bool SelfUpdater::startInstallAsync() {
    if (installRunning_.load()) return false;
    {
        VitaLockGuard lock(mutex_);
        if (status_.downloadUrl.empty()) return false;
        status_.state = SelfUpdateState::Downloading;
        status_.progressPct = 1;
        status_.statusText = I18n::tr("Descargando actualización...", "Downloading update...");
    }

    joinFinishedThreads();
    stopRequested_ = false;
    installRunning_ = true;
    SelfUpdater* self = this;
    installThreadId_ = sceKernelCreateThread(
        "VitaHubUpdInst",
        installThreadEntry,
        0x10000100,
        0x28000, // 160 KB stack for HTTPS + minizip + PromoterUtil
        0,
        0,
        nullptr
    );
    if (installThreadId_ >= 0) {
        sceKernelStartThread(installThreadId_, sizeof(self), &self);
        return true;
    }
    installRunning_ = false;
    return false;
}

int SelfUpdater::checkThreadEntry(SceSize args, void* argp) {
    (void)args;
    if (!argp) return 0;
    auto* self = *static_cast<SelfUpdater**>(argp);
    if (self) self->runCheck();
    return 0;
}

int SelfUpdater::installThreadEntry(SceSize args, void* argp) {
    (void)args;
    if (!argp) return 0;
    auto* self = *static_cast<SelfUpdater**>(argp);
    if (self) self->runDownloadAndInstall();
    return 0;
}

void SelfUpdater::runCheck() {
    std::string body;
    long httpCode = 0;
    CURL* curl = curl_easy_init();
    if (curl) {
        struct curl_slist* hdrs = nullptr;
        hdrs = curl_slist_append(hdrs, "Accept: application/vnd.github+json");
        curl_easy_setopt(curl, CURLOPT_URL, UPDATE_REPO_API);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "PSVitaHub/" APP_VERSION_STR);
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &stopRequested_);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
            +[](void* flag, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
                return static_cast<const std::atomic<bool>*>(flag)->load();
            });
        curl_easy_setopt(curl, CURLOPT_CAINFO, "app0:assets/certs/roots.pem");
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "https");
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteStrCb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
        CURLcode res = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
        curl_slist_free_all(hdrs);
        curl_easy_cleanup(curl);

        if (res == CURLE_OK && httpCode == 200 && !body.empty()) {
            try {
                Json j = Json::parse(body);
                const std::string tag = j.value("tag_name", "");
                const std::string notes = j.value("body", "");
                std::string vpkUrl;
                uint64_t vpkSize = 0;
                std::string vpkDigest;

                if (j.contains("assets") && j["assets"].is_array()) {
                    for (const auto& a : j["assets"]) {
                        if (!a.is_object()) continue;
                        std::string name = a.value("name", "");
                        std::string low = name;
                        for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                        if (low.size() >= 4 && low.compare(low.size() - 4, 4, ".vpk") == 0) {
                            vpkUrl = a.value("browser_download_url", "");
                            vpkSize = a.value("size", static_cast<uint64_t>(0));
                            if (a.contains("digest") && a["digest"].is_string()) vpkDigest = a["digest"].get<std::string>();
                            break;
                        }
                    }
                }

                VitaLockGuard lock(mutex_);
                if (!tag.empty() && !vpkUrl.empty() && isRemoteVersionNewer(tag)) {
                    status_.state = SelfUpdateState::UpdateAvailable;
                    status_.latestVersion = tag;
                    status_.releaseNotes = (notes.size() > 240) ? notes.substr(0, 240) : notes;
                    status_.downloadUrl = vpkUrl;
                    status_.assetSizeBytes = vpkSize;
                    status_.assetDigest = vpkDigest;
                    status_.statusText = std::string(I18n::tr("Nueva versión disponible: ", "New version available: ")) + tag;
                    BootLog::logf("SelfUpdater: update available %s (cur %s) -> %s",
                                  tag.c_str(), APP_VERSION_STR, vpkUrl.c_str());
                } else {
                    status_.state = SelfUpdateState::UpToDate;
                    status_.latestVersion = tag.empty() ? APP_VERSION_STR : tag;
                    status_.statusText = I18n::tr("PS Vita Hub está actualizado (v" APP_VERSION_STR ")",
                                                  "PS Vita Hub is up to date (v" APP_VERSION_STR ")");
                    BootLog::logf("SelfUpdater: up to date (cur=%s remote=%s)",
                                  APP_VERSION_STR, tag.c_str());
                }
                checkRunning_ = false;
                return;
            } catch (...) {}
        }
    }

    VitaLockGuard lock(mutex_);
    status_.state = SelfUpdateState::UpToDate;
    status_.statusText = I18n::tr("Versión actual v" APP_VERSION_STR, "Current version v" APP_VERSION_STR);
    BootLog::logf("SelfUpdater: check finished (http=%ld, cur=%s)", httpCode, APP_VERSION_STR);
    checkRunning_ = false;
}

void SelfUpdater::runDownloadAndInstall() {
    std::string url;
    uint64_t expectedSize = 0;
    std::string expectedDigest;
    {
        VitaLockGuard lock(mutex_);
        url = status_.downloadUrl;
        expectedSize = status_.assetSizeBytes;
        expectedDigest = status_.assetDigest;
    }

    makeDirs("ux0:data/PSVitaHub/tmp");
    const std::string vpkPath = "ux0:data/PSVitaHub/tmp/psvitahub_update.vpk";
    const std::string stageDir = "ux0:data/psvitahub_update";
    sceIoRemove(vpkPath.c_str());

    SceUID fd = sceIoOpen(vpkPath.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) {
        VitaLockGuard lock(mutex_);
        status_.state = SelfUpdateState::Error;
        status_.statusText = I18n::tr("No se pudo crear archivo de actualización", "Cannot create update file");
        installRunning_ = false;
        return;
    }

    struct DlCtx {
        SelfUpdater* self;
        SceUID fd;
        uint64_t got;
        uint64_t expected;
        bool ok;
        SHA256_CTX sha;
    } ctx{this, fd, 0, expectedSize, true, {}};
    SHA256_Init(&ctx.sha);

    auto wrCb = +[](void* ptr, size_t sz, size_t nm, void* ud) -> size_t {
        auto* c = static_cast<DlCtx*>(ud);
        const size_t tot = sz * nm;
        if (!c || c->fd < 0 || c->self->stopRequested_.load()) {
            if (c) c->ok = false;
            return 0;
        }
        if (sceIoWrite(c->fd, ptr, static_cast<SceSize>(tot)) != static_cast<int>(tot)) {
            c->ok = false;
            return 0;
        }
        SHA256_Update(&c->sha, ptr, tot);
        c->got += tot;
        if (c->expected > 0) {
            int pct = static_cast<int>((c->got * 70ULL) / c->expected);
            VitaLockGuard lock(c->self->mutex_);
            c->self->status_.progressPct = std::max(1, std::min(70, pct));
        }
        return tot;
    };

    CURL* curl = curl_easy_init();
    CURLcode res = CURLE_FAILED_INIT;
    long httpCode = 0;
    if (curl) {
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "PSVitaHub/" APP_VERSION_STR);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 6L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 12L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &stopRequested_);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
            +[](void* flag, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
                return static_cast<const std::atomic<bool>*>(flag)->load();
            });
        curl_easy_setopt(curl, CURLOPT_CAINFO, "app0:assets/certs/roots.pem");
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "https");
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, wrCb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
        res = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
        curl_easy_cleanup(curl);
    }
    sceIoClose(fd);

    unsigned char hash[SHA256_DIGEST_LENGTH];
    SHA256_Final(hash, &ctx.sha);
    std::string measuredDigest = "sha256:";
    static const char digits[] = "0123456789abcdef";
    for (unsigned char byte : hash) {
        measuredDigest.push_back(digits[byte >> 4]);
        measuredDigest.push_back(digits[byte & 15]);
    }
    if (res != CURLE_OK || !ctx.ok || httpCode < 200 || httpCode >= 300 || ctx.got == 0 ||
        (expectedSize && ctx.got != expectedSize) ||
        (!expectedDigest.empty() && measuredDigest != expectedDigest)) {
        sceIoRemove(vpkPath.c_str());
        VitaLockGuard lock(mutex_);
        status_.state = SelfUpdateState::Error;
        status_.statusText = I18n::tr("Error descargando la actualización", "Update download failed");
        installRunning_ = false;
        return;
    }

    {
        VitaLockGuard lock(mutex_);
        status_.state = SelfUpdateState::Installing;
        status_.progressPct = 72;
        status_.statusText = I18n::tr("Extrayendo actualización...", "Extracting update...");
    }

    // Sync updated psvitahub_daemon.suprx into ur0:tai/ BEFORE staging? No, clean stageDir first!
    removeTree(stageDir);
    makeDirs(stageDir);

    unzFile uf = unzOpen(vpkPath.c_str());
    bool extractOk = false;
    if (uf) {
        unz_global_info gi{};
        if (unzGetGlobalInfo(uf, &gi) == UNZ_OK && gi.number_entry > 0 && unzGoToFirstFile(uf) == UNZ_OK) {
            extractOk = true;
            std::vector<uint8_t> ioBuf(32 * 1024);
            for (uLong i = 0; i < gi.number_entry && extractOk; ++i) {
                char fn[256];
                unz_file_info fi{};
                if (unzGetCurrentFileInfo(uf, &fi, fn, sizeof(fn) - 1, nullptr, 0, nullptr, 0) != UNZ_OK) {
                    extractOk = false;
                    break;
                }
                fn[sizeof(fn) - 1] = '\0';
                std::string rel(fn);
                if (fi.size_filename >= sizeof(fn) - 1 || rel.empty() || rel.front() == '/' ||
                    rel.find("..") != std::string::npos || rel.find('\\') != std::string::npos ||
                    rel.find(':') != std::string::npos) {
                    extractOk = false;
                    break;
                }
                if (rel.find("..") == std::string::npos && !rel.empty()) {
                    const std::string full = stageDir + "/" + rel;
                    if (rel.back() == '/') {
                        makeDirs(full);
                    } else {
                        auto sl = full.find_last_of('/');
                        if (sl != std::string::npos) makeDirs(full.substr(0, sl));
                        if (unzOpenCurrentFile(uf) == UNZ_OK) {
                            SceUID outFd = sceIoOpen(full.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
                            if (outFd >= 0) {
                                int n = 0;
                                while ((n = unzReadCurrentFile(uf, ioBuf.data(), static_cast<unsigned>(ioBuf.size()))) > 0) {
                                    if (sceIoWrite(outFd, ioBuf.data(), static_cast<SceSize>(n)) != n) {
                                        extractOk = false;
                                        break;
                                    }
                                }
                                const int closeResult = sceIoClose(outFd);
                                if (n < 0 || closeResult < 0) extractOk = false;
                            } else {
                                extractOk = false;
                            }
                            if (unzCloseCurrentFile(uf) != UNZ_OK) extractOk = false;
                        } else {
                            extractOk = false;
                        }
                    }
                }
                if (gi.number_entry > 0) {
                    VitaLockGuard lock(mutex_);
                    status_.progressPct = 72 + static_cast<int>((i * 18ULL) / gi.number_entry);
                }
                if (i + 1 < gi.number_entry && unzGoToNextFile(uf) != UNZ_OK) extractOk = false;
            }
        }
        unzClose(uf);
    }
    sceIoRemove(vpkPath.c_str());

    if (!extractOk || !buildUpdateHeadBin(stageDir)) {
        removeTree(stageDir);
        VitaLockGuard lock(mutex_);
        status_.state = SelfUpdateState::Error;
        status_.statusText = I18n::tr("Error preparando paquete VPK", "Failed preparing VPK package");
        installRunning_ = false;
        return;
    }

    {
        VitaLockGuard lock(mutex_);
        status_.progressPct = 92;
        status_.statusText = I18n::tr("Instalando nueva versión...", "Installing new version...");
    }

    bool pafLoaded = false, promLoaded = false, promoted = false;
    if (sceSysmoduleIsLoadedInternal(SCE_SYSMODULE_INTERNAL_PAF) < 0) {
        uint32_t ptr[0x100] = {0};
        ptr[1] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&ptr[0]));
        uint32_t argp[] = {0x400000u, 0xEA60u, 0x40000u, 0u, 0u};
        if (sceSysmoduleLoadModuleInternalWithArg(SCE_SYSMODULE_INTERNAL_PAF, sizeof(argp), argp,
                                                  reinterpret_cast<SceSysmoduleOpt*>(ptr)) >= 0) {
            pafLoaded = true;
        }
    }
    if (sceSysmoduleIsLoadedInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL) < 0) {
        if (sceSysmoduleLoadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL) >= 0) promLoaded = true;
    }

    if (scePromoterUtilityInit() >= 0) {
        if (scePromoterUtilityPromotePkgWithRif(stageDir.c_str(), 1) >= 0) {
            int st = 1, res = 0, polls = 0;
            while (polls < 4000) {
                st = 0;
                if (scePromoterUtilityGetState(&st) < 0 || st == 0) break;
                sceKernelDelayThread(15 * 1000);
                ++polls;
            }
            if (scePromoterUtilityGetResult(&res) >= 0 && res == 0) promoted = true;
        }
        scePromoterUtilityExit();
    }
    if (promLoaded) sceSysmoduleUnloadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL);
    if (pafLoaded) {
        SceSysmoduleOpt opt{};
        sceSysmoduleUnloadModuleInternalWithArg(SCE_SYSMODULE_INTERNAL_PAF, 0, nullptr, &opt);
    }
    // Sync updated psvitahub_daemon.suprx into ur0:tai/ before cleaning stageDir so RebootTracker flags a 1-time reboot
    if (promoted) {
        const std::string stagedDaemon = stageDir + "/plugins/psvitahub_daemon.suprx";
        SceIoStat stSrc{}, stDst{};
        if (sceIoGetstat(stagedDaemon.c_str(), &stSrc) >= 0 && stSrc.st_size > 0 &&
            sceIoGetstat(RebootTracker::kInstalledDaemonPath, &stDst) >= 0) {
            SceUID in = sceIoOpen(stagedDaemon.c_str(), SCE_O_RDONLY, 0);
            if (in >= 0) {
                const std::string tmp = std::string(RebootTracker::kInstalledDaemonPath) + ".tmp";
                SceUID out = sceIoOpen(tmp.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
                if (out >= 0) {
                    std::vector<uint8_t> cpBuf(16 * 1024);
                    bool cpOk = true;
                    SceOff done = 0;
                    while (true) {
                        int n = sceIoRead(in, cpBuf.data(), static_cast<SceSize>(cpBuf.size()));
                        if (n < 0) { cpOk = false; break; }
                        if (n == 0) break;
                        if (sceIoWrite(out, cpBuf.data(), static_cast<SceSize>(n)) != n) { cpOk = false; break; }
                        done += n;
                    }
                    sceIoClose(out);
                    if (cpOk && done == stSrc.st_size) {
                        if (replaceVitaFile(tmp, RebootTracker::kInstalledDaemonPath)) {
                            sceIoSync("ur0:", 0);
                            RebootTracker::markModuleUpdated("psvitahub_daemon.suprx");
                        } else {
                            sceIoRemove(tmp.c_str());
                        }
                    } else {
                        sceIoRemove(tmp.c_str());
                    }
                }
                sceIoClose(in);
            }
        }
    }
    removeTree(stageDir);

    if (promoted) {
        {
            VitaLockGuard lock(mutex_);
            status_.state = SelfUpdateState::Installed;
            status_.progressPct = 100;
            status_.statusText = I18n::tr("¡Actualizado! Reiniciando PS Vita Hub...",
                                          "Updated! Relaunching PS Vita Hub...");
        }
        sceKernelDelayThread(1200 * 1000);
        sceAppMgrLoadExec("app0:eboot.bin", nullptr, nullptr);
    } else {
        VitaLockGuard lock(mutex_);
        status_.state = SelfUpdateState::Error;
        status_.statusText = I18n::tr("Error instalando actualización en LiveArea", "LiveArea install failed");
    }
    installRunning_ = false;
}

} // namespace ps5
