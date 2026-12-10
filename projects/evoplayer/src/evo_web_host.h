/* BrowserPS5's WebProcess inside EVO's title (evo_web_host.c). */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Step 3a: loads the engine's libraries when the trigger file is there. */
void evo_web_host_probe(void);

/* The UIProcess's meeting line to a connected IPC end in the title, or -1. */
int evo_web_host_endpoint_from_line(const char *line);

/* EVO's close, before the GPU drain: parks every thread of the in-title
 * WebProcess (nothing when none runs). Returns how many were stopped. */
int evo_web_host_freeze(void);

#ifdef __cplusplus
}
#endif
