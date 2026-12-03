// SPDX-License-Identifier: GPL-3.0-only
// Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
// Register offsets, fields, WOPCM layout, step order, timeouts and status codes
// are derived from Intel MIT source (Linux v6.17 Xe driver); see
// ../docs/ARC_PORT_SOURCES.json and ../LICENSES/MIT-Intel.txt.
#include "lb_guc_load.h"

namespace {
bool valid_span(const void *pointer, uint64_t bytes) {
    const uintptr_t start = reinterpret_cast<uintptr_t>(pointer);
    return pointer && bytes && bytes <= UINTPTR_MAX - start;
}
bool overlap(const void *a, uint64_t aBytes, const void *b, uint64_t bBytes) {
    const uintptr_t aStart = reinterpret_cast<uintptr_t>(a);
    const uintptr_t bStart = reinterpret_cast<uintptr_t>(b);
    return aStart < bStart + bBytes && bStart < aStart + aBytes;
}
constexpr uint32_t masked_enable(uint32_t bits) { return (bits << 16) | bits; }
constexpr uint32_t masked_disable(uint32_t bits) { return bits << 16; }
uint32_t read_le32(const uint8_t *data) {
    return uint32_t(data[0]) | (uint32_t(data[1]) << 8) | (uint32_t(data[2]) << 16) |
           (uint32_t(data[3]) << 24);
}

// guc_load_done(): terminal ukernel codes first, then boot ROM codes.
bool ukernel_failed(uint32_t code) {
    switch (code) {
    case 0x02: case 0x03: case 0x04: case 0x07: case 0x60:
    case 0x70: case 0x71: case 0x73: case 0x74: return true;
    default: return false;
    }
}
bool bootrom_failed(uint32_t code) {
    switch (code) {
    case 0x13: case 0x50: case 0x73: case 0x74: case 0x75:
    case 0x77: case 0x79: case 0x7A: case 0x7E: case 0x2B: return true;
    default: return false;
    }
}

// __check_layout() with no HuC: this port never loads one.
bool wopcm_layout_fits(uint32_t wopcmSize, uint32_t base, uint32_t size, uint64_t upload) {
    const uint32_t usable = wopcmSize - LB_WOPCM_HW_CTX_RESERVED;
    return base < usable && size <= usable - base &&
           upload + LB_WOPCM_GUC_RESERVED + LB_WOPCM_GUC_STACK_RESERVED <= size &&
           base >= LB_WOPCM_RESERVED;
}

struct Builder {
    LBGucLoadPlan &plan;
    void add(uint32_t op, uint32_t offset, uint32_t value, uint32_t mask = 0,
             uint32_t expected = 0, uint32_t timeoutUs = 0) {
        plan.steps[plan.stepCount++] = {op, offset, value, mask, expected, timeoutUs};
        if (op == LBGucStepWriteVerify || op == LBGucStepPollClear || op == LBGucStepPollStatus)
            ++plan.observedSteps;
    }
};

// The verdict on one observation, shared by the evaluator and the executor.
uint32_t judge(const LBGucStep &step, uint32_t value, uint32_t elapsed, LBGucLoadStatus *status) {
    if (step.op == LBGucStepWriteVerify)
        return (value & step.mask) == step.expected ? LBGucLoadOK : LBGucLoadReadback;
    if (step.op == LBGucStepPollClear)
        return (value & step.mask) || elapsed > step.timeoutUs ? LBGucLoadDmaTimeout : LBGucLoadOK;
    LBGucLoadStatus decoded{};
    lb_guc_load_status(value, &decoded);
    *status = decoded;
    return decoded.state == LBGucLoadReady ? LBGucLoadOK :
           decoded.state == LBGucLoadError ? LBGucLoadFailed : LBGucLoadTimeout;
}

// Exactly the registers a GuC load plan may touch, and nothing else.
bool allowed_offset(uint32_t offset) {
    if (offset & 3) return false;
    return offset == LB_GUC_STATUS || offset == LB_GUC_WOPCM_SIZE ||
           offset == LB_GUC_SHIM_CONTROL || offset == LB_GUC_DMA_WOPCM_OFFSET ||
           offset == LB_GUC_PMINTRMSK || offset == LB_GUC_GT_PM_CONFIG ||
           (offset >= LB_GUC_SOFT_SCRATCH0 &&
            offset < LB_GUC_SOFT_SCRATCH0 + 4 * (1 + LB_GUC_CTL_MAX_DWORDS)) ||
           (offset >= LB_GUC_UOS_RSA_SCRATCH0 &&
            offset < LB_GUC_UOS_RSA_SCRATCH0 + 4 * LB_GUC_RSA_SCRATCH_COUNT) ||
           (offset >= LB_GUC_DMA_ADDR_0_LOW && offset <= LB_GUC_DMA_CTRL);
}

struct Exec {
    const LBRegisterIO *io;
    LBGucLoadRun &run;
    uint32_t read(uint32_t offset, uint32_t *value) {
        if (run.reads == UINT32_MAX || !io->read32(io->context, offset, value)) return LBGucLoadIO;
        ++run.reads;
        // All ones is a device that fell off the bus, never a register value.
        return *value == UINT32_MAX ? LBGucLoadIO : LBGucLoadOK;
    }
    uint32_t write(uint32_t offset, uint32_t value) {
        if (run.writes == UINT32_MAX || !io->write32(io->context, offset, value)) return LBGucLoadIO;
        ++run.writes;
        return LBGucLoadOK;
    }
    // Poll until the step is satisfied or its timeout passes; the verdict is
    // left to judge(). The iteration bound also guards against a stalled clock.
    uint32_t poll(const LBGucStep &step, uint32_t *value, uint32_t *elapsed) {
        const uint64_t begin = io->nowUs(io->context);
        uint64_t previous = begin;
        const uint32_t limit = step.timeoutUs / LB_GUC_EXEC_POLL_US + 2;
        for (uint32_t i = 0; i < limit; ++i) {
            const uint32_t status = read(step.offset, value);
            if (status) return status;
            ++run.polls;
            const uint64_t now = io->nowUs(io->context);
            if (now < previous) return LBGucLoadClock;
            previous = now;
            *elapsed = now - begin > UINT32_MAX ? UINT32_MAX : uint32_t(now - begin);
            bool done;
            if (step.op == LBGucStepPollClear) {
                done = !(*value & step.mask);
            } else {
                LBGucLoadStatus decoded{};
                lb_guc_load_status(*value, &decoded);
                done = decoded.state != LBGucLoadPending;
            }
            if (done || *elapsed >= step.timeoutUs) return LBGucLoadOK;
            if (!io->sleepUs(io->context, LB_GUC_EXEC_POLL_US)) return LBGucLoadIO;
        }
        return LBGucLoadOK;
    }
};

uint32_t check_plan(const LBGucLoadPlan *plan) {
    if (!valid_span(plan, sizeof(*plan))) return LBGucLoadBadInput;
    if (plan->abi != LB_GUC_LOAD_ABI || plan->structBytes != sizeof(LBGucLoadPlan) ||
        plan->graphicsVerX100 != LB_GUC_LOAD_LNL_VERX100 || !plan->stepCount ||
        plan->stepCount > LB_GUC_LOAD_MAX_STEPS || plan->hardwareProgrammed ||
        plan->firmwareRunning || plan->requiredQualifications != LB_GUC_LOAD_REQUIRED_QUALIFICATIONS)
        return LBGucLoadBadInput;
    uint32_t observed = 0;
    for (uint32_t i = 0; i < plan->stepCount; ++i) {
        const uint32_t op = plan->steps[i].op;
        if (op < LBGucStepWrite || op > LBGucStepPollStatus) return LBGucLoadBadInput;
        observed += op >= LBGucStepWriteVerify;
    }
    // The plan ends with exactly one status poll.
    if (observed != plan->observedSteps ||
        plan->steps[plan->stepCount - 1].op != LBGucStepPollStatus) return LBGucLoadBadInput;
    return LBGucLoadOK;
}
}  // namespace

