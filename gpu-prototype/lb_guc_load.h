// SPDX-License-Identifier: GPL-3.0-only
// Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
// Derived from Intel MIT source: Linux v6.17 drivers/gpu/drm/xe/xe_guc.c,
// xe_uc_fw.c, xe_wopcm.c, xe_mocs.c, xe_guc_fwif.h, abi/guc_errors_abi.h,
// regs/xe_guc_regs.h and regs/xe_gt_regs.h, Copyright 2014-2024 Intel
// Corporation. Files, hashes and line citations: ../docs/ARC_PORT_SOURCES.json.
// License text: ../LICENSES/MIT-Intel.txt. Own code remains GPL-3.0-only.
#pragma once
#include "lb_guc_firmware.h"
#include "lb_forcewake.h"

// GuC firmware load sequence for the Arc 130V primary GT, ported from the
// Linux Arc driver.
//
// Linux spreads the load over xe_wopcm_init(), guc_write_params(),
// guc_prepare_xfer(), guc_xfer_rsa(), uc_fw_xfer() and guc_wait_ucode(), each
// writing MMIO directly under forcewake. This module turns that into one
// ordered, checkable step list: plain writes, a read-modify-write, writes
// that must read back, a DMA completion poll and the GUC_STATUS poll. A native
// executor runs the steps; lb_guc_load_evaluate() then judges what it observed.
//
// It performs NO MMIO, uploads nothing and starts nothing. A plan is not a
// loaded GuC, and nothing here authenticates the firmware.
constexpr uint32_t LB_GUC_LOAD_ABI = 1;
constexpr uint32_t LB_GUC_LOAD_LNL_VERX100 = 2004;
constexpr uint32_t LB_GUC_LOAD_MAX_STEPS = 96;
constexpr uint32_t LB_GUC_CTL_MAX_DWORDS = 14;
constexpr uint32_t LB_GUC_RSA_SCRATCH_COUNT = 64;
constexpr uint32_t LB_GUC_CSS_HEADER_BYTES = 128;

// Registers (regs/xe_guc_regs.h, regs/xe_gt_regs.h).
constexpr uint32_t LB_GUC_STATUS = 0xc000;
constexpr uint32_t LB_GUC_WOPCM_SIZE = 0xc050;
constexpr uint32_t LB_GUC_SHIM_CONTROL = 0xc064;
constexpr uint32_t LB_GUC_SOFT_SCRATCH0 = 0xc180;
constexpr uint32_t LB_GUC_UOS_RSA_SCRATCH0 = 0xc200;
constexpr uint32_t LB_GUC_DMA_ADDR_0_LOW = 0xc300;
constexpr uint32_t LB_GUC_DMA_ADDR_0_HIGH = 0xc304;
constexpr uint32_t LB_GUC_DMA_ADDR_1_LOW = 0xc308;
constexpr uint32_t LB_GUC_DMA_ADDR_1_HIGH = 0xc30c;
constexpr uint32_t LB_GUC_DMA_COPY_SIZE = 0xc310;
constexpr uint32_t LB_GUC_DMA_CTRL = 0xc314;
constexpr uint32_t LB_GUC_DMA_WOPCM_OFFSET = 0xc340;
constexpr uint32_t LB_GUC_PMINTRMSK = 0xa168;
constexpr uint32_t LB_GUC_GT_PM_CONFIG = 0x13816c;
constexpr uint64_t LB_GUC_LOAD_MIN_BAR = LB_GUC_GT_PM_CONFIG + 4;

