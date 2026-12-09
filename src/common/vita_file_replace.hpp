#pragma once

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <string>

namespace ps5 {

// Keep the old file until the new one is in place on filesystems that cannot rename over it.
inline bool replaceVitaFile(const std::string& staged, const std::string& target) {
    if (sceIoRename(staged.c_str(), target.c_str()) >= 0) return true;
    const std::string backup = target + ".previous";
    SceIoStat st{};
    if (sceIoGetstat(backup.c_str(), &st) >= 0) return false;
    if (sceIoRename(target.c_str(), backup.c_str()) < 0) return false;
    if (sceIoRename(staged.c_str(), target.c_str()) >= 0) {
        sceIoRemove(backup.c_str());
        return true;
    }
    sceIoRename(backup.c_str(), target.c_str());
    return false;
}

} // namespace ps5