extern "C" uint32_t lb_guc_load_status(uint32_t status, LBGucLoadStatus *out) {
    if (!out) return LBGucLoadBadInput;
    LBGucLoadStatus result{};
    result.bootrom = (status & LB_GUC_STATUS_BOOTROM_MASK) >> LB_GUC_STATUS_BOOTROM_SHIFT;
    result.ukernel = (status & LB_GUC_STATUS_UKERNEL_MASK) >> LB_GUC_STATUS_UKERNEL_SHIFT;
    result.mia = (status >> LB_GUC_STATUS_MIA_SHIFT) & 7;
    result.auth = status >> LB_GUC_STATUS_AUTH_SHIFT;
    result.inReset = status & 1;
    result.state = result.ukernel == LB_GUC_UKERNEL_READY ? LBGucLoadReady :
                   ukernel_failed(result.ukernel) || bootrom_failed(result.bootrom)
                       ? LBGucLoadError : LBGucLoadPending;
    *out = result;
    return LBGucLoadOK;
}

extern "C" uint32_t lb_guc_load_plan(const LBGucLoadInput *input,
                                     const uint8_t *firmware, uint64_t firmwareBytes,
                                     LBGucLoadPlan *out, uint32_t outputBytes) {
    if (!valid_span(input, sizeof(*input)) || !valid_span(out, sizeof(*out)) ||
        outputBytes != sizeof(LBGucLoadPlan) || !valid_span(firmware, firmwareBytes) ||
        overlap(out, sizeof(*out), input, sizeof(*input)) ||
        overlap(out, sizeof(*out), firmware, firmwareBytes)) return LBGucLoadBadInput;
    if (input->abi != LB_GUC_LOAD_ABI || input->structBytes != sizeof(LBGucLoadInput) ||
        input->reserved) return LBGucLoadBadInput;
    if (input->graphicsVerX100 != LB_GUC_LOAD_LNL_VERX100) return LBGucLoadPlatform;
    if (input->mappedBarBytes < LB_GUC_LOAD_MIN_BAR) return LBGucLoadRange;

    LBGuCFirmwareLayout layout{};
    if (lb_guc_parse_css(firmware, firmwareBytes, &layout)) return LBGucLoadFirmware;
    // guc_xfer_rsa(): a key up to 256 bytes must fill all 64 scratch registers.
    const bool rsaInMemory = layout.rsaBytes > LB_GUC_RSA_MMIO_MAX_BYTES;
    if (!rsaInMemory && layout.rsaBytes != LB_GUC_RSA_MMIO_MAX_BYTES) return LBGucLoadFirmware;

    const uint64_t ggtt = input->firmwareGgtt;
    if ((ggtt & 0xFFF) || ggtt < LB_GUC_GGTT_BOTTOM || ggtt >= LB_GUC_GGTT_TOP ||
        firmwareBytes > LB_GUC_GGTT_TOP - ggtt) return LBGucLoadRange;

    // xe_wopcm_init(): keep a fully locked partition, else compute one. A
    // half-locked pair is refused here; upstream would try to rewrite it.
    const bool sizeLocked = input->wopcmSizeRegister & LB_GUC_WOPCM_SIZE_LOCKED;
    const bool baseValid = input->wopcmOffsetRegister & LB_GUC_WOPCM_OFFSET_VALID;
    if (sizeLocked != baseValid) return LBGucLoadWopcm;
    uint32_t wopcmSize = LB_WOPCM_SIZE, base, size;
    if (sizeLocked) {
        wopcmSize = LB_WOPCM_MAX_SIZE;
        base = input->wopcmOffsetRegister & LB_GUC_WOPCM_OFFSET_MASK;
        size = input->wopcmSizeRegister & LB_GUC_WOPCM_SIZE_MASK;
    } else {
        const uint32_t align = 1u << LB_GUC_WOPCM_OFFSET_SHIFT;
        base = (LB_WOPCM_RESERVED + align - 1) & ~(align - 1);
        size = (wopcmSize - LB_WOPCM_HW_CTX_RESERVED - base) & LB_GUC_WOPCM_SIZE_MASK;
    }
    if (!base || !size || !wopcm_layout_fits(wopcmSize, base, size, layout.uploadBytes))
        return LBGucLoadWopcm;

    LBGucLoadPlan plan{};
    plan.abi = LB_GUC_LOAD_ABI;
    plan.structBytes = uint32_t(sizeof(LBGucLoadPlan));
    plan.graphicsVerX100 = input->graphicsVerX100;
    plan.rsaInMemory = rsaInMemory;
    plan.wopcmPreLocked = sizeLocked;
    plan.wopcmBase = base;
    plan.wopcmSize = size;
    plan.uploadBytes = uint32_t(layout.uploadBytes);
    plan.shimControl = LB_GUC_SHIM_READ_CACHE_LOGIC | LB_GUC_SHIM_READ_CACHE_SRAM |
                       LB_GUC_SHIM_READ_CACHE_WOPCM | LB_GUC_SHIM_MIA_CLOCK_GATING |
                       (LB_GUC_XE2_MOCS_UC_INDEX << LB_GUC_SHIM_MOCS_SHIFT);
    plan.requiredQualifications = LB_GUC_LOAD_REQUIRED_QUALIFICATIONS;
    Builder b{plan};
    if (!sizeLocked) {
        // __wopcm_init_regs(): write and verify, size first; no HuC agent.
        b.add(LBGucStepWriteVerify, LB_GUC_WOPCM_SIZE, size,
              LB_GUC_WOPCM_SIZE_MASK | LB_GUC_WOPCM_SIZE_LOCKED, size | LB_GUC_WOPCM_SIZE_LOCKED);
        b.add(LBGucStepWriteVerify, LB_GUC_DMA_WOPCM_OFFSET, base,
              LB_GUC_WOPCM_OFFSET_MASK | LB_GUC_WOPCM_OFFSET_VALID, base | LB_GUC_WOPCM_OFFSET_VALID);
    }
    // guc_write_params()
    b.add(LBGucStepWrite, LB_GUC_SOFT_SCRATCH0, 0);
    for (uint32_t i = 0; i < LB_GUC_CTL_MAX_DWORDS; ++i)
        b.add(LBGucStepWrite, LB_GUC_SOFT_SCRATCH0 + 4 * (1 + i), input->params[i]);
    // guc_prepare_xfer()
    b.add(LBGucStepWrite, LB_GUC_SHIM_CONTROL, plan.shimControl);
    b.add(LBGucStepWrite, LB_GUC_GT_PM_CONFIG, LB_GUC_GT_DOORBELL_ENABLE);
    b.add(LBGucStepRmw, LB_GUC_PMINTRMSK, 0, LB_GUC_ARAT_EXPIRED_INTRMSK);
    // guc_xfer_rsa()
    if (rsaInMemory) {
        b.add(LBGucStepWrite, LB_GUC_UOS_RSA_SCRATCH0, uint32_t(ggtt + layout.rsaOffset));
    } else {
        for (uint32_t i = 0; i < LB_GUC_RSA_SCRATCH_COUNT; ++i)
            b.add(LBGucStepWrite, LB_GUC_UOS_RSA_SCRATCH0 + 4 * i,
                  read_le32(firmware + layout.rsaOffset + 4 * i));
    }
    // uc_fw_xfer(): CSS header plus uCode from GGTT to WOPCM 0x2000.
    b.add(LBGucStepWrite, LB_GUC_DMA_ADDR_0_LOW, uint32_t(ggtt));
    b.add(LBGucStepWrite, LB_GUC_DMA_ADDR_0_HIGH, uint32_t(ggtt >> 32) | LB_GUC_DMA_SPACE_GGTT);
    b.add(LBGucStepWrite, LB_GUC_DMA_ADDR_1_LOW, LB_GUC_UCODE_WOPCM_OFFSET);
    b.add(LBGucStepWrite, LB_GUC_DMA_ADDR_1_HIGH, LB_GUC_DMA_SPACE_WOPCM);
    b.add(LBGucStepWrite, LB_GUC_DMA_COPY_SIZE, plan.uploadBytes);
    b.add(LBGucStepWrite, LB_GUC_DMA_CTRL, masked_enable(LB_GUC_DMA_UOS_MOVE | LB_GUC_DMA_START));
    b.add(LBGucStepPollClear, LB_GUC_DMA_CTRL, 0, LB_GUC_DMA_START, 0, LB_GUC_DMA_TIMEOUT_US);
    b.add(LBGucStepWrite, LB_GUC_DMA_CTRL, masked_disable(LB_GUC_DMA_UOS_MOVE));
    // guc_wait_ucode()
    b.add(LBGucStepPollStatus, LB_GUC_STATUS, 0,
          LB_GUC_STATUS_UKERNEL_MASK | LB_GUC_STATUS_BOOTROM_MASK, 0, LB_GUC_LOAD_TIMEOUT_US);
    *out = plan;
    return LBGucLoadOK;
}

