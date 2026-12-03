// SPDX-License-Identifier: GPL-3.0-only
// Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
// Derived from Intel MIT source: Linux v6.17 drivers/gpu/drm/xe/xe_pat.c,
// regs/xe_reg_defs.h and drivers/gpu/drm/i915/i915_reg_defs.h,
// Copyright 2023-2024 Intel Corporation. Exact files, hashes and line
// citations are in ../docs/ARC_PORT_SOURCES.json; license text in
// ../LICENSES/MIT-Intel.txt. Own code remains GPL-3.0-only.
#pragma once
#include "lb_forcewake.h"

// Xe2 / Lunar Lake PAT programming, ported from the Linux Arc driver.
//
// Linux programs the PAT inside xe_gt_init_early() through a per-platform ops
// struct; the Xe2 path writes 32 index registers plus one ATS register, uses
// multicast writes on a graphics GT and plain MMIO on a media GT, and only
// programs the PTA register on discrete devices. None of that structure
// survives a port by itself: this module turns it into an explicit, checkable
// register write plan plus the readback test, so the macOS side can hold
// forcewake, own the BAR and verify the result instead of writing blind.
//
// This module performs NO MMIO. It produces the plan and validates a readback
// the caller collected. A produced plan is not a programmed device.
constexpr uint32_t LB_PAT_ABI = 1;
// Lunar Lake: GRAPHICS_VERx100 2004 (Xe2_LPG). xe_pat.c routes every
// GRAPHICS_VER 20 and 30 device to the Xe2 table; this port intentionally
// accepts only the qualified Lunar Lake version.
constexpr uint32_t LB_PAT_LNL_VERX100 = 2004;
// ARRAY_SIZE(xe2_pat_table): 32 index registers, including the reserved gap.
constexpr uint32_t LB_PAT_ENTRIES = 32;
// Indices 16..19 are reserved in the Xe2 table and stay all-zero, which the
// source documents as maximum caching with minimum coherency.
constexpr uint32_t LB_PAT_RESERVED_FIRST = 16;
constexpr uint32_t LB_PAT_RESERVED_LAST = 19;
constexpr uint32_t LB_PAT_MAX_WRITES = LB_PAT_ENTRIES + 2;
// _PAT_INDEX(index) is two evenly spaced ranges; _PAT_ATS and _PAT_PTA sit
// between them. The highest offset reached is _PAT_INDEX(31) = 0x48A4.
constexpr uint32_t LB_PAT_INDEX_RANGE0 = 0x4800;
constexpr uint32_t LB_PAT_INDEX_RANGE1 = 0x4848;
constexpr uint32_t LB_PAT_RANGE_SPLIT = 8;
constexpr uint32_t LB_PAT_ATS_OFFSET = 0x47FC;
constexpr uint32_t LB_PAT_PTA_OFFSET = 0x4820;
constexpr uint32_t LB_PAT_HIGHEST_OFFSET = LB_PAT_INDEX_RANGE1 +
    (LB_PAT_ENTRIES - LB_PAT_RANGE_SPLIT - 1) * 4;

enum LBPatResult : uint32_t {
    LBPatOK = 0, LBPatInput = 1, LBPatPlatform = 2, LBPatRange = 3,
    LBPatIndex = 4, LBPatCacheKind = 5, LBPatReadback = 6, LBPatAliasing = 7,
    LBPatAlignment = 8, LBPatNotAwake = 9, LBPatIO = 10, LBPatSemaphore = 11,
    LBPatClock = 12
};

enum LBPatGtKind : uint32_t { LBPatGraphicsGt = 0, LBPatMediaGt = 1 };

// xe_pat_init_early() records these indices for the generic cache modes.
// Address spaces an index can actually be encoded into.
enum LBPatSpace : uint32_t {
    LBPatSpacePpgttLeaf = 1 << 0, LBPatSpacePpgttDirectory = 1 << 1,
    LBPatSpaceGgtt = 1 << 2
};

