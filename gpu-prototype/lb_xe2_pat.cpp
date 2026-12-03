// SPDX-License-Identifier: GPL-3.0-only
// Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
// Table values and register offsets derived from Intel MIT source:
// Linux v6.17 drivers/gpu/drm/xe/xe_pat.c (Copyright 2023 Intel Corporation).
// See ../docs/ARC_PORT_SOURCES.json and ../LICENSES/MIT-Intel.txt.
#include "lb_xe2_pat.h"

namespace {
// XE2_PAT(no_promote, comp_en, l3clos, l3_policy, l4_policy, coh_mode) with
// XE2_NO_PROMOTE = bit 10, XE2_COMP_EN = bit 9, XE2_L3_CLOS = bits 7:6,
// XE2_L3_POLICY = bits 5:4, XE2_L4_POLICY = bits 3:2, XE2_COH_MODE = bits 1:0.
constexpr uint32_t pat(uint32_t noPromote, uint32_t compEn, uint32_t l3clos,
                       uint32_t l3Policy, uint32_t l4Policy, uint32_t cohMode) {
    return (noPromote ? 1u << 10 : 0u) | (compEn ? 1u << 9 : 0u) |
           ((l3clos & 3u) << 6) | ((l3Policy & 3u) << 4) |
           ((l4Policy & 3u) << 2) | (cohMode & 3u);
}

// xe2_pat_table[] in table order. Indices 16..19 are absent upstream and are
// therefore zero here: the source states reserved entries must be programmed
// with maximum caching and minimum coherency, which is the all-zero encoding.
constexpr uint32_t kTable[LB_PAT_ENTRIES] = {
    pat(0, 0, 0, 0, 3, 0), pat(0, 0, 0, 0, 3, 2), pat(0, 0, 0, 0, 3, 3),
    pat(0, 0, 0, 3, 3, 0), pat(0, 0, 0, 3, 0, 2), pat(0, 0, 0, 3, 3, 2),
    pat(1, 0, 0, 1, 3, 0), pat(0, 0, 0, 3, 0, 3), pat(0, 0, 0, 3, 0, 0),
    pat(0, 1, 0, 0, 3, 0), pat(0, 1, 0, 3, 0, 0), pat(1, 1, 0, 1, 3, 0),
    pat(0, 1, 0, 3, 3, 0), pat(0, 0, 0, 0, 0, 0), pat(0, 1, 0, 0, 0, 0),
    pat(1, 1, 0, 1, 1, 0),
    0, 0, 0, 0,  // 16..19 reserved
    pat(0, 0, 1, 0, 3, 0), pat(0, 1, 1, 0, 3, 0), pat(0, 0, 1, 0, 3, 2),
    pat(0, 0, 1, 0, 3, 3), pat(0, 0, 2, 0, 3, 0), pat(0, 1, 2, 0, 3, 0),
    pat(0, 0, 2, 0, 3, 2), pat(0, 0, 2, 0, 3, 3), pat(0, 0, 3, 0, 3, 0),
    pat(0, 1, 3, 0, 3, 0), pat(0, 0, 3, 0, 3, 2), pat(0, 0, 3, 0, 3, 3)
};
// xe2_pat_ats and xe2_pat_pta are single entries, not table indices.
constexpr uint32_t kAtsValue = pat(0, 0, 0, 0, 3, 3);
constexpr uint32_t kPtaValue = pat(0, 0, 0, 0, 3, 0);

// The write-back index must stay the one the GGTT planner already encodes.
static_assert(kTable[LB_PAT_INDEX_WB] == pat(0, 0, 0, 0, 3, 3), "WB entry drifted");
static_assert(kTable[LB_PAT_INDEX_WB] == 0x0F, "WB encoding drifted");
static_assert(kTable[LB_PAT_INDEX_NONE] == 0x3C, "uncached entry drifted");
static_assert(kTable[LB_PAT_INDEX_WT] == 0x614, "write-through entry drifted");
static_assert(kTable[LB_PAT_INDEX_NONE_COMPRESSION] == 0x23C, "compression entry drifted");
static_assert(kAtsValue == kTable[LB_PAT_INDEX_WB], "ATS equals the WB encoding upstream");

bool valid_span(const void *pointer, uint64_t bytes) {
    const uintptr_t start = reinterpret_cast<uintptr_t>(pointer);
    return pointer && bytes && bytes <= UINTPTR_MAX - start;
}
bool overlap(const void *a, uint64_t aBytes, const void *b, uint64_t bBytes) {
    const uintptr_t aStart = reinterpret_cast<uintptr_t>(a);
    const uintptr_t bStart = reinterpret_cast<uintptr_t>(b);
    return aStart < bStart + bBytes && bStart < aStart + aBytes;
}
uint32_t index_offset(uint32_t index) {
    return index < LB_PAT_RANGE_SPLIT
        ? LB_PAT_INDEX_RANGE0 + index * 4
        : LB_PAT_INDEX_RANGE1 + (index - LB_PAT_RANGE_SPLIT) * 4;
}
}  // namespace

