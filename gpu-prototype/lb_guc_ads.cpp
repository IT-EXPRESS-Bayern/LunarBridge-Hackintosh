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
// xe_engine_class_to_guc_class order of xe_guc_ads.c's class loops:
// RENDER, VIDEO_DECODE, VIDEO_ENHANCE, COPY, OTHER, COMPUTE.
constexpr uint32_t kXeClassOrder[LBGucClassCount] = {
    LBGucRender, LBGucVideo, LBGucVideoEnhance, LBGucBlitter, LBGucGscOther, LBGucCompute};
uint32_t write_common(uint8_t *ads, uint32_t adsGgtt, uint32_t privateOffset,
                      uint32_t distDbsPopulated) {
    const uint32_t policies = LB_GUC_ADS_POLICIES_OFFSET, info = LB_GUC_ADS_SYSINFO_OFFSET;
    put32(ads, policies + LB_GUC_POLICY_DPC_PROMOTE_TIME, LB_GUC_DEFAULT_DPC_PROMOTE_TIME_US);
    put32(ads, policies + LB_GUC_POLICY_MAX_NUM_WI, LB_GUC_POLICY_MAX_NUM_WI_VALUE);
    put32(ads, policies + LB_GUC_POLICY_GLOBAL_FLAGS, 0);
    put32(ads, policies + LB_GUC_POLICY_IS_VALID, 1);
    // guc_mapping_table_init_invalid(): every entry GUC_MAX_INSTANCES_PER_CLASS.
    for (uint32_t i = 0; i < LB_GUC_MAX_ENGINE_CLASSES * LB_GUC_MAX_INSTANCES_PER_CLASS; ++i)
        ads[info + i] = uint8_t(LB_GUC_MAX_INSTANCES_PER_CLASS);
    // guc_doorbell_init(): integrated graphics 12+.
    put32(ads, info + LB_GUC_SYSINFO_GENERIC + 4 * LB_GUC_SYSINFO_DOORBELL_COUNT_PER_SQIDI,
          ((distDbsPopulated >> 16) & 0xFF) + 1);
    put32(ads, LB_GUC_ADS_SCHEDULER_POLICIES, adsGgtt + policies);
    put32(ads, LB_GUC_ADS_GT_SYSTEM_INFO, adsGgtt + info);
    put32(ads, LB_GUC_ADS_PRIVATE_DATA, adsGgtt + privateOffset);
    return LBGucAdsOK;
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
    // guc_policies_init() (wedged mode 2 unused); guc_golden_lrc_init() does
    // nothing with all engine masks zero.
    return write_common(ads, adsGgtt, layout->privateOffset, distDbsPopulated);
}

extern "C" uint32_t lb_guc_lrc_bytes(uint32_t gucClass) {
    switch (gucClass) {
    case LBGucRender: return 4 * kPage;
    case LBGucCompute: return 3 * kPage;
    case LBGucVideo: case LBGucVideoEnhance: case LBGucBlitter: case LBGucGscOther:
        return 2 * kPage;
    default: return 0;
    }
}

extern "C" uint32_t lb_guc_ads_xe2_masks(uint32_t ccsMask, uint32_t masks[LBGucClassCount]) {
    if (!masks || (ccsMask & ~LB_GUC_XE2_COMPUTE_MAX)) return LBGucAdsInput;
    for (uint32_t c = 0; c < LBGucClassCount; ++c) masks[c] = 0;
    masks[LBGucRender] = LB_GUC_XE2_RENDER_MASK;
    masks[LBGucBlitter] = LB_GUC_XE2_BLITTER_MASK;
    masks[LBGucCompute] = ccsMask;
    return LBGucAdsOK;
}

extern "C" uint32_t lb_guc_ads_full_layout(const uint32_t masks[LBGucClassCount],
                                           uint32_t privateDataBytes, LBGucAdsFullLayout *out) {
    if (!masks || !out || privateDataBytes > 64u * 1024 * 1024) return LBGucAdsInput;
    LBGucAdsFullLayout layout{};
    layout.abi = LB_GUC_ADS_ABI;
    layout.structBytes = sizeof(layout);
    // The regset is empty, so the golden area starts at the page after the blob.
    layout.goldenOffset = page_align(LB_GUC_ADS_BLOB_BYTES);
    for (uint32_t c = 0; c < LBGucClassCount; ++c) {
        layout.masks[c] = masks[c];
        if (!masks[c]) continue;
        layout.goldenBytes += page_align(lb_guc_lrc_bytes(c));
        for (uint32_t m = masks[c]; m; m &= m - 1) ++layout.engines;
    }
    if (!layout.engines) return LBGucAdsInput;
    layout.privateOffset = layout.goldenOffset + layout.goldenBytes;
    layout.privateBytes = page_align(privateDataBytes);
    layout.totalBytes = layout.privateOffset + layout.privateBytes;
    *out = layout;
    return LBGucAdsOK;
}

extern "C" uint32_t lb_guc_ads_populate_full(const LBGucAdsFullLayout *layout, uint8_t *ads,
                                            uint64_t bytes, uint32_t adsGgtt,
                                            uint32_t distDbsPopulated) {
    if (!layout || !ads || layout->abi != LB_GUC_ADS_ABI ||
        layout->structBytes != sizeof(LBGucAdsFullLayout)) return LBGucAdsInput;
    LBGucAdsFullLayout check{};
    if (lb_guc_ads_full_layout(layout->masks, layout->privateBytes, &check) != LBGucAdsOK ||
        check.privateBytes != layout->privateBytes || check.totalBytes != layout->totalBytes ||
        check.goldenBytes != layout->goldenBytes || check.engines != layout->engines)
        return LBGucAdsInput;
    if (bytes < layout->totalBytes) return LBGucAdsRange;
    if ((adsGgtt & (kPage - 1)) || uint64_t(adsGgtt) + layout->totalBytes > UINT32_MAX)
        return LBGucAdsAlignment;
    for (uint32_t i = 0; i < layout->totalBytes; ++i) ads[i] = 0;
    write_common(ads, adsGgtt, layout->privateOffset, distDbsPopulated);
    const uint32_t info = LB_GUC_ADS_SYSINFO_OFFSET;
    // fill_engine_enable_masks() and guc_mapping_table_init(): logical
    // instances count up in ascending physical-instance order per class.
    for (uint32_t c = 0; c < LBGucClassCount; ++c) {
        put32(ads, info + LB_GUC_SYSINFO_ENGINE_MASKS + 4 * c, layout->masks[c]);
        uint32_t logical = 0;
        for (uint32_t inst = 0; inst < LB_GUC_MAX_INSTANCES_PER_CLASS; ++inst)
            if (layout->masks[c] & (1u << inst))
                ads[info + c * LB_GUC_MAX_INSTANCES_PER_CLASS + logical++] = uint8_t(inst);
    }
    // guc_golden_lrc_init(): base of each class context, engine-state size.
    uint32_t golden = adsGgtt + layout->goldenOffset;
    for (uint32_t c : kXeClassOrder) {
        if (!layout->masks[c]) continue;
        const uint32_t real = lb_guc_lrc_bytes(c);
        put32(ads, LB_GUC_ADS_ENG_STATE_SIZE + 4 * c, real - LB_GUC_LRC_SKIP_BYTES);
        put32(ads, LB_GUC_ADS_GOLDEN_LRCA + 4 * c, golden);
        golden += page_align(real);
    }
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