// Fields.
constexpr uint32_t LB_GUC_WOPCM_SIZE_MASK = 0xFFFFF000;
constexpr uint32_t LB_GUC_WOPCM_SIZE_LOCKED = 1u << 0;
constexpr uint32_t LB_GUC_WOPCM_OFFSET_SHIFT = 14;
constexpr uint32_t LB_GUC_WOPCM_OFFSET_MASK = 0xFFFFFFFFu << LB_GUC_WOPCM_OFFSET_SHIFT;
constexpr uint32_t LB_GUC_WOPCM_OFFSET_VALID = 1u << 0;
constexpr uint32_t LB_GUC_SHIM_READ_CACHE_LOGIC = 1u << 1;
constexpr uint32_t LB_GUC_SHIM_READ_CACHE_SRAM = 1u << 9;
constexpr uint32_t LB_GUC_SHIM_READ_CACHE_WOPCM = 1u << 10;
constexpr uint32_t LB_GUC_SHIM_MIA_CLOCK_GATING = 1u << 15;
constexpr uint32_t LB_GUC_SHIM_MOCS_SHIFT = 24;
constexpr uint32_t LB_GUC_SHIM_MOCS_MASK = 0xFu << LB_GUC_SHIM_MOCS_SHIFT;
// xe_mocs.c: uc_index for Lunar Lake, Battlemage and Panther Lake.
constexpr uint32_t LB_GUC_XE2_MOCS_UC_INDEX = 3;
constexpr uint32_t LB_GUC_GT_DOORBELL_ENABLE = 1u << 0;
constexpr uint32_t LB_GUC_ARAT_EXPIRED_INTRMSK = 1u << 9;
constexpr uint32_t LB_GUC_DMA_SPACE_SHIFT = 16;
constexpr uint32_t LB_GUC_DMA_SPACE_WOPCM = 7u << LB_GUC_DMA_SPACE_SHIFT;
constexpr uint32_t LB_GUC_DMA_SPACE_GGTT = 8u << LB_GUC_DMA_SPACE_SHIFT;
constexpr uint32_t LB_GUC_DMA_START = 1u << 0;
constexpr uint32_t LB_GUC_DMA_UOS_MOVE = 1u << 4;
// "Current uCode expects the code to be loaded at 8k" (xe_guc.c).
constexpr uint32_t LB_GUC_UCODE_WOPCM_OFFSET = 0x2000;
constexpr uint32_t LB_GUC_DMA_TIMEOUT_US = 100000;
// GUC_LOAD_RETRY_LIMIT for a release build: 3 seconds in total.
constexpr uint32_t LB_GUC_LOAD_TIMEOUT_US = 3000000;
constexpr uint32_t LB_GUC_RSA_MMIO_MAX_BYTES = 256;
// GuC GGTT window: above the largest WOPCM, below GUC_GGTT_TOP.
constexpr uint64_t LB_GUC_GGTT_BOTTOM = 8 * 1024 * 1024;
constexpr uint64_t LB_GUC_GGTT_TOP = 0xFEE00000;

// WOPCM layout (xe_wopcm.c), integrated non-MTL part: 2 MiB.
constexpr uint32_t LB_WOPCM_SIZE = 2 * 1024 * 1024;
constexpr uint32_t LB_WOPCM_MAX_SIZE = 8 * 1024 * 1024;
constexpr uint32_t LB_WOPCM_RESERVED = 16 * 1024;
constexpr uint32_t LB_WOPCM_GUC_RESERVED = 16 * 1024;
constexpr uint32_t LB_WOPCM_GUC_STACK_RESERVED = 8 * 1024;
constexpr uint32_t LB_WOPCM_HW_CTX_RESERVED = 32 * 1024 + 4 * 1024;

// GUC_STATUS fields and the terminal codes guc_load_done() acts on.
constexpr uint32_t LB_GUC_STATUS_BOOTROM_SHIFT = 1;
constexpr uint32_t LB_GUC_STATUS_BOOTROM_MASK = 0x7Fu << LB_GUC_STATUS_BOOTROM_SHIFT;
constexpr uint32_t LB_GUC_STATUS_UKERNEL_SHIFT = 8;
constexpr uint32_t LB_GUC_STATUS_UKERNEL_MASK = 0xFFu << LB_GUC_STATUS_UKERNEL_SHIFT;
constexpr uint32_t LB_GUC_STATUS_MIA_SHIFT = 16;
constexpr uint32_t LB_GUC_STATUS_AUTH_SHIFT = 30;
constexpr uint32_t LB_GUC_UKERNEL_READY = 0xF0;

