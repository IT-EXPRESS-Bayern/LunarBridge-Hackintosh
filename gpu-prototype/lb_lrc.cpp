// SPDX-License-Identifier: GPL-3.0-only
// Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
// Layout, register offsets, control values, descriptor bits and the first ring
// instruction are derived from Intel MIT source (Linux v6.17 Xe driver); see
// ../docs/ARC_PORT_SOURCES.json and ../LICENSES/MIT-Intel.txt.
#include "lb_lrc.h"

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
bool page_aligned(uint64_t value) { return (value & (LB_GPU_PAGE - 1)) == 0; }

// _MASKED_BIT_ENABLE(bits): the mask goes into the upper half of the dword.
constexpr uint32_t masked_enable(uint32_t bits) { return (bits << 16) | bits; }
// _MASKED_BIT_DISABLE(bits): same mask, data bits cleared.
constexpr uint32_t masked_disable(uint32_t bits) { return bits << 16; }

// Engine context image pages beyond the PPHWSP page, from xe_gt_lrc_size()
// for GRAPHICS_VER >= 20.
uint32_t image_pages(uint32_t engineClass) {
    switch (engineClass) {
    case LBLrcRenderClass: return 3;
    case LBLrcComputeClass: return 2;
    default: return 0;
    }
}
// The context image is addressed in dwords; its own writes must stay inside it.
uint32_t highest_write_index() {
    uint32_t highest = LB_CTX_CONTEXT_CONTROL;
    const uint32_t indices[] = {LB_CTX_RING_HEAD, LB_CTX_RING_TAIL, LB_CTX_RING_START,
                                LB_CTX_RING_CTL, LB_CTX_TIMESTAMP, LB_CTX_TIMESTAMP_UDW,
                                LB_CTX_ASID, LB_CTX_PDP0_UDW, LB_CTX_PDP0_LDW,
                                LB_CTX_RING_MI_MODE};
    for (uint32_t index : indices)
        if (index > highest) highest = index;
    return highest;
}
}  // namespace

extern "C" uint32_t lb_lrc_layout(uint32_t engineClass, uint64_t ringBytes,
                                  uint32_t indirectRingState, LBLrcLayout *out,
                                  uint32_t outputBytes) {
    if (!out || outputBytes != sizeof(LBLrcLayout) || !valid_span(out, sizeof(*out)))
        return LBLrcInput;
    if (reinterpret_cast<uintptr_t>(out) & 7) return LBLrcAlignment;
    if (indirectRingState > 1) return LBLrcInput;
    // No graphics_desc at the pinned revision sets has_indirect_ring_state, so
    // the indirect page and its INDIRECT_CTX_* registers stay unported.
    if (indirectRingState) return LBLrcUnsupported;
    const uint32_t pages = image_pages(engineClass);
    if (!pages) return LBLrcEngine;
    if (!page_aligned(ringBytes) || ringBytes < LB_LRC_MIN_RING_BYTES ||
        ringBytes > LB_LRC_MAX_RING_BYTES) return LBLrcRange;
    // xe_lrc_ring_space() masks with (size - 1), so a ring whose size is not a
    // power of two would compute wrong free space for every submission.
    if (ringBytes & (ringBytes - 1)) return LBLrcRange;

    LBLrcLayout layout{};
    layout.abi = LB_LRC_ABI;
    layout.structBytes = uint32_t(sizeof(LBLrcLayout));
    layout.engineClass = engineClass;
    layout.imagePages = pages;
    // Allocation order upstream: ring, PPHWSP, context image, then the
    // per-context workaround batch at the very end of the object.
    layout.ringOffset = 0;
    layout.ringBytes = ringBytes;
    layout.pphwspOffset = ringBytes;
    layout.imageOffset = ringBytes + LB_LRC_PPHWSP_BYTES;
    layout.imageBytes = uint64_t(pages) * LB_GPU_PAGE;
    layout.totalBytes = ringBytes + LB_LRC_PPHWSP_BYTES + layout.imageBytes +
                        LB_LRC_WA_BB_BYTES;
    layout.waBatchOffset = layout.totalBytes - LB_LRC_WA_BB_BYTES;
    layout.requiredQualifications = LB_LRC_REQUIRED_QUALIFICATIONS;
    *out = layout;
    return LBLrcOK;
}