extern "C" uint32_t lb_xe2_pat_entry_value(uint32_t index, uint32_t *out) {
    if (!out || (reinterpret_cast<uintptr_t>(out) & 3)) return LBPatInput;
    if (index >= LB_PAT_ENTRIES) return LBPatIndex;
    *out = kTable[index];
    return LBPatOK;
}

extern "C" uint32_t lb_xe2_pat_register_offset(uint32_t index, uint32_t *out) {
    if (!out || (reinterpret_cast<uintptr_t>(out) & 3)) return LBPatInput;
    if (index >= LB_PAT_ENTRIES) return LBPatIndex;
    *out = index_offset(index);
    return LBPatOK;
}

extern "C" uint32_t lb_xe2_pat_index_for_cache(uint32_t cacheKind, uint32_t *out) {
    if (!out || (reinterpret_cast<uintptr_t>(out) & 3)) return LBPatInput;
    switch (cacheKind) {
    case LBPatCacheNone: *out = LB_PAT_INDEX_NONE; return LBPatOK;
    case LBPatCacheWriteThrough: *out = LB_PAT_INDEX_WT; return LBPatOK;
    case LBPatCacheWriteBack: *out = LB_PAT_INDEX_WB; return LBPatOK;
    case LBPatCacheNoneCompression: *out = LB_PAT_INDEX_NONE_COMPRESSION; return LBPatOK;
    default: return LBPatCacheKind;
    }
}

extern "C" uint32_t lb_xe2_pat_index_spaces(uint32_t index, uint32_t *spaces) {
    if (!spaces || (reinterpret_cast<uintptr_t>(spaces) & 3)) return LBPatInput;
    if (index >= LB_PAT_ENTRIES) return LBPatIndex;
    // Five scattered PAT bits in a leaf entry; two in a directory or GGTT one.
    uint32_t reachable = LBPatSpacePpgttLeaf;
    if (index <= LB_PAT_DIRECTORY_MAX_INDEX) reachable |= LBPatSpacePpgttDirectory;
    if (index <= LB_PAT_GGTT_MAX_INDEX) reachable |= LBPatSpaceGgtt;
    *spaces = reachable;
    return LBPatOK;
}

