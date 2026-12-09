#include "common/native_bgdl.h"

#include <psp2/kernel/clib.h>
#include <psp2/kernel/modulemgr.h>
#include <stdint.h>
#include <stdlib.h>
#include <taihen.h>

// Native SceShellSvc IPMI SceDownload structs (aligned with PKGj / PSVitaAlive)
typedef struct IpmiDownloadParam {
    int type[2];
    char unk_0x08[0x68];
    char url[0x800];
    char icon_path[0x100];
    char title[0x33A];
    char license_path[0x100];
    char unk_0xDAA[0x16];
} IpmiDownloadParam;

typedef struct SceIpmiDownloadParam {
    union {
        struct {
            uint32_t* ptr_to_dc0_ptr;
            uint32_t* ptr_to_2e0_ptr;
            uint32_t unk_1;
            uint32_t unk_2;
            uint32_t unk_3;
            IpmiDownloadParam* addr_DC0;
            uint32_t sizeDC0;
        } init;
        struct {
            int32_t* result;
            uint32_t unk_2;
            uint32_t unk_3;
            uint32_t unk_4;
            uint32_t unk_5;
            uint32_t unk_6;
            uint32_t unk_7;
        } state;
    };
    void* addr_2E0;
    uint32_t size2E0;
    uint32_t unk_4;
    uint32_t* pBgdlId;
    uint32_t unk_5;
    int32_t* result;
    uint32_t unk_4_2;
    uint32_t shell_func_8;
} SceIpmiDownloadParam;

typedef struct ShellSvcInitStruct {
    uint32_t unk_0;
    char name[0x10];
    void* unk_ptr;
    uint32_t unk_1;
    uint32_t size1;
    uint32_t size2;
    uint32_t unk_2;
    uint32_t unk_3;
    uint32_t unk_4;
    uint32_t unk_5;
    char padding[0x84];
    uint32_t unk_7;
    uint32_t unk_8;
    void* unk_ptr_2;
    char padding2[0x88];
} ShellSvcInitStruct;

typedef struct SceDownloadClassHeader {
    uint32_t unk0;
    uint32_t unk1;
    uint32_t unk2;
    uint32_t** func_table;
    uint32_t unk3;
    uint32_t* bufC4;
    uint32_t* buf10000;
} SceDownloadClassHeader;

typedef int (*DownloadInit)(uint32_t**, void*, int, ShellSvcInitStruct*, int);
typedef int (*DownloadChangeState)(uint32_t**, int, void*, int, SceIpmiDownloadParam);
typedef int (*DownloadContextSize)(const char*, int);
typedef int (*DownloadCreate)(uint32_t***, const char*, SceDownloadClassHeader*, uint32_t*);

struct NativeBgdlClient {
    ShellSvcInitStruct init;
    SceDownloadClassHeader header;
    uint32_t context[0xC4 / sizeof(uint32_t)];
    uint32_t work[0x1000 / sizeof(uint32_t)];
    DownloadChangeState changeState;
};

typedef struct {
    IpmiDownloadParam download;
    uint32_t commit[0x2E0 / sizeof(uint32_t)];
} DownloadRequest;

_Static_assert(sizeof(IpmiDownloadParam) == 0xDC0, "SceDownload payload size");

static int resolve_download_exports(DownloadContextSize* contextSize, DownloadCreate* create) {
    return taiGetModuleExportFunc("SceShellSvc", 0xF4E34EDB, 0x4E255C31,
                                  (uintptr_t*)contextSize) >= 0 &&
           taiGetModuleExportFunc("SceShellSvc", 0xF4E34EDB, 0xB282B430,
                                  (uintptr_t*)create) >= 0 &&
           *contextSize && *create;
}