extern "C" uint32_t lb_lrc_descriptor(uint64_t pphwspGpuAddress, uint32_t privileged,
                                      uint64_t *out) {
    if (!out || privileged > 1 || (reinterpret_cast<uintptr_t>(out) & 7)) return LBLrcInput;
    if (!pphwspGpuAddress || !page_aligned(pphwspGpuAddress)) return LBLrcAlignment;
    // The descriptor carries a 32-bit GGTT address; the global space this
    // driver may use ends at the GuC top boundary.
    if (pphwspGpuAddress >= LB_GGTT_GUC_TOP) return LBLrcRange;
    uint64_t descriptor = LB_LRC_VALID |
        (LB_LRC_LEGACY_64B_CONTEXT << LB_LRC_ADDRESSING_MODE_SHIFT);
    // The software-context-id window must stay clear: an execlist submission
    // fills it, and the GuC path expects exactly these bits and no others.
    const uint64_t softwareContextIdMask =
        ((uint64_t(1) << LB_LRC_SW_CTX_ID_WIDTH) - 1) << LB_LRC_SW_CTX_ID_SHIFT;
    // Upstream sets LRC_PRIVILEGE whenever the context has a VM, which for
    // this port is always: there is no global-GTT-only context here.
    if (privileged) descriptor |= LB_LRC_PRIVILEGE;
    descriptor |= pphwspGpuAddress;
    if (descriptor & softwareContextIdMask) return LBLrcPolicy;
    *out = descriptor;
    return LBLrcOK;
}