extern "C" uint32_t lb_xe2_pat_plan(uint32_t graphicsVerX100, uint32_t gtKind,
                                    uint32_t discrete, uint64_t mappedBarBytes,
                                    LBPatPlan *out, uint32_t outputBytes) {
    if (!out || outputBytes != sizeof(LBPatPlan) || !valid_span(out, sizeof(*out)) ||
        discrete > 1) return LBPatInput;
    if (reinterpret_cast<uintptr_t>(out) & 7) return LBPatAlignment;
    // Narrow by design: only the qualified Lunar Lake graphics version. Xe2_HPG
    // 2001 additionally disables CLOS3 through Wa_16023588340 and would need a
    // 28-entry plan plus its own qualification.
    if (graphicsVerX100 != LB_PAT_LNL_VERX100) return LBPatPlatform;
    if (gtKind != LBPatGraphicsGt && gtKind != LBPatMediaGt) return LBPatInput;
    // Lunar Lake is integrated; a discrete claim contradicts the target device
    // and would add the PTA write, so it is refused instead of accommodated.
    if (discrete) return LBPatPlatform;
    if (mappedBarBytes <= LB_PAT_HIGHEST_OFFSET ||
        mappedBarBytes - LB_PAT_HIGHEST_OFFSET < 4) return LBPatRange;

    LBPatPlan plan{};
    plan.abi = LB_PAT_ABI;
    plan.structBytes = uint32_t(sizeof(LBPatPlan));
    plan.graphicsVerX100 = graphicsVerX100;
    plan.gtKind = gtKind;
    plan.entryCount = LB_PAT_ENTRIES;
    // Linux uses multicast writes for the graphics GT and plain MMIO for the
    // media GT; the steering itself is not part of this plan.
    plan.multicastRequired = gtKind == LBPatGraphicsGt ? 1u : 0u;
    plan.indexNone = LB_PAT_INDEX_NONE;
    plan.indexWriteThrough = LB_PAT_INDEX_WT;
    plan.indexWriteBack = LB_PAT_INDEX_WB;
    plan.indexNoneCompression = LB_PAT_INDEX_NONE_COMPRESSION;
    plan.requiredQualifications = LB_PAT_REQUIRED_QUALIFICATIONS;
    plan.programmed = 0;

    for (uint32_t index = 0; index < LB_PAT_ENTRIES; ++index)
        plan.writes[plan.writeCount++] = {index_offset(index), kTable[index]};
    // xe->pat.pat_ats is set for every Xe2 device; pat_pta only for discrete,
    // which this port refuses above. ptaIncluded therefore stays 0 and the
    // _PAT_PTA value remains available for a later discrete port.
    plan.writes[plan.writeCount++] = {LB_PAT_ATS_OFFSET, kAtsValue};
    plan.atsIncluded = 1;
    plan.ptaIncluded = 0;
    (void)kPtaValue;
    *out = plan;
    return LBPatOK;
}

extern "C" uint32_t lb_xe2_pat_check_readback(const LBPatPlan *plan, const uint32_t *values,
                                              uint32_t count, uint32_t *firstMismatch) {
    if (!plan || !values || !count || count > LB_PAT_MAX_WRITES ||
        !valid_span(plan, sizeof(*plan)) ||
        !valid_span(values, uint64_t(count) * sizeof(uint32_t))) return LBPatInput;
    if ((reinterpret_cast<uintptr_t>(plan) & 7) ||
        (reinterpret_cast<uintptr_t>(values) & 3)) return LBPatAlignment;
    if (firstMismatch) {
        if (reinterpret_cast<uintptr_t>(firstMismatch) & 3) return LBPatAlignment;
        if (overlap(firstMismatch, sizeof(*firstMismatch), plan, sizeof(*plan)) ||
            overlap(firstMismatch, sizeof(*firstMismatch), values,
                    uint64_t(count) * sizeof(uint32_t))) return LBPatAliasing;
    }
    if (plan->abi != LB_PAT_ABI || plan->structBytes != sizeof(LBPatPlan) ||
        plan->writeCount > LB_PAT_MAX_WRITES || plan->reserved) return LBPatInput;
    // A partial readback is never accepted as a verified PAT state.
    if (count != plan->writeCount) return LBPatReadback;
    for (uint32_t i = 0; i < count; ++i) {
        if (values[i] == plan->writes[i].value) continue;
        if (firstMismatch) *firstMismatch = i;
        return LBPatReadback;
    }
    return LBPatOK;
}

namespace {
struct PatExec {
    const LBRegisterIO *io;
    LBPatRun *run;
    bool read(uint32_t offset, uint32_t *value) {
        ++run->reads;
        if (!io->read32(io->context, offset, value)) return false;
        return *value != UINT32_MAX;  // all ones: the device fell off the bus
    }
    bool write(uint32_t offset, uint32_t value) {
        ++run->writes;
        return io->write32(io->context, offset, value);
    }
    // mcr_lock(): poll without sleeping until a read returns bit 0 set.
    uint32_t lock() {
        const uint64_t start = io->nowUs(io->context);
        for (uint32_t i = 0; i < LB_PAT_SEMAPHORE_READS; ++i) {
            uint32_t value = 0;
            if (!read(LB_PAT_STEER_SEMAPHORE, &value)) return LBPatIO;
            if ((value & 1) == 1) { ++run->semaphores; return LBPatOK; }
            const uint64_t now = io->nowUs(io->context);
            if (now < start) return LBPatClock;
            if (now - start >= LB_PAT_SEMAPHORE_US) break;
        }
        return LBPatSemaphore;
    }
    uint32_t unlock() { return write(LB_PAT_STEER_SEMAPHORE, 1) ? LBPatOK : LBPatIO; }
};
}  // namespace

