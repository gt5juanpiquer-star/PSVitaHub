#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NativeBgdlClient NativeBgdlClient;

NativeBgdlClient* native_bgdl_open(int allowModuleLoad);
int native_bgdl_enqueue(NativeBgdlClient* client, const char* title, const char* url,
                        const char* rifPath, const char* iconPath, int type,
                        uint32_t* taskId, int* serviceResult);

#ifdef __cplusplus
}
#endif