extern "C" uint32_t lb_lrc_build(const LBLrcLayout *layout, uint64_t ggttAddress,
                                 uint64_t pageDirectoryAddress, uint32_t asid,
                                 uint32_t ringTail, LBLrcImage *out, uint32_t outputBytes) {
    if (!out || outputBytes != sizeof(LBLrcImage) || !valid_span(out, sizeof(*out)) ||
        !layout || !valid_span(layout, sizeof(*layout))) return LBLrcInput;
    if ((reinterpret_cast<uintptr_t>(out) | reinterpret_cast<uintptr_t>(layout)) & 7)
        return LBLrcAlignment;
    if (overlap(out, sizeof(*out), layout, sizeof(*layout))) return LBLrcAliasing;
    if (layout->abi != LB_LRC_ABI || layout->structBytes != sizeof(LBLrcLayout) ||
        layout->reserved[0] || layout->reserved[1] || layout->reserved[2])
        return LBLrcAbi;

    // Recompute the layout from its own inputs: a caller-supplied layout is
    // never trusted to describe a consistent allocation.
    LBLrcLayout expected{};
    const uint32_t status = lb_lrc_layout(layout->engineClass, layout->ringBytes, 0,
                                          &expected, uint32_t(sizeof(expected)));
    if (status) return status;
    if (expected.totalBytes != layout->totalBytes || expected.ringOffset != layout->ringOffset ||
        expected.pphwspOffset != layout->pphwspOffset || expected.imageOffset != layout->imageOffset ||
        expected.imageBytes != layout->imageBytes || expected.waBatchOffset != layout->waBatchOffset ||
        expected.imagePages != layout->imagePages ||
        expected.requiredQualifications != layout->requiredQualifications) return LBLrcAbi;

    if (!ggttAddress || !page_aligned(ggttAddress)) return LBLrcAlignment;
    if (ggttAddress >= LB_GGTT_GUC_TOP ||
        layout->totalBytes > LB_GGTT_GUC_TOP - ggttAddress) return LBLrcRange;
    // The whole allocation must sit above the reserved low GGTT window that
    // the GGTT planner keeps for firmware.
    if (ggttAddress < LB_GGTT_RESERVED_LOW) return LBLrcPolicy;
    if (!pageDirectoryAddress || !page_aligned(pageDirectoryAddress) ||
        pageDirectoryAddress >= LB_GPU_DMA_LIMIT) return LBLrcRange;
    // has_asid is set for Xe2, and upstream writes CTX_ASID for every context
    // that has a VM; a zero id would silently share address-space state.
    if (!asid) return LBLrcInput;
    // The tail is a byte offset inside the ring, but RING_TAIL only encodes
    // bits 20:3: a tail that is not 8-byte aligned would lose its low bits,
    // and one beyond TAIL_ADDR could not be expressed at all.
    if (ringTail >= layout->ringBytes || (ringTail & (LB_LRC_TAIL_ALIGNMENT - 1)) ||
        ringTail > LB_LRC_TAIL_LIMIT) return LBLrcRange;

    const uint64_t pphwspAddress = ggttAddress + layout->pphwspOffset;
    const uint64_t ringAddress = ggttAddress + layout->ringOffset;
    uint64_t descriptor = 0;
    const uint32_t descriptorStatus = lb_lrc_descriptor(pphwspAddress, 1, &descriptor);
    if (descriptorStatus) return descriptorStatus;
    // The PPGTT root uses the directory encoding with the write-back PAT index
    // the PAT port programs; GGTT and PPGTT formats are not interchangeable.
    uint64_t pageDirectoryEntry = 0;
    const uint32_t pdeStatus = lb_xe2_page_entry(LBPpgttDirectory, pageDirectoryAddress,
                                                 LB_PAT_INDEX_WB, 1, &pageDirectoryEntry);
    if (pdeStatus) return LBLrcRange;

    LBLrcImage image{};
    image.abi = LB_LRC_ABI;
    image.structBytes = uint32_t(sizeof(LBLrcImage));
    image.engineClass = layout->engineClass;
    image.contextControl = masked_enable(LB_CTX_CTRL_INHIBIT_SYN_CTX_SWITCH |
                                         LB_CTX_CTRL_ENGINE_CTX_RESTORE_INHIBIT);
    image.ringControl = uint32_t(layout->ringBytes - LB_GPU_PAGE) | LB_RING_VALID;
    image.asid = asid;
    image.descriptor = descriptor;
    image.pphwspGpuAddress = pphwspAddress;
    image.ringGpuAddress = ringAddress;
    image.pageDirectoryEntry = pageDirectoryEntry;
    image.seqnoGpuAddress = pphwspAddress + LB_LRC_SEQNO_OFFSET;
    image.requiredQualifications = layout->requiredQualifications;
    image.hardwareBound = 0;
    image.gpuExecuted = 0;

    // Context-image writes in the order upstream performs them.
    image.writes[image.writeCount++] = {LB_CTX_CONTEXT_CONTROL, image.contextControl};
    image.writes[image.writeCount++] = {LB_CTX_RING_START, uint32_t(ringAddress)};
    image.writes[image.writeCount++] = {LB_CTX_RING_HEAD, 0};
    image.writes[image.writeCount++] = {LB_CTX_RING_TAIL, ringTail};
    image.writes[image.writeCount++] = {LB_CTX_RING_CTL, image.ringControl};
    image.writes[image.writeCount++] = {LB_CTX_TIMESTAMP, 0};
    image.writes[image.writeCount++] = {LB_CTX_TIMESTAMP_UDW, 0};
    image.writes[image.writeCount++] = {LB_CTX_PDP0_UDW,
                                        uint32_t(pageDirectoryEntry >> 32)};
    image.writes[image.writeCount++] = {LB_CTX_PDP0_LDW,
                                        uint32_t(pageDirectoryEntry & 0xFFFFFFFFu)};
    image.writes[image.writeCount++] = {LB_CTX_ASID, asid};
    // A from-scratch image goes through empty_lrc_data() upstream, which calls
    // reset_stop_ring(): the ring must not be restored in the stopped state.
    // This port emits no save/restore LRI stream, so the dword carries only
    // this masked clear.
    image.writes[image.writeCount++] = {LB_CTX_RING_MI_MODE,
                                        masked_disable(LB_RING_STOP_RING)};
    // The first ring instruction upstream writes is arbitration enable. It is
    // a single dword, so a NOOP follows: xe_lrc_write_ring() pads to 8 bytes
    // and the tail must land on an 8-byte boundary to be encodable.
    image.prologue[image.prologueDwords++] = LB_MI_ARB_ON_OFF | LB_MI_ARB_ENABLE;
    image.prologue[image.prologueDwords++] = LB_MI_NOOP;
    *out = image;
    return LBLrcOK;
}

extern "C" uint32_t lb_lrc_control_words(uint64_t ringBytes, uint32_t *contextControl,
                                         uint32_t *ringControl) {
    if (!contextControl || !ringControl ||
        ((reinterpret_cast<uintptr_t>(contextControl) |
          reinterpret_cast<uintptr_t>(ringControl)) & 3)) return LBLrcInput;
    if (!page_aligned(ringBytes) || ringBytes < LB_LRC_MIN_RING_BYTES ||
        ringBytes > LB_LRC_MAX_RING_BYTES) return LBLrcRange;
    *contextControl = masked_enable(LB_CTX_CTRL_INHIBIT_SYN_CTX_SWITCH |
                                    LB_CTX_CTRL_ENGINE_CTX_RESTORE_INHIBIT);
    *ringControl = uint32_t(ringBytes - LB_GPU_PAGE) | LB_RING_VALID;
    return LBLrcOK;
}

