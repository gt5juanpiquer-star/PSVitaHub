#pragma once

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <stdlib.h>
#include <string.h>

typedef struct VitaZipFile {
    struct VitaZipFile* next;
    int backedUp;
    int installed;
    char path[512];
} VitaZipFile;

static inline int vita_zip_exists(const char* path) {
    SceIoStat stat;
    return sceIoGetstat(path, &stat) >= 0;
}

/* Restore an interrupted replacement before preparing this archive entry. */
static inline SceUID vita_zip_stage(VitaZipFile** files, const char* path) {
    char staged[544], backup[544];
    const size_t pathLen = strlen(path);
    if (pathLen >= sizeof((*files)->path)) return -1;
    const char* suffix = strrchr(path, '.');
    if (suffix && (strcmp(suffix, ".psvh-part") == 0 || strcmp(suffix, ".psvh-previous") == 0)) return -1;
    for (VitaZipFile* file = *files; file; file = file->next) {
        if (strcmp(file->path, path) == 0) return -1;
    }
    sceClibSnprintf(staged, sizeof(staged), "%s.psvh-part", path);
    sceClibSnprintf(backup, sizeof(backup), "%s.psvh-previous", path);
    if (vita_zip_exists(backup)) {
        const int recovered = vita_zip_exists(path) ? sceIoRemove(backup) : sceIoRename(backup, path);
        if (recovered < 0) return -1;
    }
    if (vita_zip_exists(staged) && sceIoRemove(staged) < 0) return -1;

    VitaZipFile* file = (VitaZipFile*)calloc(1, sizeof(*file));
    if (!file) return -1;
    const SceUID fd = sceIoOpen(staged, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_EXCL, 0666);
    if (fd < 0) {
        free(file);
        return fd;
    }
    memcpy(file->path, path, pathLen + 1);
    file->next = *files;
    *files = file;
    return fd;
}

/* Every entry has been verified before commit. Keep the originals until all
 * replacements succeed, so an ordinary I/O error can roll the archive back. */
static inline int vita_zip_finish(VitaZipFile* files, int valid) {
    int ok = valid;
    char staged[544], backup[544];
    for (VitaZipFile* file = files; ok && file; file = file->next) {
        sceClibSnprintf(staged, sizeof(staged), "%s.psvh-part", file->path);
        sceClibSnprintf(backup, sizeof(backup), "%s.psvh-previous", file->path);
        SceIoStat stat;
        if (vita_zip_exists(backup)) {
            ok = 0;
        } else if (sceIoGetstat(file->path, &stat) >= 0) {
            if (SCE_S_ISDIR(stat.st_mode) || sceIoRename(file->path, backup) < 0) ok = 0;
            else file->backedUp = 1;
        }
        if (ok) {
            file->installed = sceIoRename(staged, file->path) >= 0;
            ok = file->installed;
        }
    }

    while (files) {
        VitaZipFile* file = files;
        files = files->next;
        sceClibSnprintf(staged, sizeof(staged), "%s.psvh-part", file->path);
        sceClibSnprintf(backup, sizeof(backup), "%s.psvh-previous", file->path);
        if (!ok) {
            if (file->installed) sceIoRemove(file->path);
            if (file->backedUp) sceIoRename(backup, file->path);
            sceIoRemove(staged);
        } else if (file->backedUp) {
            sceIoRemove(backup);
        }
        free(file);
    }
    return ok;
}