enum LBGucLoadResult : uint32_t {
    LBGucLoadOK = 0, LBGucLoadBadInput = 1, LBGucLoadPlatform = 2, LBGucLoadRange = 3,
    LBGucLoadWopcm = 4, LBGucLoadFirmware = 5, LBGucLoadReadback = 6,
    LBGucLoadDmaTimeout = 7, LBGucLoadFailed = 8, LBGucLoadTimeout = 9,
    LBGucLoadNotAwake = 10, LBGucLoadIO = 11, LBGucLoadPolicy = 12, LBGucLoadClock = 13
};

enum LBGucStepOp : uint32_t {
    LBGucStepWrite = 1,        // write value
    LBGucStepRmw = 2,          // clear mask, then OR value
    LBGucStepWriteVerify = 3,  // write value, then (read & mask) == expected
    LBGucStepPollClear = 4,    // poll until (read & mask) == 0, timeoutUs
    LBGucStepPollStatus = 5    // poll GUC_STATUS until terminal, timeoutUs total
};

enum LBGucLoadState : uint32_t {
    LBGucLoadPending = 0, LBGucLoadReady = 1, LBGucLoadError = 2
};

// Hardware work a plan cannot do for the caller. All of it is still missing.
enum LBGucLoadQualification : uint32_t {
    LBGucLoadQualForcewake = 1 << 0,      // GT wake held across every step
    LBGucLoadQualGgttFirmware = 1 << 1,   // firmware bound in GGTT at the given address
    LBGucLoadQualParams = 1 << 2,         // ADS, log and WA parameters really built
    LBGucLoadQualPat = 1 << 3,            // PAT programmed and read back first
    LBGucLoadQualExecutor = 1 << 4,       // native MMIO executor with real polling
    LBGucLoadQualFirmwareLicense = 1 << 5 // firmware obtained under its own license
};
constexpr uint32_t LB_GUC_LOAD_REQUIRED_QUALIFICATIONS = (1 << 6) - 1;

struct LBGucLoadInput {
    uint64_t firmwareGgtt, mappedBarBytes;
    uint32_t abi, structBytes, graphicsVerX100, wopcmSizeRegister;
    uint32_t wopcmOffsetRegister, reserved;
    uint32_t params[LB_GUC_CTL_MAX_DWORDS];
};

struct LBGucStep {
    uint32_t op, offset, value, mask, expected, timeoutUs;
};

struct LBGucLoadPlan {
    uint32_t abi, structBytes, graphicsVerX100, stepCount;
    uint32_t rsaInMemory, wopcmPreLocked, wopcmBase, wopcmSize;
    uint32_t uploadBytes, shimControl, observedSteps, requiredQualifications;
    uint32_t hardwareProgrammed, firmwareRunning, reserved[2];
    LBGucStep steps[LB_GUC_LOAD_MAX_STEPS];
};

struct LBGucLoadStatus {
    uint32_t state, bootrom, ukernel, mia, auth, inReset, reserved[2];
};

// What lb_guc_load_execute() did and saw. Observations are in plan order, one
// per WriteVerify or poll step, exactly what lb_guc_load_evaluate() consumes.
constexpr uint32_t LB_GUC_LOAD_MAX_OBSERVED = 4;
constexpr uint32_t LB_GUC_EXEC_POLL_US = 1000;
struct LBGucLoadRun {
    uint32_t abi, structBytes, result, failedStep;
    uint32_t stepsExecuted, observedCount, reads, writes;
    uint32_t polls, dmaDisabled, gpuExecuted, reserved;
    uint32_t observed[LB_GUC_LOAD_MAX_OBSERVED], elapsedUs[LB_GUC_LOAD_MAX_OBSERVED];
    LBGucLoadStatus status;
};

static_assert(sizeof(LBGucLoadRun) == 112, "GuC load run ABI");
static_assert(sizeof(LBGucLoadInput) == 40 + LB_GUC_CTL_MAX_DWORDS * 4, "GuC load input ABI");
static_assert(sizeof(LBGucStep) == 24, "GuC load step ABI");
static_assert(sizeof(LBGucLoadPlan) == 64 + LB_GUC_LOAD_MAX_STEPS * 24, "GuC load plan ABI");
static_assert(sizeof(LBGucLoadStatus) == 32, "GuC load status ABI");