extern "C" uint32_t lb_guc_load_evaluate(const LBGucLoadPlan *plan, const uint32_t *observed,
                                         const uint32_t *elapsedUs, uint32_t count,
                                         uint32_t *failedStep, LBGucLoadStatus *status) {
    const uint32_t valid = check_plan(plan);
    if (valid) return valid;
    if (!failedStep || !status || count != plan->observedSteps ||
        !valid_span(observed, uint64_t(count) * 4) || !valid_span(elapsedUs, uint64_t(count) * 4))
        return LBGucLoadBadInput;
    uint32_t k = 0;
    for (uint32_t i = 0; i < plan->stepCount; ++i) {
        if (plan->steps[i].op < LBGucStepWriteVerify) continue;
        const uint32_t result = judge(plan->steps[i], observed[k], elapsedUs[k], status);
        ++k;
        if (result) {
            *failedStep = i;
            return result;
        }
    }
    *failedStep = UINT32_MAX;
    return LBGucLoadOK;
}

extern "C" uint32_t lb_guc_load_execute(const LBGucLoadPlan *plan, const LBForceWakeState *wake,
                                        const LBRegisterIO *io, LBGucLoadRun *out,
                                        uint32_t runBytes) {
    const uint32_t valid = check_plan(plan);
    if (valid) return valid;
    if (!valid_span(out, sizeof(*out)) || runBytes != sizeof(LBGucLoadRun) ||
        overlap(out, sizeof(*out), plan, sizeof(*plan)) || !io || !io->context ||
        !io->read32 || !io->write32 || !io->sleepUs || !io->nowUs) return LBGucLoadBadInput;
    // The caller's lease must be the live, resolved one lb_forcewake_get() made.
    if (!lb_forcewake_held(wake)) return LBGucLoadNotAwake;
    if (plan->observedSteps > LB_GUC_LOAD_MAX_OBSERVED) return LBGucLoadBadInput;
    for (uint32_t i = 0; i < plan->stepCount; ++i)
        if (!allowed_offset(plan->steps[i].offset) ||
            (plan->steps[i].op == LBGucStepPollStatus) != (plan->steps[i].offset == LB_GUC_STATUS))
            return LBGucLoadPolicy;

    LBGucLoadRun run{};
    run.abi = LB_GUC_LOAD_ABI;
    run.structBytes = uint32_t(sizeof(LBGucLoadRun));
    run.failedStep = UINT32_MAX;
    Exec exec{io, run};
    for (uint32_t i = 0; i < plan->stepCount && !run.result; ++i) {
        const LBGucStep &step = plan->steps[i];
        uint32_t value = 0, elapsed = 0, status = LBGucLoadOK;
        switch (step.op) {
        case LBGucStepWrite:
            status = exec.write(step.offset, step.value);
            break;
        case LBGucStepRmw:
            status = exec.read(step.offset, &value);
            if (!status) status = exec.write(step.offset, (value & ~step.mask) | step.value);
            break;
        case LBGucStepWriteVerify:
            status = exec.write(step.offset, step.value);
            if (!status) status = exec.read(step.offset, &value);
            break;
        default:
            status = exec.poll(step, &value, &elapsed);
            break;
        }
        if (!status && step.op >= LBGucStepWriteVerify) {
            run.observed[run.observedCount] = value;
            run.elapsedUs[run.observedCount++] = elapsed;
            status = judge(step, value, elapsed, &run.status);
            // uc_fw_xfer() clears UOS_MOVE even when the DMA did not finish.
            if (status == LBGucLoadDmaTimeout && i + 1 < plan->stepCount &&
                plan->steps[i + 1].op == LBGucStepWrite &&
                plan->steps[i + 1].offset == LB_GUC_DMA_CTRL &&
                !exec.write(LB_GUC_DMA_CTRL, plan->steps[i + 1].value)) run.dmaDisabled = 1;
        }
        if (step.op == LBGucStepWrite && step.offset == LB_GUC_DMA_CTRL &&
            step.value == (LB_GUC_DMA_UOS_MOVE << 16) && !status) run.dmaDisabled = 1;
        ++run.stepsExecuted;
        if (status) {
            run.result = status;
            run.failedStep = i;
        }
    }
    *out = run;
    return run.result;
}

