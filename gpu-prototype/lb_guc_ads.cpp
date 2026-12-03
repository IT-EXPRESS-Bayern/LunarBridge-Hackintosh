// SPDX-License-Identifier: GPL-3.0-only
// Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
// Independently written from xe_guc_ads.c / xe_guc_fwif.h (Intel MIT).
#include "lb_guc_ads.h"

namespace {
constexpr uint32_t kPage = 4096;
uint32_t page_align(uint32_t value) { return (value + kPage - 1) & ~(kPage - 1); }
void put32(uint8_t *base, uint32_t offset, uint32_t value) {
    for (uint32_t i = 0; i < 4; ++i) base[offset + i] = uint8_t(value >> (8 * i));
}
}  // namespace

extern "C" uint32_t lb_guc_ads_layout(uint32_t privateDataBytes, LBGucAdsLayout *out) {
    // A GuC private area is a few pages; bound it so totals stay 32-bit.
    if (!out || privateDataBytes > 64u * 1024 * 1024) return LBGucAdsInput;
    LBGucAdsLayout layout{};
    layout.abi = LB_GUC_ADS_ABI;
    layout.structBytes = sizeof(layout);
    layout.blobBytes = LB_GUC_ADS_BLOB_BYTES;
    layout.privateOffset = page_align(LB_GUC_ADS_BLOB_BYTES);
    layout.privateBytes = page_align(privateDataBytes);
    layout.totalBytes = layout.privateOffset + layout.privateBytes;
    layout.policiesOffset = LB_GUC_ADS_POLICIES_OFFSET;
    layout.systemInfoOffset = LB_GUC_ADS_SYSINFO_OFFSET;
    *out = layout;
    return LBGucAdsOK;
}

extern "C" uint32_t lb_guc_ads_populate_minimal(const LBGucAdsLayout *layout, uint8_t *ads,
                                               uint64_t bytes, uint32_t adsGgtt,
                                               uint32_t distDbsPopulated) {
    if (!layout || !ads || layout->abi != LB_GUC_ADS_ABI ||
        layout->structBytes != sizeof(LBGucAdsLayout) ||
        layout->blobBytes != LB_GUC_ADS_BLOB_BYTES ||
        layout->policiesOffset != LB_GUC_ADS_POLICIES_OFFSET ||
        layout->systemInfoOffset != LB_GUC_ADS_SYSINFO_OFFSET ||
        layout->privateOffset != page_align(LB_GUC_ADS_BLOB_BYTES) ||
        layout->totalBytes != layout->privateOffset + layout->privateBytes) return LBGucAdsInput;
    if (bytes < layout->totalBytes) return LBGucAdsRange;
    if ((adsGgtt & (kPage - 1)) || uint64_t(adsGgtt) + layout->totalBytes > UINT32_MAX)
        return LBGucAdsAlignment;
    for (uint32_t i = 0; i < layout->totalBytes; ++i) ads[i] = 0;
    // guc_policies_init(); wedged mode 2 is not used, so global_flags stays 0.
    const uint32_t policies = layout->policiesOffset;
    put32(ads, policies + LB_GUC_POLICY_DPC_PROMOTE_TIME, LB_GUC_DEFAULT_DPC_PROMOTE_TIME_US);
    put32(ads, policies + LB_GUC_POLICY_MAX_NUM_WI, LB_GUC_POLICY_MAX_NUM_WI_VALUE);
    put32(ads, policies + LB_GUC_POLICY_GLOBAL_FLAGS, 0);
    put32(ads, policies + LB_GUC_POLICY_IS_VALID, 1);
    // guc_golden_lrc_init() does nothing with all engine masks zero.
    // guc_mapping_table_init_invalid(): every entry GUC_MAX_INSTANCES_PER_CLASS.
    const uint32_t info = layout->systemInfoOffset;
    for (uint32_t i = 0; i < LB_GUC_MAX_ENGINE_CLASSES * LB_GUC_MAX_INSTANCES_PER_CLASS; ++i)
        ads[info + i] = uint8_t(LB_GUC_MAX_INSTANCES_PER_CLASS);
    // guc_doorbell_init(): integrated graphics 12+.
    put32(ads, info + LB_GUC_SYSINFO_GENERIC + 4 * LB_GUC_SYSINFO_DOORBELL_COUNT_PER_SQIDI,
          ((distDbsPopulated >> 16) & 0xFF) + 1);
    put32(ads, LB_GUC_ADS_SCHEDULER_POLICIES, adsGgtt + policies);
    put32(ads, LB_GUC_ADS_GT_SYSTEM_INFO, adsGgtt + info);
    put32(ads, LB_GUC_ADS_PRIVATE_DATA, adsGgtt + layout->privateOffset);
    return LBGucAdsOK;
}

extern "C" uint32_t lb_guc_ads_param(uint32_t adsGgtt, uint32_t *param) {
    if (!param || (adsGgtt & (kPage - 1))) return LBGucAdsInput;
    const uint32_t value = (adsGgtt >> 12) << LB_GUC_ADS_ADDR_SHIFT;
    if (value & ~LB_GUC_ADS_ADDR_MASK) return LBGucAdsRange;
    *param = value;
    return LBGucAdsOK;
}

extern "C" uint32_t lb_guc_log_param(uint32_t logGgtt, uint32_t *param) {
    if (!param || (logGgtt & (kPage - 1))) return LBGucAdsInput;
    if (uint64_t(logGgtt) + LB_GUC_LOG_BYTES > (uint64_t(1) << 32)) return LBGucAdsRange;
    // 4 KiB units for crash, debug and capture: no ALLOC_UNITS flags.
    *param = LB_GUC_LOG_VALID | LB_GUC_LOG_NOTIFY_ON_HALF_FULL |
             ((LB_GUC_LOG_CRASH_BYTES / kPage - 1) << LB_GUC_LOG_CRASH_SHIFT) |
             ((LB_GUC_LOG_DEBUG_BYTES / kPage - 1) << LB_GUC_LOG_DEBUG_SHIFT) |
             ((LB_GUC_LOG_CAPTURE_BYTES / kPage - 1) << LB_GUC_LOG_CAPTURE_SHIFT) |
             ((logGgtt >> 12) << LB_GUC_LOG_BUF_ADDR_SHIFT);
    return LBGucAdsOK;
}
static_assert((LB_GUC_LOG_CRASH_BYTES / 4096 - 1) <= 0x3 && (LB_GUC_LOG_DEBUG_BYTES / 4096 - 1) <= 0xF &&
              (LB_GUC_LOG_CAPTURE_BYTES / 4096 - 1) <= 0x3, "GuC log field widths");
