/*
 * Zero-SceLibc runtime shim for psvitahub_daemon.suprx inside SceShell (*main).
 *
 * CRITICAL PS VITA REQUIREMENT:
 * SceShell does NOT load SceLibc! Any *main plugin linking SceLibc_stub fails to
 * load at boot (0x8002D013). This shim satisfies all string, memory, and FILE*
 * symbols needed by zlib & minizip using ONLY SceLibKernel + SceIofilemgr + SceSysmem.
 */

#include <psp2/io/fcntl.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ==================== Memory & String (SceLibKernel) ==================== */

void* memcpy(void* dst, const void* src, size_t n) {
    return sceClibMemcpy(dst, src, n);
}

void* memmove(void* dst, const void* src, size_t n) {
    return sceClibMemmove(dst, src, n);
}

void* memset(void* dst, int c, size_t n) {
    return sceClibMemset(dst, c, n);
}

int memcmp(const void* a, const void* b, size_t n) {
    return sceClibMemcmp(a, b, n);
}

size_t strlen(const char* s) {
    if (!s) return 0;
    const char* p = s;
    while (*p) ++p;
    return (size_t)(p - s);
}

int strcmp(const char* a, const char* b) {
    return sceClibStrcmp(a, b);
}

int strncmp(const char* a, const char* b, size_t n) {
    return sceClibStrncmp(a, b, n);
}

char* strchr(const char* s, int c) {
    return sceClibStrchr(s, c);
}

char* strrchr(const char* s, int c) {
    return sceClibStrrchr(s, c);
}

char* strstr(const char* hay, const char* needle) {
    return sceClibStrstr(hay, needle);
}

/* ==================== Thread-safe Allocator (SceSysmem) ==================== */

typedef struct {
    SceUID blockUid;
    size_t size;
    uint32_t magic;
    uint32_t pad;
} DaemonAllocHdr;

#define DAEMON_ALLOC_MAGIC 0x56484D4Bu

void* malloc(size_t size) {
    if (size == 0) size = 16;
    size_t total = sizeof(DaemonAllocHdr) + size;
    /* Align up to 4 KB page for sceKernelAllocMemBlock */
    size_t aligned = (total + 0xFFFu) & ~((size_t)0xFFFu);
    SceUID uid = sceKernelAllocMemBlock("VitaHubMem", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, (int)aligned, NULL);
    if (uid < 0) return NULL;
    void* base = NULL;
    if (sceKernelGetMemBlockBase(uid, &base) < 0 || !base) {
        sceKernelFreeMemBlock(uid);
        return NULL;
    }
    DaemonAllocHdr* hdr = (DaemonAllocHdr*)base;
    hdr->blockUid = uid;
    hdr->size = size;
    hdr->magic = DAEMON_ALLOC_MAGIC;
    hdr->pad = 0;
    return (void*)(hdr + 1);
}

void* calloc(size_t nmemb, size_t size) {
    size_t total = nmemb * size;
    void* p = malloc(total);
    if (p) sceClibMemset(p, 0, total);
    return p;
}

void free(void* ptr) {
    if (!ptr) return;
    DaemonAllocHdr* hdr = ((DaemonAllocHdr*)ptr) - 1;
    if (hdr->magic == DAEMON_ALLOC_MAGIC && hdr->blockUid >= 0) {
        SceUID uid = hdr->blockUid;
        hdr->magic = 0;
        sceKernelFreeMemBlock(uid);
    }
}

/* ==================== Minimal FILE* Shim (SceIofilemgr) ==================== */

typedef struct {
    int used;
    SceUID fd;
    int err;
} DaemonFile;

#define MAX_DAEMON_FILES 8
static DaemonFile gFiles[MAX_DAEMON_FILES];
static SceKernelLwMutexWork gFileMtx;
static int gFileMtxReady = 0;

static void file_lock(void) {
    if (!gFileMtxReady) {
        if (sceKernelCreateLwMutex(&gFileMtx, "VitaHubFMtx", 0, 0, NULL) >= 0) {
            gFileMtxReady = 1;
        }
    }
    if (gFileMtxReady) sceKernelLockLwMutex(&gFileMtx, 1, NULL);
}

static void file_unlock(void) {
    if (gFileMtxReady) sceKernelUnlockLwMutex(&gFileMtx, 1);
}