NativeBgdlClient* native_bgdl_open(int allowModuleLoad) {
    DownloadContextSize contextSize = NULL;
    DownloadCreate create = NULL;
    if (!resolve_download_exports(&contextSize, &create)) {
        if (!allowModuleLoad) return NULL;
        if (sceKernelLoadStartModule("vs0:sys/external/libshellsvc.suprx", 0, NULL, 0, NULL, NULL) < 0) {
            sceKernelLoadStartModule("vs0:/sys/external/libshellsvc.suprx", 0, NULL, 0, NULL, NULL);
        }
        if (!resolve_download_exports(&contextSize, &create)) return NULL;
    }

    NativeBgdlClient* client = (NativeBgdlClient*)malloc(sizeof(*client));
    if (!client) return NULL;
    sceClibMemset(client, 0, sizeof(*client));
    sceClibSnprintf(client->init.name, sizeof(client->init.name), "SceDownload");
    client->init.unk_1 = 1;
    client->init.size1 = client->init.size2 = 0x1E00;
    client->init.unk_2 = 1;
    client->init.unk_3 = client->init.unk_4 = 0x0F00;
    client->init.unk_5 = 1;
    client->init.unk_7 = 2;
    client->init.unk_8 = UINT32_MAX;
    client->header.bufC4 = client->context;
    client->header.buf10000 = client->work;

    if (contextSize(client->init.name, 0x1E00) != sizeof(client->context) ||
        create(&client->header.func_table, client->init.name, &client->header, client->work) != 0 ||
        !client->header.func_table || !*client->header.func_table) {
        free(client);
        return NULL;
    }

    uint32_t** table = client->header.func_table;
    DownloadInit init = (DownloadInit)(uintptr_t)(*table)[1];
    client->changeState = (DownloadChangeState)(uintptr_t)(*table)[5];
    if (!init || !client->changeState || init(table, *table, 0x14, &client->init, 2) != 0) {
        free(client);
        return NULL;
    }
    return client;
}

int native_bgdl_enqueue(NativeBgdlClient* client, const char* title, const char* url,
                        const char* rifPath, const char* iconPath, int type,
                        uint32_t* taskId, int* serviceResult) {
    *taskId = UINT32_MAX;
    *serviceResult = 0;
    DownloadRequest* request = (DownloadRequest*)malloc(sizeof(*request));
    if (!request) return -1;
    sceClibMemset(request, 0, sizeof(*request));

    IpmiDownloadParam* data = &request->download;
    data->type[0] = data->type[1] = type;
    sceClibSnprintf(data->url, sizeof(data->url), "%s", url);
    sceClibSnprintf(data->icon_path, sizeof(data->icon_path), "%s", iconPath);
    sceClibSnprintf(data->title, sizeof(data->title), "%s", title);
    if (rifPath) sceClibSnprintf(data->license_path, sizeof(data->license_path), "%s", rifPath);

    int32_t result = 0;
    uint32_t id = 1;
    uint32_t** table = client->header.func_table;
    SceIpmiDownloadParam params;
    sceClibMemset(&params, 0, sizeof(params));
    params.init.ptr_to_dc0_ptr = (uint32_t*)&params.init.addr_DC0;
    params.init.ptr_to_2e0_ptr = (uint32_t*)&params.addr_2E0;
    params.init.unk_1 = 2;
    params.init.unk_2 = UINT32_MAX;
    params.init.sizeDC0 = sizeof(request->download);
    params.init.addr_DC0 = data;
    params.addr_2E0 = request->commit;
    params.size2E0 = sizeof(request->commit);
    params.pBgdlId = &id;
    params.unk_5 = 4;
    params.result = &result;
    params.shell_func_8 = (*table)[8];
    int rc = client->changeState(table, 0x12340012, params.init.ptr_to_dc0_ptr, 1, params);
    if (rc < 0 || result < 0 || (int32_t)id < 0) {
        *serviceResult = result;
        free(request);
        return rc < 0 ? rc : -1;
    }

    result = 0;
    sceClibMemset(&params, 0, sizeof(params));
    params.state.result = &result;
    params.state.unk_4 = 1;
    params.state.unk_7 = 0x00000A0A;
    rc = client->changeState(table, 0x12340007, NULL, 0, params);
    free(request);
    *serviceResult = result;
    if (rc < 0 || result < 0) return rc < 0 ? rc : -1;
    *taskId = id;
    return 0;
}
