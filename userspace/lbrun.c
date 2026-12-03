// SPDX-License-Identifier: GPL-3.0-only
// Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
// lbrun: run a client-buffer image (batch at byte 0) on the GPU and write
// the buffer back. Images come from gpu-toolchain/xe2_dispatch.py --image.
#include "lunarbridge.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void *read_file(const char *path, uint64_t *bytes) {
    FILE *file = fopen(path, "rb");
    if (!file) { perror(path); return NULL; }
    void *data = NULL;
    long size = -1;
    if (fseek(file, 0, SEEK_END) == 0) size = ftell(file);
    if (size > 0 && (uint64_t)size <= LB_CLIENT_MAX_BYTES && fseek(file, 0, SEEK_SET) == 0) {
        data = malloc((size_t)size);
        if (data && fread(data, 1, (size_t)size, file) != (size_t)size) { free(data); data = NULL; }
    }
    fclose(file);
    if (!data) fprintf(stderr, "%s: unreadable, empty or larger than 1 MiB\n", path);
    else *bytes = (uint64_t)size;
    return data;
}

static int usage(void) {
    fprintf(stderr, "usage: lbrun [--guc lnl_guc_70.bin] [--engine ccs|rcs] IMAGE [OUTPUT]\n");
    return 2;
}

int main(int argc, char **argv) {
    const char *guc = NULL, *image_path = NULL, *output = NULL;
    uint32_t selector = LB_SELECTOR_SUBMIT_COMPUTE;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--guc") && i + 1 < argc) guc = argv[++i];
        else if (!strcmp(argv[i], "--engine") && i + 1 < argc) {
            const char *engine = argv[++i];
            if (!strcmp(engine, "ccs")) selector = LB_SELECTOR_SUBMIT_COMPUTE;
            else if (!strcmp(engine, "rcs")) selector = LB_SELECTOR_SUBMIT_RENDER;
            else return usage();
        } else if (argv[i][0] == '-') return usage();
        else if (!image_path) image_path = argv[i];
        else if (!output) output = argv[i];
        else return usage();
    }
    if (!image_path) return usage();
    uint64_t image_bytes = 0, guc_bytes = 0;
    void *image = read_file(image_path, &image_bytes);
    void *firmware = guc ? read_file(guc, &guc_bytes) : NULL;
    if (!image || (guc && !firmware)) return 1;
    LBDevice device;
    int status = lb_open(&device);
    if (status == 0) status = lb_alloc(&device, image_bytes > guc_bytes ? image_bytes : guc_bytes);
    if (status == 0 && firmware) {
        status = lb_load_guc(&device, firmware, guc_bytes);
        printf("guc bring-up: 0x%08x %s\n", status, lb_status_name(status));
        if (status == LB_RETURN_ALREADY_UP) status = 0;
    }
    if (status == 0) {
        memset(device.cpu, 0, (size_t)device.bytes);
        memcpy(device.cpu, image, (size_t)image_bytes);
        struct timespec begin, end;
        clock_gettime(CLOCK_MONOTONIC, &begin);
        status = lb_submit(&device, selector);
        clock_gettime(CLOCK_MONOTONIC, &end);
        const double us = (end.tv_sec - begin.tv_sec) * 1e6 + (end.tv_nsec - begin.tv_nsec) / 1e3;
        printf("%s submit: 0x%08x %s, %.0f us\n", selector == LB_SELECTOR_SUBMIT_COMPUTE ? "ccs" : "rcs",
               status, lb_status_name(status), us);
        if (output) {
            FILE *file = fopen(output, "wb");
            if (!file || fwrite(device.cpu, 1, (size_t)image_bytes, file) != (size_t)image_bytes) {
                perror(output);
                if (status == 0) status = 1;
            }
            if (file) fclose(file);
        }
    } else {
        fprintf(stderr, "lbrun: 0x%08x %s\n", status, lb_status_name(status));
    }
    lb_close(&device);
    free(image);
    free(firmware);
    return status == 0 ? 0 : 1;
}
