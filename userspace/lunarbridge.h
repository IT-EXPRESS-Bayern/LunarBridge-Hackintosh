// SPDX-License-Identifier: GPL-3.0-only
// Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
// Minimal user-space runtime for the LunarBridge user client: one shared
// buffer per connection, the GuC bring-up upload and synchronous batch
// submission on the render or compute queue. Calls return an IOReturn.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    LB_SELECTOR_ALLOCATE = 1,
    LB_SELECTOR_SUBMIT_RENDER = 4,   // LBSubmit
    LB_SELECTOR_LOAD_GUC = 10,       // LBLoadGuCFirmware
    LB_SELECTOR_SUBMIT_COMPUTE = 11  // LBSubmitCompute
};
// The kext binds the buffer at this GPU address for every submission.
#define LB_CLIENT_GPU_VA 0x100100000ull
#define LB_CLIENT_MAX_BYTES (1024ull * 1024ull)
// kIOReturnExclusiveAccess from LBLoadGuCFirmware: the bring-up already ran.
#define LB_RETURN_ALREADY_UP ((int)0xe00002c5)

typedef struct LBDevice {
    uint32_t service, connection;
    void *cpu;       // the shared buffer, mapped into this task
    uint64_t bytes;  // its size as granted by the kext
} LBDevice;

// Opens the first LunarBridgePCI service (needs root).
int lb_open(LBDevice *device);
// Allocates and maps the connection's one buffer, rounded up to 4 KiB.
int lb_alloc(LBDevice *device, uint64_t bytes);
// Copies a GuC image to the start of the buffer and runs the bring-up
// (driver built with --guc-load). ExclusiveAccess: already brought up.
int lb_load_guc(LBDevice *device, const void *image, uint64_t bytes);
// Runs the buffer from byte 0 as a batch on the render (selector 4) or
// compute (selector 11) queue and waits for it; Timeout on a hang.
int lb_submit(LBDevice *device, uint32_t selector);
void lb_close(LBDevice *device);
// Short name of an IOReturn this runtime expects, else "other".
const char *lb_status_name(int status);

#ifdef __cplusplus
}
#endif