enum LBPatCacheKind : uint32_t {
    LBPatCacheNone = 0, LBPatCacheWriteThrough = 1, LBPatCacheWriteBack = 2,
    LBPatCacheNoneCompression = 3, LBPatCacheKindCount = 4
};
constexpr uint32_t LB_PAT_INDEX_NONE = 3;
constexpr uint32_t LB_PAT_INDEX_WT = 15;
constexpr uint32_t LB_PAT_INDEX_WB = 2;
constexpr uint32_t LB_PAT_INDEX_NONE_COMPRESSION = 12;
// A programmed index is not automatically a usable one. A PPGTT leaf entry
// scatters five PAT bits (3, 4, 7, 62, 61), so all 32 indices are reachable.
// A page-directory entry encodes only PAT bits 1:0, and a GGTT entry carries
// only two PAT bits as well, with xe_ggtt.c asserting pat_index <= 3. Write-
// through (15) and uncached-with-compression (12) are therefore leaf-only.
constexpr uint32_t LB_PAT_GGTT_MAX_INDEX = 3;
constexpr uint32_t LB_PAT_DIRECTORY_MAX_INDEX = 3;

// Hardware work the plan cannot do for the caller. All of it is still missing.
// Note on the wake requirement: upstream takes no forcewake in the PAT
// programming path at all (every forcewake in xe_pat.c sits in a dump path),
// because the programming runs during early GT init. Holding the wake across
// these writes is this project's own conservative rule, not an upstream fact.
enum LBPatQualification : uint32_t {
    LBPatQualForcewake = 1 << 0,      // GT wake held across every write
    LBPatQualMappedBar = 1 << 1,      // BAR mapped and long enough
    LBPatQualMulticast = 1 << 2,      // MCR steering set for a graphics GT
    LBPatQualReadback = 1 << 3,       // values read back and compared
    LBPatQualPowerState = 1 << 4      // device in D0 with memory decode on
};
constexpr uint32_t LB_PAT_REQUIRED_QUALIFICATIONS = (1 << 5) - 1;

struct LBPatWrite {
    uint32_t offset, value;
};

struct LBPatPlan {
    uint32_t abi, structBytes, graphicsVerX100, gtKind;
    uint32_t entryCount, writeCount, multicastRequired, atsIncluded;
    uint32_t ptaIncluded, indexNone, indexWriteThrough, indexWriteBack;
    uint32_t indexNoneCompression, requiredQualifications, programmed, reserved;
    LBPatWrite writes[LB_PAT_MAX_WRITES];
};

static_assert(sizeof(LBPatWrite) == 8, "PAT write wire ABI");
static_assert(sizeof(LBPatPlan) == 64 + LB_PAT_MAX_WRITES * 8, "PAT plan wire ABI");

// xe_gt_mcr.c on graphics 12.70+: a multicast write holds STEER_SEMAPHORE
// (acquired when a read returns 1, 10 us atomic wait; released by writing 1).
// PAT lies in the Xe2 LPG INSTANCE0 range, so a steered read is group 0,
// instance 0 with MCR_MULTICAST kept set, i.e. the selector value 1 << 31.
constexpr uint32_t LB_PAT_STEER_SEMAPHORE = 0xFD0;
constexpr uint32_t LB_PAT_MCR_SELECTOR = 0xFD4;
constexpr uint32_t LB_PAT_MCR_MULTICAST = 1u << 31;
constexpr uint32_t LB_PAT_SEMAPHORE_US = 10;
constexpr uint32_t LB_PAT_SEMAPHORE_READS = 64;
constexpr uint32_t LB_PAT_NOT_ATTEMPTED = 0xFFFFFFFF;

struct LBPatRun {
    uint32_t abi, structBytes, result, failedWrite;
    uint32_t writes, reads, semaphores, firstMismatch;
    uint32_t readback[LB_PAT_MAX_WRITES];
};
static_assert(sizeof(LBPatRun) == 32 + LB_PAT_MAX_WRITES * 4, "PAT run ABI");

// Global MOCS (xe_mocs.c, xe2_mocs_table): XE2_NUM_MOCS_ENTRIES registers at
// XEHP_GLOBAL_MOCS(i) = 0x4000 + 4 i, MCR on graphics 12.50+, in the Xe2 LPG
// INSTANCE0 steering range. Entries 0-4 come from the table (IG_PAT bit 8,
// L3 policy bits 5:4, L4 policy bits 3:2); the rest repeat entry 4.
constexpr uint32_t LB_MOCS_ENTRIES = 16, LB_MOCS_GLOBAL0 = 0x4000;