extern "C" {
// Decode one GUC_STATUS value the way guc_load_done() does: ready on the
// ukernel READY code, error on any terminal ukernel or boot ROM failure code,
// pending otherwise.
LNL_API uint32_t lb_guc_load_status(uint32_t status, LBGucLoadStatus *out);
// guc_init_params() for the first (pre-hwconfig) load, without buffers:
// DEBUG = GUC_LOG_DISABLED (default non-verbose log level), DEVID =
// devid << 16 | revid; LOG_PARAMS, ADS, FEATURE and WA stay 0 until the log
// buffer and ADS exist. Indices and bits from xe_guc_fwif.h.
constexpr uint32_t LB_GUC_CTL_LOG_PARAMS = 0, LB_GUC_CTL_WA = 1, LB_GUC_CTL_FEATURE = 2;
constexpr uint32_t LB_GUC_CTL_DEBUG = 3, LB_GUC_CTL_ADS = 4, LB_GUC_CTL_DEVID = 5;
constexpr uint32_t LB_GUC_LOG_DISABLED = 1u << 6;
// guc_init_params_post_hwconfig() for the reload: the minimal set plus
// FEATURE = ENABLE_LITE_RESTORE (SLPC stays off, as with skip_guc_pc, because
// nothing here starts GuC power management) and WA = DUAL_QUEUE when the GT
// has compute engines (needs_wa_dual_queue for GRAPHICS_VERx100 >= 1270).
// No other GuC WA flag matches graphics 20.04 past A0 in xe_wa_oob.rules.
constexpr uint32_t LB_GUC_CTL_ENABLE_LITE_RESTORE = 1u << 4, LB_GUC_WA_DUAL_QUEUE = 1u << 11;
LNL_API uint32_t lb_guc_load_params_full(uint32_t deviceId, uint32_t revisionId, uint32_t ccsMask,
                                        uint32_t *params, uint32_t count);
LNL_API uint32_t lb_guc_load_params_minimal(uint32_t deviceId, uint32_t revisionId,
                                           uint32_t *params, uint32_t count);
// The register set a GuC load plan may touch; native adapters filter with it.
LNL_API int lb_guc_load_register_allowed(uint32_t offset);
// Build the ordered load plan for the primary GT. The firmware image is
// parsed here with lb_guc_parse_css() rather than trusted from the caller; its
// RSA bytes are copied into the plan when the key fits the 64 scratch
// registers, otherwise the plan points the boot ROM at their GGTT address.
// Failure leaves every output byte unchanged.
LNL_API uint32_t lb_guc_load_plan(const LBGucLoadInput *input,
                                 const uint8_t *firmware, uint64_t firmwareBytes,
                                 LBGucLoadPlan *out, uint32_t outputBytes);
// Judge an executor's observations, one value per verify or poll step in plan
// order: the readback of each WriteVerify, DMA_CTRL after the DMA poll and the
// last GUC_STATUS. `elapsedUs` gives the time each poll took. Names the first
// failing step; a failure in the status poll fills `status`.
LNL_API uint32_t lb_guc_load_evaluate(const LBGucLoadPlan *plan, const uint32_t *observed,
                                     const uint32_t *elapsedUs, uint32_t count,
                                     uint32_t *failedStep, LBGucLoadStatus *status);
// Run a plan through register callbacks while the caller holds forcewake.
// Every offset is checked against the GuC load register set before the first
// access; reads go through `io`, which must apply the LNL read flush itself.
// Polls sleep LB_GUC_EXEC_POLL_US between reads and stop on their timeout or a
// non-monotonic clock. A failed verify stops the run; a DMA poll failure still
// clears UOS_MOVE as uc_fw_xfer() does, then stops. The observations are then
// judged by lb_guc_load_evaluate(), whose result becomes the run result.
LNL_API uint32_t lb_guc_load_execute(const LBGucLoadPlan *plan, const LBForceWakeState *wake,
                                    const LBRegisterIO *io, LBGucLoadRun *run,
                                    uint32_t runBytes);
}