FILE* fopen(const char* path, const char* mode) {
    if (!path || !mode) return NULL;
    int flags = SCE_O_RDONLY;
    if (strchr(mode, 'w')) {
        flags = SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC;
        if (strchr(mode, '+')) flags = SCE_O_RDWR | SCE_O_CREAT | SCE_O_TRUNC;
    } else if (strchr(mode, 'a')) {
        flags = SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND;
        if (strchr(mode, '+')) flags = SCE_O_RDWR | SCE_O_CREAT | SCE_O_APPEND;
    } else if (strchr(mode, '+')) {
        flags = SCE_O_RDWR;
    }

    SceUID fd = sceIoOpen(path, flags, 0666);
    if (fd < 0) return NULL;

    file_lock();
    DaemonFile* slot = NULL;
    for (int i = 0; i < MAX_DAEMON_FILES; ++i) {
        if (!gFiles[i].used) {
            gFiles[i].used = 1;
            gFiles[i].fd = fd;
            gFiles[i].err = 0;
            slot = &gFiles[i];
            break;
        }
    }
    file_unlock();

    if (!slot) {
        sceIoClose(fd);
        return NULL;
    }
    return (FILE*)slot;
}

size_t fread(void* ptr, size_t size, size_t nmemb, FILE* stream) {
    DaemonFile* f = (DaemonFile*)stream;
    if (!f || !f->used || f->fd < 0 || size == 0 || nmemb == 0) return 0;
    size_t want = size * nmemb;
    int n = sceIoRead(f->fd, ptr, (SceSize)want);
    if (n < 0) {
        f->err = 1;
        return 0;
    }
    return (size_t)n / size;
}

size_t fwrite(const void* ptr, size_t size, size_t nmemb, FILE* stream) {
    DaemonFile* f = (DaemonFile*)stream;
    if (!f || !f->used || f->fd < 0 || size == 0 || nmemb == 0) return 0;
    size_t want = size * nmemb;
    int n = sceIoWrite(f->fd, ptr, (SceSize)want);
    if (n < 0) {
        f->err = 1;
        return 0;
    }
    return (size_t)n / size;
}

int fseek(FILE* stream, long offset, int whence) {
    DaemonFile* f = (DaemonFile*)stream;
    if (!f || !f->used || f->fd < 0) return -1;
    int w = SCE_SEEK_SET;
    if (whence == SEEK_CUR) w = SCE_SEEK_CUR;
    else if (whence == SEEK_END) w = SCE_SEEK_END;
    SceOff r = sceIoLseek(f->fd, (SceOff)offset, w);
    if (r < 0) {
        f->err = 1;
        return -1;
    }
    return 0;
}

int fseeko(FILE* stream, off_t offset, int whence) {
    DaemonFile* f = (DaemonFile*)stream;
    if (!f || !f->used || f->fd < 0) return -1;
    int w = SCE_SEEK_SET;
    if (whence == SEEK_CUR) w = SCE_SEEK_CUR;
    else if (whence == SEEK_END) w = SCE_SEEK_END;
    SceOff r = sceIoLseek(f->fd, (SceOff)offset, w);
    if (r < 0) {
        f->err = 1;
        return -1;
    }
    return 0;
}

long ftell(FILE* stream) {
    DaemonFile* f = (DaemonFile*)stream;
    if (!f || !f->used || f->fd < 0) return -1L;
    SceOff r = sceIoLseek(f->fd, 0, SCE_SEEK_CUR);
    return (r < 0) ? -1L : (long)r;
}

off_t ftello(FILE* stream) {
    DaemonFile* f = (DaemonFile*)stream;
    if (!f || !f->used || f->fd < 0) return (off_t)-1;
    SceOff r = sceIoLseek(f->fd, 0, SCE_SEEK_CUR);
    return (r < 0) ? (off_t)-1 : (off_t)r;
}

int fflush(FILE* stream) {
    (void)stream;
    return 0;
}

#undef ferror
int ferror(FILE* stream) {
    DaemonFile* f = (DaemonFile*)stream;
    return (!f || !f->used) ? 1 : f->err;
}

int fclose(FILE* stream) {
    DaemonFile* f = (DaemonFile*)stream;
    if (!f || !f->used) return -1;
    SceUID fd = f->fd;
    file_lock();
    f->fd = -1;
    f->used = 0;
    f->err = 0;
    file_unlock();
    if (fd >= 0) sceIoClose(fd);
    return 0;
}
