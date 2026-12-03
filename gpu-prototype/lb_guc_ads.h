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

extern "C" {
LNL_API uint32_t lb_guc_ads_layout(uint32_t privateDataBytes, LBGucAdsLayout *out);
// Fills `ads` (layout.totalBytes, CPU-visible) for GGTT address adsGgtt.
LNL_API uint32_t lb_guc_ads_populate_minimal(const LBGucAdsLayout *layout, uint8_t *ads,
                                            uint64_t bytes, uint32_t adsGgtt,
                                            uint32_t distDbsPopulated);
// GUC_CTL_ADS for a page-aligned ADS GGTT address.
LNL_API uint32_t lb_guc_ads_param(uint32_t adsGgtt, uint32_t *param);
}