extern "C" uint32_t lb_lrc_apply(const LBLrcImage *image, uint32_t *imageDwords,
                                 uint32_t dwordCapacity) {
    if (!image || !imageDwords || !dwordCapacity ||
        !valid_span(image, sizeof(*image)) ||
        !valid_span(imageDwords, uint64_t(dwordCapacity) * sizeof(uint32_t)))
        return LBLrcInput;
    if ((reinterpret_cast<uintptr_t>(image) & 7) ||
        (reinterpret_cast<uintptr_t>(imageDwords) & 3)) return LBLrcAlignment;
    if (overlap(imageDwords, uint64_t(dwordCapacity) * sizeof(uint32_t),
                image, sizeof(*image))) return LBLrcAliasing;
    if (image->abi != LB_LRC_ABI || image->structBytes != sizeof(LBLrcImage) ||
        image->reserved || image->hardwareBound || image->gpuExecuted ||
        image->writeCount != LB_LRC_WRITE_COUNT ||
        image->prologueDwords > LB_LRC_MAX_PROLOGUE) return LBLrcAbi;
    // Every write must land inside the caller's buffer; a short buffer is a
    // capacity error, never a partially patched context.
    for (uint32_t i = 0; i < image->writeCount; ++i)
        if (image->writes[i].dwordIndex >= dwordCapacity) return LBLrcCapacity;
    if (highest_write_index() >= dwordCapacity) return LBLrcCapacity;
    for (uint32_t i = 0; i < image->writeCount; ++i)
        imageDwords[image->writes[i].dwordIndex] = image->writes[i].value;
    return LBLrcOK;
}

namespace {
// u8 tables of xe_lrc.c for graphics 20: NOP(x) = 0x80 | x, LRI(n, POSTED) =
// 0x40 | n, REG(x) = x >> 2, REG16(x) = 0x80 | (x >> 9), (x >> 2) & 0x7f.
#define LB_REG16(x) uint8_t(0x80 | ((x) >> 9)), uint8_t(((x) >> 2) & 0x7f)
#define LB_XE2_COMMON \
    0x81, 0x40 | 15, LB_REG16(0x244), 0x034 >> 2, 0x030 >> 2, 0x038 >> 2, 0x03c >> 2, \
    0x168 >> 2, 0x140 >> 2, 0x110 >> 2, 0x1c0 >> 2, 0x1c4 >> 2, 0x1c8 >> 2, 0x180 >> 2, \
    LB_REG16(0x2b4), 0x120 >> 2, 0x124 >> 2, \
    0x81, 0x40 | 9, LB_REG16(0x3a8), LB_REG16(0x3ac), 0x108 >> 2, LB_REG16(0x284), \
    LB_REG16(0x280), LB_REG16(0x27c), LB_REG16(0x278), LB_REG16(0x274), LB_REG16(0x270)
const uint8_t kXe2Rcs[] = {LB_XE2_COMMON, 0x82, 0x40 | 2, LB_REG16(0x5a8), LB_REG16(0x5ac),
                           0x86, 1, 0x0c8 >> 2, 0};
const uint8_t kXe2Xcs[] = {LB_XE2_COMMON, 0};
#undef LB_XE2_COMMON
#undef LB_REG16
}  // namespace

extern "C" uint32_t lb_lrc_skeleton(uint32_t engineClass, uint32_t mmioBase, uint32_t *imageDwords,
                                   uint32_t dwordCapacity, uint32_t *dwords) {
    if (!imageDwords || !dwords || dwordCapacity < LB_LRC_SKELETON_MAX_DWORDS) return LBLrcInput;
    bool known = engineClass == LBLrcRenderClass && mmioBase == LB_RENDER_RING_BASE;
    for (uint32_t base : LB_COMPUTE_RING_BASE)
        known |= engineClass == LBLrcComputeClass && mmioBase == base;
    if (!known) return LBLrcEngine;
    const uint8_t *data = engineClass == LBLrcRenderClass ? kXe2Rcs : kXe2Xcs;
    uint32_t at = 0;
    while (*data) {
        if (*data & 0x80) { at += *data++ & 0x7f; continue; }  // NOP(x): skip
        const uint32_t count = *data & 0x3f, flags = *data >> 6;
        ++data;
        imageDwords[at++] = LB_MI_LOAD_REGISTER_IMM | (2 * count - 1) | LB_MI_LRI_LRM_CS_MMIO |
                            ((flags & 1) ? LB_MI_LRI_FORCE_POSTED : 0);
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t offset = 0;
            uint8_t v;
            do { v = *data++; offset = (offset << 7) | (v & 0x7f); } while (v & 0x80);
            imageDwords[at] = mmioBase + (offset << 2);
            at += 2;
        }
    }
    imageDwords[at++] = LB_MI_BATCH_BUFFER_END | 1u;
    *dwords = at;
    return LBLrcOK;
}

