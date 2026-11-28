#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#define PSVITAHUB_DEBUG_LOG_PATH "ux0:data/PSVitaHub/debug.log"

// Thread-safe debug logger shared by PSVitaHub.self ([APP]/[PROXY]) and psvitahub_daemon.suprx ([DAEMON]).
// Opens ux0:data/PSVitaHub/debug.log in append mode, writes timestamp + tag + formatted message,
// flushes and closes immediately on every line so no diagnostic data is lost on hangs or crashes.
void log_debug(const char* tag, const char* fmt, ...);

#ifdef __cplusplus
}
#endif