extern "C" int lb_guc_load_register_allowed(uint32_t offset) { return allowed_offset(offset); }

extern "C" uint32_t lb_guc_load_params_minimal(uint32_t deviceId, uint32_t revisionId,
                                              uint32_t *params, uint32_t count) {
    if (!params || count != LB_GUC_CTL_MAX_DWORDS || deviceId > 0xFFFF || revisionId > 0xFF ||
        !valid_span(params, uint64_t(count) * 4) || (reinterpret_cast<uintptr_t>(params) & 3))
        return LBGucLoadBadInput;
    for (uint32_t i = 0; i < count; ++i) params[i] = 0;
    params[LB_GUC_CTL_DEBUG] = LB_GUC_LOG_DISABLED;
    params[LB_GUC_CTL_DEVID] = (deviceId << 16) | revisionId;
    return LBGucLoadOK;
}

extern "C" uint32_t lb_guc_load_params_full(uint32_t deviceId, uint32_t revisionId, uint32_t ccsMask,
                                           uint32_t *params, uint32_t count) {
    if (ccsMask > 0xF) return LBGucLoadBadInput;
    const uint32_t status = lb_guc_load_params_minimal(deviceId, revisionId, params, count);
    if (status != LBGucLoadOK) return status;
    params[LB_GUC_CTL_FEATURE] = LB_GUC_CTL_ENABLE_LITE_RESTORE;
    params[LB_GUC_CTL_WA] = ccsMask ? LB_GUC_WA_DUAL_QUEUE : 0;
    return LBGucLoadOK;
}