extern "C" uint32_t lb_mi_store_dword_ggtt(uint32_t ggttAddress, uint32_t value,
                                          uint32_t out[LB_MI_STORE_DWORD_DWORDS]) {
    if (!out || (ggttAddress & 3)) return LBLrcInput;
    out[0] = LB_MI_STORE_DATA_IMM | LB_MI_SDI_GGTT | (1 + 3 - 2);
    out[1] = ggttAddress;
    out[2] = 0;
    out[3] = value;
    return LBLrcOK;
}

namespace {
uint32_t pipe_control(uint32_t *dw, uint32_t i, uint32_t group0, uint32_t group1,
                      uint32_t offset, uint32_t value) {
    dw[i++] = LB_GFX_OP_PIPE_CONTROL6 | group0;
    dw[i++] = group1;
    dw[i++] = offset;
    dw[i++] = 0;
    dw[i++] = value;
    dw[i++] = 0;
    return i;
}
}  // namespace

extern "C" uint32_t lb_ring_job_emit(const LBRingJob *job, uint32_t *out, uint32_t capacity,
                                    uint32_t *dwords) {
    if (!job || !out || !dwords || capacity < LB_RING_JOB_MAX_DWORDS ||
        (job->engineClass != LBLrcRenderClass && job->engineClass != LBLrcComputeClass) ||
        !job->pphwspGgtt || (job->pphwspGgtt & (LB_GPU_PAGE - 1)) || !job->seqno ||
        (job->flags & ~(LB_RING_JOB_FLUSH_TLB | LB_RING_JOB_GGTT_BATCH)) ||
        (job->batchAddress & 3) || job->batchAddress >= LB_GPU_VA_LIMIT) return LBLrcInput;
    const bool render = job->engineClass == LBLrcRenderClass;
    const uint32_t mask = render ? 0 : LB_PC_3D_ENGINE_FLAGS;
    uint32_t dw[LB_RING_JOB_MAX_DWORDS], i = 0;
    // emit_copy_timestamp()
    dw[i++] = LB_MI_STORE_REGISTER_MEM | LB_MI_SRM_USE_GGTT | LB_MI_SRM_ADD_CS_OFFSET;
    dw[i++] = LB_RING_CTX_TIMESTAMP;
    dw[i++] = job->pphwspGgtt + LB_LRC_CTX_JOB_TIMESTAMP_OFFSET;
    dw[i++] = 0;
    dw[i++] = LB_MI_ARB_CHECK | (1u << 8) | 1;  // preparser_disable(true)
    // emit_pipe_invalidate()
    uint32_t flags1 = LB_PC_CS_STALL | LB_PC_COMMAND_CACHE_INVALIDATE |
        LB_PC_INSTRUCTION_CACHE_INVALIDATE | LB_PC_TEXTURE_CACHE_INVALIDATE |
        LB_PC_VF_CACHE_INVALIDATE | LB_PC_CONST_CACHE_INVALIDATE |
        LB_PC_STATE_CACHE_INVALIDATE | LB_PC_QW_WRITE | LB_PC_STORE_DATA_INDEX;
    if (job->flags & LB_RING_JOB_FLUSH_TLB) flags1 |= LB_PC_TLB_INVALIDATE;
    flags1 &= ~mask;
    const uint32_t flags0 = flags1 & LB_PC_VF_CACHE_INVALIDATE ? LB_PC0_L3_READ_ONLY_CACHE_INVALIDATE : 0;
    i = pipe_control(dw, i, flags0, flags1, LB_LRC_PPHWSP_FLUSH_INVAL_SCRATCH, 0);
    // Xe2 has no AuxCCS: no aux table invalidation.
    dw[i++] = LB_MI_ARB_CHECK | (1u << 8);  // preparser_disable(false)
    lb_mi_store_dword_ggtt(job->pphwspGgtt + LB_LRC_START_SEQNO_OFFSET, job->seqno, dw + i);
    i += LB_MI_STORE_DWORD_DWORDS;
    // emit_bb_start(): the PPGTT flag only for a job on a VM.
    dw[i++] = LB_MI_BATCH_BUFFER_START | (job->flags & LB_RING_JOB_GGTT_BATCH ? 0 : LB_MI_BB_PPGTT) | (3 - 2);
    dw[i++] = uint32_t(job->batchAddress);
    dw[i++] = uint32_t(job->batchAddress >> 32);
    // emit_render_cache_flush(): Wa_14016712196 (12.55) and Wa_1409600907
    // (12.00-12.50) do not apply to 20.04.
    uint32_t flush = LB_PC_CS_STALL | LB_PC_TILE_CACHE_FLUSH | LB_PC_RENDER_TARGET_CACHE_FLUSH |
                     LB_PC_DEPTH_CACHE_FLUSH | LB_PC_DC_FLUSH_ENABLE | LB_PC_FLUSH_ENABLE;
    flush &= ~mask;
    i = pipe_control(dw, i, LB_PC0_HDC_PIPELINE_FLUSH, flush, 0, 0);
    // emit_pipe_imm_ggtt() of the seqno; LNL has a render engine.
    i = pipe_control(dw, i, 0, LB_PC_CS_STALL | LB_PC_GLOBAL_GTT_IVB | LB_PC_QW_WRITE | LB_PC_FLUSH_ENABLE,
                     job->pphwspGgtt + LB_LRC_SEQNO_OFFSET, job->seqno);
    // emit_user_interrupt()
    dw[i++] = LB_MI_USER_INTERRUPT;
    dw[i++] = LB_MI_ARB_ON_OFF | LB_MI_ARB_ENABLE;
    dw[i++] = LB_MI_ARB_CHECK;
    // emit_pipe_control_to_ring_end(): render only, Wa_16020292621 below B0.
    if (render && job->graphicsRevid < LB_GMD_REVID_B0)
        i = pipe_control(dw, i, 0, LB_PC_LRI_POST_SYNC, job->mmioBase + LB_RING_NOPID, 0);
    if (i & 1) dw[i++] = LB_MI_NOOP;  // xe_lrc_write_ring() pads to a qword
    for (uint32_t k = 0; k < i; ++k) out[k] = dw[k];
    *dwords = i;
    return LBLrcOK;
}