extern "C" uint32_t lb_xe2_pat_execute(const LBPatPlan *plan, const LBForceWakeState *wake,
                                       const LBRegisterIO *io, LBPatRun *out, uint32_t runBytes) {
    if (!plan || !out || runBytes != sizeof(LBPatRun) || !valid_span(plan, sizeof(*plan)) ||
        !valid_span(out, sizeof(*out)) || !io || !io->context || !io->read32 || !io->write32 ||
        !io->nowUs) return LBPatInput;
    if ((reinterpret_cast<uintptr_t>(plan) & 7) || (reinterpret_cast<uintptr_t>(out) & 3))
        return LBPatAlignment;
    if (overlap(out, sizeof(*out), plan, sizeof(*plan))) return LBPatAliasing;
    if (plan->abi != LB_PAT_ABI || plan->structBytes != sizeof(LBPatPlan) || plan->reserved ||
        plan->writeCount != LB_PAT_ENTRIES + 1 || plan->programmed) return LBPatInput;
    // Only the graphics GT: its forcewake is the one this port holds, and a
    // media plan would need the media GT base and plain writes.
    if (plan->graphicsVerX100 != LB_PAT_LNL_VERX100 || plan->gtKind != LBPatGraphicsGt ||
        !plan->multicastRequired) return LBPatPlatform;
    if (!lb_forcewake_held(wake)) return LBPatNotAwake;
    // Exactly the pinned table offsets and values; nothing a caller edited.
    for (uint32_t i = 0; i < plan->writeCount; ++i) {
        uint32_t offset = LB_PAT_ATS_OFFSET, value = kAtsValue;
        if (i < LB_PAT_ENTRIES) { offset = index_offset(i); value = kTable[i]; }
        if (plan->writes[i].offset != offset || plan->writes[i].value != value) return LBPatInput;
    }

    LBPatRun run{};
    run.abi = LB_PAT_ABI;
    run.structBytes = sizeof(LBPatRun);
    run.failedWrite = run.firstMismatch = UINT32_MAX;
    PatExec exec{io, &run};
    uint32_t result = LBPatOK;
    // xe_gt_mcr_multicast_write(): the selector already carries MCR_MULTICAST.
    for (uint32_t i = 0; i < plan->writeCount && result == LBPatOK; ++i) {
        result = exec.lock();
        if (result != LBPatOK) { run.failedWrite = i; break; }
        if (!exec.write(plan->writes[i].offset, plan->writes[i].value)) result = LBPatIO;
        const uint32_t released = exec.unlock();
        if (result == LBPatOK) result = released;
        if (result != LBPatOK) run.failedWrite = i;
    }
    // xe_gt_mcr_unicast_read_any(): steer to group 0 / instance 0, multicast kept.
    for (uint32_t i = 0; i < plan->writeCount && result == LBPatOK; ++i) {
        result = exec.lock();
        if (result != LBPatOK) break;
        if (!exec.write(LB_PAT_MCR_SELECTOR, LB_PAT_MCR_MULTICAST) ||
            !exec.read(plan->writes[i].offset, &run.readback[i])) result = LBPatIO;
        const uint32_t released = exec.unlock();
        if (result == LBPatOK) result = released;
    }
    if (result == LBPatOK)
        result = lb_xe2_pat_check_readback(plan, run.readback, plan->writeCount, &run.firstMismatch);
    run.result = result;
    *out = run;
    return result;
}

namespace {
constexpr uint32_t kMocs[5] = {0x00c, 0x10c, 0x130, 0x13c, 0x100};
}

