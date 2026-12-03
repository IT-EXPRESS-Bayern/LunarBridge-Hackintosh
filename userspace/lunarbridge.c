// SPDX-License-Identifier: GPL-3.0-only
// Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
#include "lunarbridge.h"

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <string.h>

int lb_open(LBDevice *device) {
    if (!device) return kIOReturnBadArgument;
    memset(device, 0, sizeof(*device));
    io_service_t service = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching("LunarBridgePCI"));
    if (!service) return kIOReturnNotFound;
    io_connect_t connection = 0;
    kern_return_t status = IOServiceOpen(service, mach_task_self(), 0, &connection);
    if (status != KERN_SUCCESS) { IOObjectRelease(service); return status; }
    device->service = service;
    device->connection = connection;
    return kIOReturnSuccess;
}

int lb_alloc(LBDevice *device, uint64_t bytes) {
    if (!device || !device->connection || device->cpu || !bytes || bytes > LB_CLIENT_MAX_BYTES)
        return kIOReturnBadArgument;
    uint64_t requested = (bytes + 4095) & ~4095ull, granted = 0;
    uint32_t count = 1;
    kern_return_t status = IOConnectCallScalarMethod(device->connection, LB_SELECTOR_ALLOCATE,
                                                     &requested, 1, &granted, &count);
    if (status != KERN_SUCCESS) return status;
    if (count != 1 || granted < bytes) return kIOReturnNoSpace;
    mach_vm_address_t address = 0;
    mach_vm_size_t size = 0;
    status = IOConnectMapMemory64(device->connection, 0, mach_task_self(), &address, &size, kIOMapAnywhere);
    if (status != KERN_SUCCESS) return status;
    if (!address || size < bytes) {
        IOConnectUnmapMemory64(device->connection, 0, mach_task_self(), address);
        return kIOReturnNoSpace;
    }
    device->cpu = (void *)(uintptr_t)address;
    device->bytes = size;
    return kIOReturnSuccess;
}

int lb_load_guc(LBDevice *device, const void *image, uint64_t bytes) {
    if (!device || !device->cpu || !image || !bytes || bytes > device->bytes) return kIOReturnBadArgument;
    memcpy(device->cpu, image, (size_t)bytes);
    return IOConnectCallScalarMethod(device->connection, LB_SELECTOR_LOAD_GUC, &bytes, 1, NULL, NULL);
}

int lb_submit(LBDevice *device, uint32_t selector) {
    if (!device || !device->cpu ||
        (selector != LB_SELECTOR_SUBMIT_RENDER && selector != LB_SELECTOR_SUBMIT_COMPUTE))
        return kIOReturnBadArgument;
    return IOConnectCallScalarMethod(device->connection, selector, NULL, 0, NULL, NULL);
}

void lb_close(LBDevice *device) {
    if (!device) return;
    if (device->cpu)
        IOConnectUnmapMemory64(device->connection, 0, mach_task_self(), (mach_vm_address_t)(uintptr_t)device->cpu);
    if (device->connection) IOServiceClose(device->connection);
    if (device->service) IOObjectRelease(device->service);
    memset(device, 0, sizeof(*device));
}

const char *lb_status_name(int status) {
    switch (status) {
        case kIOReturnSuccess: return "success";
        case kIOReturnTimeout: return "timeout (job hung; see LBUserSubmitHangState)";
        case kIOReturnNotReady: return "not ready (no completed bring-up or queue)";
        case kIOReturnUnsupported: return "unsupported (driver built without --guc-load)";
        case kIOReturnExclusiveAccess: return "exclusive access (bring-up already ran)";
        case kIOReturnIOError: return "I/O error";
        case kIOReturnBadArgument: return "bad argument";
        case kIOReturnNotPrivileged: return "not privileged (run as root)";
        case kIOReturnNotFound: return "LunarBridgePCI not found";
        case kIOReturnNoSpace: return "buffer too small";
        default: return "other";
    }
}