extern "C" uint32_t lb_mi_store_dword_ppgtt(uint64_t gpuAddress, uint32_t value,
                                           uint32_t out[LB_MI_STORE_DWORD_DWORDS]) {
    if (!out || (gpuAddress & 3) || gpuAddress >= LB_GPU_VA_LIMIT) return LBLrcInput;
    out[0] = LB_MI_STORE_DATA_IMM | (1 + 3 - 2);
    out[1] = uint32_t(gpuAddress);
    out[2] = uint32_t(gpuAddress >> 32);
    out[3] = value;
    return LBLrcOK;
}

extern "C" uint32_t lb_engine_enable_writes(uint32_t mmioBase, uint32_t hwspGgtt,
                                           LBEngineWrite out[LB_ENGINE_ENABLE_WRITES]) {
    bool known = mmioBase == LB_RENDER_RING_BASE;
    for (uint32_t base : LB_COMPUTE_RING_BASE) known |= mmioBase == base;
    if (!out || !known || !hwspGgtt || (hwspGgtt & (LB_GPU_PAGE - 1)) ||
        hwspGgtt < LB_GGTT_RESERVED_LOW || hwspGgtt >= LB_GGTT_GUC_TOP) return LBLrcInput;
    // FIELD_SET on a masked register: the field mask in the upper half.
    const uint32_t cctlMask = (0x3fu << 8) | (0x3fu << 1);
    const uint32_t cctl = (LB_XE2_MOCS_UC_INDEX << 8) | (LB_XE2_MOCS_UC_INDEX << 1);
    out[0] = {mmioBase + LB_RING_PSMI_CTL, masked_enable(1u << 12)};
    out[1] = {mmioBase + LB_RING_CMD_CCTL, (cctlMask << 16) | cctl};
    out[2] = {mmioBase + LB_CSFE_CHICKEN1, masked_enable((1u << 7) | (1u << 14) | (1u << 15))};
    out[3] = {mmioBase + LB_RING_HWSTAM, 0xffffffffu};
    out[4] = {mmioBase + LB_RING_HWS_PGA, hwspGgtt};
    out[5] = {mmioBase + LB_RING_MODE, masked_enable(1u << 3)};
    out[6] = {mmioBase + LB_RING_MI_MODE_REG, masked_disable(LB_RING_STOP_RING)};
    return LBLrcOK;
}

extern "C" uint32_t lb_mi_copy_dword_ggtt(uint32_t dstGgtt, uint32_t srcGgtt,
                                         uint32_t out[LB_MI_COPY_DWORD_DWORDS]) {
    if (!out || ((dstGgtt | srcGgtt) & 3)) return LBLrcInput;
    out[0] = LB_MI_COPY_MEM_MEM | LB_MI_COPY_SRC_GGTT | LB_MI_COPY_DST_GGTT;
    out[1] = dstGgtt;
    out[2] = 0;
    out[3] = srcGgtt;
    out[4] = 0;
    return LBLrcOK;
}