extern "C" uint32_t lb_xe2_mocs_value(uint32_t index, uint32_t *out) {
    if (!out || index >= LB_MOCS_ENTRIES) return LBPatInput;
    // get_entry_control(): unused rows take unused_entries_index 4.
    *out = kMocs[index < 5 ? index : 4];
    return LBPatOK;
}

extern "C" uint32_t lb_xe2_mocs_execute(const LBForceWakeState *wake, const LBRegisterIO *io,
                                        LBPatRun *out, uint32_t runBytes) {
    if (!out || runBytes != sizeof(LBPatRun) || !valid_span(out, sizeof(*out)) || !io ||
        !io->context || !io->read32 || !io->write32 || !io->nowUs) return LBPatInput;
    if (reinterpret_cast<uintptr_t>(out) & 3) return LBPatAlignment;
    if (!lb_forcewake_held(wake)) return LBPatNotAwake;
    LBPatRun run{};
    run.abi = LB_PAT_ABI;
    run.structBytes = sizeof(LBPatRun);
    run.failedWrite = run.firstMismatch = UINT32_MAX;
    PatExec exec{io, &run};
    uint32_t result = LBPatOK;
    for (uint32_t i = 0; i < LB_MOCS_ENTRIES && result == LBPatOK; ++i) {
        result = exec.lock();
        if (result != LBPatOK) { run.failedWrite = i; break; }
        if (!exec.write(LB_MOCS_GLOBAL0 + 4 * i, kMocs[i < 5 ? i : 4])) result = LBPatIO;
        const uint32_t released = exec.unlock();
        if (result == LBPatOK) result = released;
        if (result != LBPatOK) run.failedWrite = i;
    }
    for (uint32_t i = 0; i < LB_MOCS_ENTRIES && result == LBPatOK; ++i) {
        result = exec.lock();
        if (result != LBPatOK) break;
        if (!exec.write(LB_PAT_MCR_SELECTOR, LB_PAT_MCR_MULTICAST) ||
            !exec.read(LB_MOCS_GLOBAL0 + 4 * i, &run.readback[i])) result = LBPatIO;
        const uint32_t released = exec.unlock();
        if (result == LBPatOK) result = released;
        if (result == LBPatOK && run.readback[i] != kMocs[i < 5 ? i : 4]) {
            run.firstMismatch = i;
            result = LBPatReadback;
        }
    }
    run.result = result;
    *out = run;
    return result;
}

namespace {
// regs/xe_gt_regs.h offsets and bits, ascending as the reg_sr xarray holds them.
struct EuWa { uint32_t offset, set, masked, belowB0; };
constexpr EuWa kEuWas[] = {
    {0xe188, 1u << 0, 1, 1},              // HALF_SLICE_CHICKEN5 DISABLE_SAMPLE_G_PERFORMANCE
    {0xe194, 1u << 6, 1, 0},              // HALF_SLICE_CHICKEN7 CLEAR_OPTIMIZATION_DISABLE
    {0xe48c, 1u << 9, 1, 0},              // ROW_CHICKEN4 DISABLE_TDL_PUSH
    {0xe49c, 1u << 14, 1, 0},             // ROW_CHICKEN3 XE2_EUPEND_CHK_FLUSH_DIS
    {0xe4c4, 1u << 11, 1, 0},             // TDL_TSL_CHICKEN SLM_WMTP_RESTORE
    {0xe4f0, 1u << 1, 1, 0},              // ROW_CHICKEN EARLY_EOT_DIS
    {0xe7c8, 1u << 13, 0, 0},             // LSC_CHICKEN_BIT_0 SEQUENTIAL_ACCESS_UPGRADE_DISABLE
    {0xe7cc, (1u << 15) | (1u << 12), 0, 0},  // LSC_CHICKEN_BIT_0_UDW DPA starve fix off, SMP LD
};
constexpr uint32_t kTgmWriteEomForce = 1u << 17;  // Wa_14019322943, LSC_CHICKEN_BIT_0, below B0
constexpr uint32_t kRevidB0 = 4;
}  // namespace