// Graphics 20.04 engine workarounds of the first render/compute engine
// (xe_wa.c engine_was, rule xe_rtp_match_first_render_or_compute or render
// class) in xe_reg_sr_apply_mmio() order: DSS-steered MCR registers, the
// masked ones written as (bits << 16) | bits, LSC_CHICKEN_BIT_0 and its UDW
// read-modify-written from a unicast read of the first present DSS. Steps
// below B0 (GMD revid < 4) add Wa_14018957109 and Wa_14019322943.
constexpr uint32_t LB_EU_WA_MAX = 8;
constexpr uint32_t LB_MTL_MCR_GROUP_SHIFT = 8;
constexpr uint32_t LB_HWCONFIG_MAX_SLICES = 1, LB_HWCONFIG_MAX_SUBSLICES = 70;
constexpr uint32_t LB_DSS_PER_GROUP_FALLBACK = 4;
struct LBEuWaPlan {
    uint32_t count, reserved;
    uint32_t offset[LB_EU_WA_MAX], set[LB_EU_WA_MAX], masked[LB_EU_WA_MAX];
};
static_assert(sizeof(LBEuWaPlan) == 8 + 12 * LB_EU_WA_MAX, "EU WA plan ABI");

extern "C" {
LNL_API uint32_t lb_xe2_mocs_value(uint32_t index, uint32_t *out);
LNL_API uint32_t lb_xe2_eu_wa_plan(uint32_t graphicsRevid, LBEuWaPlan *out);
LNL_API int lb_xe2_eu_wa_register_allowed(uint32_t offset);
// init_steering_dss(): the lowest DSS of either mask, split by dssPerGroup.
LNL_API uint32_t lb_xe2_dss_steering(uint32_t dssMask, uint32_t dssPerGroup,
                                    uint32_t *group, uint32_t *instance);
// Applies the plan under the steering semaphore and reads each register
// back through the DSS steering; run->readback holds the values read.
LNL_API uint32_t lb_xe2_eu_wa_execute(const LBForceWakeState *wake, const LBRegisterIO *io,
                                     uint32_t graphicsRevid, uint32_t group, uint32_t instance,
                                     LBPatRun *out, uint32_t runBytes);
// __init_mocs_table() as multicast writes under a held wake, then a steered
// readback of every entry; run->readback holds the 16 values.
LNL_API uint32_t lb_xe2_mocs_execute(const LBForceWakeState *wake, const LBRegisterIO *io,
                                    LBPatRun *run, uint32_t runBytes);
// Encoded Xe2 table value of one index; reserved indices encode as zero.
LNL_API uint32_t lb_xe2_pat_entry_value(uint32_t index, uint32_t *out);
// MMIO offset of one index register, as _PAT_INDEX() computes it.
LNL_API uint32_t lb_xe2_pat_register_offset(uint32_t index, uint32_t *out);
// Index Linux records for a generic cache mode on Xe2.
LNL_API uint32_t lb_xe2_pat_index_for_cache(uint32_t cacheKind, uint32_t *out);
// Which address spaces can encode one index. A caller that asks for an index a
// space cannot carry gets told here instead of silently losing the high bits.
LNL_API uint32_t lb_xe2_pat_index_spaces(uint32_t index, uint32_t *spaces);
// Build the full ordered write plan: indices ascending, then ATS, then PTA on
// a discrete device. Fails for any platform, GT kind or BAR this port has not
// qualified; a failure leaves every output byte unchanged.
LNL_API uint32_t lb_xe2_pat_plan(uint32_t graphicsVerX100, uint32_t gtKind,
                                uint32_t discrete, uint64_t mappedBarBytes,
                                LBPatPlan *out, uint32_t outputBytes);
// Compare a caller-collected readback against the plan. The values must be in
// plan order and complete; a mismatch names the first offending write index.
LNL_API uint32_t lb_xe2_pat_check_readback(const LBPatPlan *plan, const uint32_t *values,
                                          uint32_t count, uint32_t *firstMismatch);
// Programs a graphics-GT plan under a held forcewake lease, then reads every
// entry back through group 0 / instance 0 steering and checks it.
LNL_API uint32_t lb_xe2_pat_execute(const LBPatPlan *plan, const LBForceWakeState *wake,
                                   const LBRegisterIO *io, LBPatRun *run, uint32_t runBytes);
}