namespace {
// xe_hpg_svg_state (xe_lrc.c) as CMD_3DSTATE_* headers from
// instructions/xe_gfxpipe_commands.h; 3DSTATE_DRAWING_RECTANGLE is replaced by
// 3DSTATE_DRAWING_RECTANGLE_FAST on graphics 20 and later.
struct SvgState { uint32_t instr, dwords; };
constexpr SvgState kXe2SvgState[LB_XE2_SVG_STATES] = {
    {0x78150000, 11}, {0x78190000, 11}, {0x781a0000, 11}, {0x78160000, 11}, {0x78090000, 69},
    {0x78550000, 5}, {0x784a0000, 2}, {0x78560000, 3}, {0x78100000, 9}, {0x78260000, 2},
    {0x782b0000, 2}, {0x78580000, 3}, {0x781e0000, 5}, {0x78600000, 8}, {0x78610000, 8},
    {0x78620000, 8}, {0x78630000, 8}, {0x78120000, 4}, {0x786c0000, 6}, {0x78810000, 2},
    {0x78130000, 4}, {0x780f0000, 2}, {0x78210000, 2}, {0x78500000, 5}, {0x786e0000, 4},
    {0x78520000, 6}, {0x780d0000, 2}, {0x781b0000, 9}, {0x78270000, 2}, {0x782c0000, 2},
    {0x78590000, 3}, {0x787c0000, 3}, {0x787d0000, 7}, {0x787e0000, 10}, {0x78800000, 3},
    {0x781c0000, 5}, {0x78790000, 2}, {0x781d0000, 11}, {0x78280000, 2}, {0x782d0000, 2},
    {0x785a0000, 3}, {0x78110000, 10}, {0x78290000, 2}, {0x782e0000, 2}, {0x785b0000, 3},
    {0x78770000, 3}, {0x787b0000, 10}, {0x787f0000, 3}, {0x787a0000, 8}, {0x78000000, 4}};

constexpr uint32_t alu(uint32_t opcode, uint32_t a, uint32_t b) { return (opcode << 20) | (a << 10) | b; }

void add_wa(LBLrcWaPlan *p, uint32_t offset, uint32_t clear, uint32_t set, bool masked) {
    for (uint32_t i = 0; i < p->count; ++i)
        if (p->offset[i] == offset) { p->clear[i] |= clear; p->set[i] |= set; return; }
    uint32_t at = p->count++;
    for (; at && p->offset[at - 1] > offset; --at) {
        p->offset[at] = p->offset[at - 1]; p->clear[at] = p->clear[at - 1];
        p->set[at] = p->set[at - 1]; p->masked[at] = p->masked[at - 1];
    }
    p->offset[at] = offset; p->clear[at] = clear; p->set[at] = set; p->masked[at] = masked ? 1 : 0;
}
}  // namespace

extern "C" uint32_t lb_xe2_lrc_wa_plan(uint32_t engineClass, uint32_t mmioBase, uint32_t graphicsRevid,
                                      uint32_t fuse4, LBLrcWaPlan *plan) {
    if (!plan || (engineClass != LBLrcRenderClass && engineClass != LBLrcComputeClass) ||
        (engineClass == LBLrcRenderClass && mmioBase != LB_RENDER_RING_BASE)) return LBLrcInput;
    bool known = engineClass == LBLrcRenderClass;
    for (uint32_t i = 0; i < 4; ++i) known |= mmioBase == LB_COMPUTE_RING_BASE[i];
    if (!known) return LBLrcInput;
    LBLrcWaPlan p{};
    // lrc_setup DISABLE_WMTP_ON_UNSUPPORTED_HW: CS_CHICKEN1 (masked) field
    // PREEMPT_GPGPU_LEVEL_MASK = THREAD_GROUP_LEVEL, per render/compute engine.
    if (fuse4 & LB_CFEG_WMTP_DISABLE) add_wa(&p, mmioBase + 0x580, 0x6, 0x2, true);
    if (engineClass == LBLrcRenderClass) {
        const bool preB0 = graphicsRevid < LB_GMD_REVID_B0;
        if (preB0) {
            // Wa_16020518922, Wa_14020013138, Wa_16020183090 (A0..B0).
            add_wa(&p, 0x6210, 1u << 31 | 1u << 16 | 1u << 15, 1u << 31 | 1u << 16 | 1u << 15, false);
            add_wa(&p, 0x62a8, 1u << 9 | 1u << 6, 1u << 9 | 1u << 6, true);
            add_wa(&p, 0x5588, 1u << 10, 1u << 10, true);
            add_wa(&p, LB_RENDER_RING_BASE + 0xc0, 1u << 13, 1u << 13, true);
        }
        add_wa(&p, 0x83a8, 1u << 13, 1u << 13, true);                    // Wa_14019386621
        add_wa(&p, 0x7044, 1u << 5, 1u << 5, true);                      // Wa_14019877138
        add_wa(&p, 0x7044, 1u << 10, 1u << 10, true);                    // Wa_14019988906
        add_wa(&p, 0x7010, 1u << 14, 1u << 14, true);                    // Wa_18033852989
        add_wa(&p, 0x6208, 1u << 5, 1u << 5, true);                      // Wa_14021567978
        add_wa(&p, 0x5588, 1u << 10, 1u << 10, true);                    // Wa_14020756599
        add_wa(&p, 0x6210, 1u << 16 | 1u << 15, 1u << 16 | 1u << 15, false);  // Wa_14021490052
        add_wa(&p, 0x62a8, 1u << 9 | 1u << 6, 1u << 9 | 1u << 6, true);
        add_wa(&p, 0x6204, 1u << 6, 1u << 6, true);                      // Wa_15016589081
    }
    for (uint32_t i = 0; i < p.count; ++i) p.rmwCount += p.masked[i] ? 0 : 1;
    *plan = p;
    return LBLrcOK;
}

