// SPDX-License-Identifier: GPL-3.0-only
// Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
// Layout of the GuC Additional Data Structure (struct __guc_ads_blob in
// xe_guc_ads.c over the packed structs of xe_guc_fwif.h and
// abi/guc_capture_abi.h, Linux v6.17, Intel MIT) and its minimal population
// (xe_guc_ads_populate_minimal). Values only; no MMIO here.
#pragma once
#include "lnl_platform.h"

constexpr uint32_t LB_GUC_ADS_ABI = 1;
constexpr uint32_t LB_GUC_MAX_ENGINE_CLASSES = 16;
constexpr uint32_t LB_GUC_MAX_INSTANCES_PER_CLASS = 32;
// struct guc_ads: reg_state_list[16][32] of 8-byte guc_mmio_reg_set, then
// reserved0, scheduler_policies, gt_system_info, reserved1, control_data,
// golden_context_lrca[16], eng_state_size[16], private_data, um_init_data,
// capture_instance[2][16], capture_class[2][16], capture_global[2],
// wa_klv_addr_lo/hi, wa_klv_size, reserved[11].
constexpr uint32_t LB_GUC_ADS_SCHEDULER_POLICIES = 4100;
constexpr uint32_t LB_GUC_ADS_GT_SYSTEM_INFO = 4104;
constexpr uint32_t LB_GUC_ADS_GOLDEN_LRCA = 4116;
constexpr uint32_t LB_GUC_ADS_ENG_STATE_SIZE = 4180;
constexpr uint32_t LB_GUC_ADS_PRIVATE_DATA = 4244;
constexpr uint32_t LB_GUC_ADS_BYTES = 4572;
// struct guc_policies: submission_queue_depth[16], dpc_promote_time,
// is_valid, max_num_work_items, global_flags, reserved[4].
constexpr uint32_t LB_GUC_POLICIES_BYTES = 96;
constexpr uint32_t LB_GUC_POLICY_DPC_PROMOTE_TIME = 64;
constexpr uint32_t LB_GUC_POLICY_IS_VALID = 68;
constexpr uint32_t LB_GUC_POLICY_MAX_NUM_WI = 72;
constexpr uint32_t LB_GUC_POLICY_GLOBAL_FLAGS = 76;
constexpr uint32_t LB_GUC_DEFAULT_DPC_PROMOTE_TIME_US = 500000;
constexpr uint32_t LB_GUC_POLICY_MAX_NUM_WI_VALUE = 15;
// struct guc_gt_system_info: u8 mapping_table[16][32], engine_enabled_masks[16],
// generic_gt_sysinfo[16]; DOORBELL_COUNT_PER_SQIDI is generic index 2.
constexpr uint32_t LB_GUC_SYSINFO_BYTES = 640;
constexpr uint32_t LB_GUC_SYSINFO_ENGINE_MASKS = 512;
constexpr uint32_t LB_GUC_SYSINFO_GENERIC = 576;
constexpr uint32_t LB_GUC_SYSINFO_DOORBELL_COUNT_PER_SQIDI = 2;
// struct guc_engine_usage (16 x 32 records of 32 bytes) and
// struct guc_um_init_params (u64, rsvd[6], three 32-byte queue params).
constexpr uint32_t LB_GUC_ENGINE_USAGE_BYTES = 16384;
constexpr uint32_t LB_GUC_UM_INIT_BYTES = 128;
// __guc_ads_blob without its dynamic tail: ads, policies, system_info,
// engine_usage, um_init_params.
constexpr uint32_t LB_GUC_ADS_POLICIES_OFFSET = LB_GUC_ADS_BYTES;
constexpr uint32_t LB_GUC_ADS_SYSINFO_OFFSET = LB_GUC_ADS_POLICIES_OFFSET + LB_GUC_POLICIES_BYTES;
constexpr uint32_t LB_GUC_ADS_BLOB_BYTES = LB_GUC_ADS_SYSINFO_OFFSET + LB_GUC_SYSINFO_BYTES +
                                           LB_GUC_ENGINE_USAGE_BYTES + LB_GUC_UM_INIT_BYTES;
// DIST_DBS_POPULATED (xe_guc_regs.h), read by guc_doorbell_init().
constexpr uint32_t LB_GUC_DIST_DBS_POPULATED = 0xd08;
// GUC_CTL_ADS: (ads >> PAGE_SHIFT) << GUC_ADS_ADDR_SHIFT, 20-bit field.
constexpr uint32_t LB_GUC_ADS_ADDR_SHIFT = 1;
constexpr uint32_t LB_GUC_ADS_ADDR_MASK = 0xFFFFFu << LB_GUC_ADS_ADDR_SHIFT;

// GuC log buffer (xe_guc_log.c guc_log_size and xe_guc.c
// guc_ctl_log_params_flags): a 4 KiB page of state headers, then crash, debug
// and capture sections. Crash and debug keep the non-debug Linux sizes (8 KiB,
// 64 KiB, in 4 KiB units). Capture is one 4 KiB unit instead of 1 MiB: the
// minimal ADS registers no capture lists, and the whole bring-up buffer is
// bounded to LB_VM_MAX_BUFFER.
constexpr uint32_t LB_GUC_LOG_HEADER_BYTES = 4096;
constexpr uint32_t LB_GUC_LOG_CRASH_BYTES = 8 * 1024;
constexpr uint32_t LB_GUC_LOG_DEBUG_BYTES = 64 * 1024;
constexpr uint32_t LB_GUC_LOG_CAPTURE_BYTES = 4 * 1024;
constexpr uint32_t LB_GUC_LOG_BYTES = LB_GUC_LOG_HEADER_BYTES + LB_GUC_LOG_CRASH_BYTES +
                                      LB_GUC_LOG_DEBUG_BYTES + LB_GUC_LOG_CAPTURE_BYTES;