extern "C" uint32_t lb_xe2_eu_wa_plan(uint32_t graphicsRevid, LBEuWaPlan *out) {
    if (!out || !valid_span(out, sizeof(*out))) return LBPatInput;
    LBEuWaPlan plan{};
    const bool early = graphicsRevid < kRevidB0;
    for (const EuWa &w : kEuWas) {
        if (w.belowB0 && !early) continue;
        plan.offset[plan.count] = w.offset;
        plan.set[plan.count] = w.set | (w.offset == 0xe7c8 && early ? kTgmWriteEomForce : 0);
        plan.masked[plan.count] = w.masked;
        ++plan.count;
    }
    *out = plan;
    return LBPatOK;
}

extern "C" int lb_xe2_eu_wa_register_allowed(uint32_t offset) {
    for (const EuWa &w : kEuWas) if (w.offset == offset) return 1;
    return 0;
}

extern "C" uint32_t lb_xe2_dss_steering(uint32_t dssMask, uint32_t dssPerGroup,
                                       uint32_t *group, uint32_t *instance) {
    if (!dssMask || !dssPerGroup || dssPerGroup > 16 || !group || !instance) return LBPatInput;
    uint32_t dss = 0;
    while (!((dssMask >> dss) & 1)) ++dss;
    *group = dss / dssPerGroup;
    *instance = dss % dssPerGroup;
    return *group > 15 ? LBPatRange : LBPatOK;
}

extern "C" uint32_t lb_xe2_eu_wa_execute(const LBForceWakeState *wake, const LBRegisterIO *io,
                                        uint32_t graphicsRevid, uint32_t group, uint32_t instance,
                                        LBPatRun *out, uint32_t runBytes) {
    if (!out || runBytes != sizeof(LBPatRun) || !valid_span(out, sizeof(*out)) || !io ||
        !io->context || !io->read32 || !io->write32 || !io->nowUs || group > 15 || instance > 15)
        return LBPatInput;
    if (reinterpret_cast<uintptr_t>(out) & 3) return LBPatAlignment;
    if (!lb_forcewake_held(wake)) return LBPatNotAwake;
    LBEuWaPlan plan{};
    lb_xe2_eu_wa_plan(graphicsRevid, &plan);
    LBPatRun run{};
    run.abi = LB_PAT_ABI;
    run.structBytes = sizeof(LBPatRun);
    run.failedWrite = run.firstMismatch = UINT32_MAX;
    PatExec exec{io, &run};
    // rw_with_mcr_steering() read: the steered selector keeps MCR_MULTICAST.
    const uint32_t steer = (group << LB_MTL_MCR_GROUP_SHIFT) | instance | LB_PAT_MCR_MULTICAST;
    uint32_t result = LBPatOK;
    for (uint32_t i = 0; i < plan.count && result == LBPatOK; ++i) {
        uint32_t value = (plan.set[i] << 16) | plan.set[i];
        result = exec.lock();
        if (result != LBPatOK) { run.failedWrite = i; break; }
        if (!plan.masked[i]) {
            // apply_one_register(): unicast_read_any, clear, set, multicast write.
            uint32_t old = 0;
            if (!exec.write(LB_PAT_MCR_SELECTOR, steer) || !exec.read(plan.offset[i], &old)) result = LBPatIO;
            value = (old & ~plan.set[i]) | plan.set[i];
        }
        if (result == LBPatOK && !exec.write(plan.offset[i], value)) result = LBPatIO;
        const uint32_t released = exec.unlock();
        if (result == LBPatOK) result = released;
        if (result != LBPatOK) run.failedWrite = i;
    }
    for (uint32_t i = 0; i < plan.count && result == LBPatOK; ++i) {
        result = exec.lock();
        if (result != LBPatOK) break;
        if (!exec.write(LB_PAT_MCR_SELECTOR, steer) || !exec.read(plan.offset[i], &run.readback[i]))
            result = LBPatIO;
        const uint32_t released = exec.unlock();
        if (result == LBPatOK) result = released;
        if (result == LBPatOK && (run.readback[i] & plan.set[i]) != plan.set[i]) {
            run.firstMismatch = i;
            result = LBPatReadback;
        }
    }
    run.result = result;
    *out = run;
    return result;
}