extern "C" uint32_t lb_xe2_lrc_wa_job(const LBLrcWaPlan *plan, uint32_t engineClass, uint32_t readbackGgtt,
                                     uint32_t *out, uint32_t capacity, uint32_t *dwords) {
    if (!plan || !out || !dwords || capacity < LB_LRC_WA_JOB_MAX_DWORDS || plan->count > LB_LRC_WA_MAX ||
        (engineClass != LBLrcRenderClass && engineClass != LBLrcComputeClass) || (readbackGgtt & 3))
        return LBLrcInput;
    uint32_t i = 0;
    const uint32_t lri = plan->count - plan->rmwCount;
    if (lri) {
        out[i++] = LB_MI_LOAD_REGISTER_IMM | (2 * lri - 1);
        for (uint32_t k = 0; k < plan->count; ++k) {
            if (!plan->masked[k]) continue;
            out[i++] = plan->offset[k];
            out[i++] = (plan->clear[k] << 16) | plan->set[k];
        }
    }
    if (plan->rmwCount) {
        for (uint32_t k = 0; k < plan->count; ++k) {
            if (plan->masked[k]) continue;
            const uint32_t sequence[20] = {
                LB_MI_LOAD_REGISTER_REG | LB_MI_LRR_DST_CS_MMIO, plan->offset[k], LB_CS_GPR0,
                LB_MI_LOAD_REGISTER_IMM | (2 * 2 - 1) | LB_MI_LRI_LRM_CS_MMIO,
                LB_CS_GPR1, plan->clear[k], LB_CS_GPR2, plan->set[k],
                LB_MI_MATH8, alu(0x080, 0x20, 0x0), alu(0x480, 0x21, 0x1), alu(0x102, 0, 0),
                alu(0x180, 0x0, 0x31), alu(0x080, 0x20, 0x0), alu(0x080, 0x21, 0x2), alu(0x103, 0, 0),
                alu(0x180, 0x0, 0x31),
                LB_MI_LOAD_REGISTER_REG | LB_MI_LRR_SRC_CS_MMIO, LB_CS_GPR0, plan->offset[k]};
            for (uint32_t w : sequence) out[i++] = w;
        }
        const uint32_t reset[7] = {LB_MI_LOAD_REGISTER_IMM | (2 * 3 - 1) | LB_MI_LRI_LRM_CS_MMIO,
                                   LB_CS_GPR0, 0, LB_CS_GPR1, 0, LB_CS_GPR2, 0};
        for (uint32_t w : reset) out[i++] = w;
    }
    if (engineClass == LBLrcRenderClass)
        for (const auto &state : kXe2SvgState) {
            out[i] = state.instr | (state.dwords - 2);
            for (uint32_t k = 1; k < state.dwords; ++k) out[i + k] = 0;
            i += state.dwords;
        }
    if (readbackGgtt)
        for (uint32_t k = 0; k < plan->count; ++k) {
            out[i++] = LB_MI_STORE_REGISTER_MEM | LB_MI_SRM_USE_GGTT;
            out[i++] = plan->offset[k];
            out[i++] = readbackGgtt + 4 * k;
            out[i++] = 0;
        }
    out[i++] = LB_MI_BATCH_BUFFER_END;
    if (i & 1) out[i++] = LB_MI_NOOP;
    *dwords = i;
    return LBLrcOK;
}