// Three packed guc_log_buffer_state records (abi/guc_log_abi.h: marker[2],
// read_ptr, write_ptr, size, sampled_write_ptr, wrap_offset, flags, version)
// for crash, debug and capture at the start of the header page.
constexpr uint32_t LB_GUC_LOG_STATE_RECORD = 36;
constexpr uint32_t LB_GUC_LOG_STATE_BYTES = 3 * LB_GUC_LOG_STATE_RECORD;
constexpr uint32_t LB_GUC_LOG_VALID = 1u << 0, LB_GUC_LOG_NOTIFY_ON_HALF_FULL = 1u << 1;
constexpr uint32_t LB_GUC_LOG_CRASH_SHIFT = 4, LB_GUC_LOG_DEBUG_SHIFT = 6;
constexpr uint32_t LB_GUC_LOG_CAPTURE_SHIFT = 10, LB_GUC_LOG_BUF_ADDR_SHIFT = 12;

// GuC engine classes (xe_guc_fwif.h) and the per-class engine context size
// for graphics version 20 without indirect ring state (xe_gt_lrc_size):
// PPHWSP plus 3, 2 or 1 pages. eng_state_size subtracts xe_lrc_skip_size,
// PPHWSP plus 96 LRC register dwords for GRAPHICS_VERx100 >= 1250.
enum LBGucClass : uint32_t {
    LBGucRender = 0, LBGucVideo = 1, LBGucVideoEnhance = 2, LBGucBlitter = 3,
    LBGucCompute = 4, LBGucGscOther = 5, LBGucClassCount = 6
};
constexpr uint32_t LB_GUC_LRC_SKIP_BYTES = 4096 + 96 * 4;
// XE2_GFX_FEATURES hw_engine_mask on the primary GT: RCS0, BCS0, BCS8 and
// CCS0-3 pruned by FUSE4 (read_compute_fuses_from_reg). Video and GSC
// engines belong to the separate media GT and stay zero here.
constexpr uint32_t LB_GUC_XE2_RENDER_MASK = 0x1, LB_GUC_XE2_BLITTER_MASK = 0x101;
constexpr uint32_t LB_GUC_XE2_COMPUTE_MAX = 0xF;

enum LBGucAdsResult : uint32_t {
    LBGucAdsOK = 0, LBGucAdsInput = 1, LBGucAdsRange = 2, LBGucAdsAlignment = 3
};

// The minimal ADS: the fixed blob, then the firmware's private data area at
// the next page. Engine lists, golden contexts and capture lists stay empty
// (all-zero engine masks), exactly as before the first hwconfig load.
struct LBGucAdsLayout {
    uint32_t abi, structBytes, blobBytes, privateOffset;
    uint32_t privateBytes, totalBytes, policiesOffset, systemInfoOffset;
};
static_assert(sizeof(LBGucAdsLayout) == 32, "ADS layout ABI");

// The engine-aware ADS (xe_guc_ads_populate): masks per GuC class, the
// golden-context area after the blob and the private data after it. The
// register save/restore list, capture lists, WA KLVs and USM queues stay
// empty: reg_state_list counts are zero, capture and WA pointers are zero.
// Golden contexts are zero until default LRCs are recorded and copied in.
struct LBGucAdsFullLayout {
    uint32_t abi, structBytes, masks[LBGucClassCount];
    uint32_t goldenOffset, goldenBytes, privateOffset, privateBytes, totalBytes, engines;
};
static_assert(sizeof(LBGucAdsFullLayout) == 56, "full ADS layout ABI");

extern "C" {
// Context bytes for a GuC class on graphics 20 (0 for an unknown class).
LNL_API uint32_t lb_guc_lrc_bytes(uint32_t gucClass);
// Primary-GT masks from the FUSE4 CCS field (bits 3:0 of the shifted value).
LNL_API uint32_t lb_guc_ads_xe2_masks(uint32_t ccsMask, uint32_t masks[LBGucClassCount]);
LNL_API uint32_t lb_guc_ads_full_layout(const uint32_t masks[LBGucClassCount],
                                        uint32_t privateDataBytes, LBGucAdsFullLayout *out);
LNL_API uint32_t lb_guc_ads_populate_full(const LBGucAdsFullLayout *layout, uint8_t *ads,
                                         uint64_t bytes, uint32_t adsGgtt,
                                         uint32_t distDbsPopulated);
LNL_API uint32_t lb_guc_ads_layout(uint32_t privateDataBytes, LBGucAdsLayout *out);
// Fills `ads` (layout.totalBytes, CPU-visible) for GGTT address adsGgtt.
LNL_API uint32_t lb_guc_ads_populate_minimal(const LBGucAdsLayout *layout, uint8_t *ads,
                                            uint64_t bytes, uint32_t adsGgtt,
                                            uint32_t distDbsPopulated);
// GUC_CTL_ADS for a page-aligned ADS GGTT address.
LNL_API uint32_t lb_guc_ads_param(uint32_t adsGgtt, uint32_t *param);
// GUC_CTL_LOG_PARAMS for a page-aligned log buffer of LB_GUC_LOG_BYTES.
LNL_API uint32_t lb_guc_log_param(uint32_t logGgtt, uint32_t *param);
}
