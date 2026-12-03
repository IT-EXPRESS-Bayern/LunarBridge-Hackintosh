// SPDX-License-Identifier: GPL-3.0-only
// Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
// Derived from Intel MIT source: Linux v6.17 drivers/gpu/drm/xe/xe_lrc.c,
// regs/xe_lrc_layout.h, regs/xe_engine_regs.h, xe_execlist.c, xe_vm.c and
// instructions/xe_mi_commands.h, Copyright 2021-2024 Intel Corporation.
// Files, hashes and line citations: ../docs/ARC_PORT_SOURCES.json.
// License text: ../LICENSES/MIT-Intel.txt. Own code is GPL-3.0-only.
#pragma once
#include "lb_ggtt_plan.h"
#include "lb_xe2_pat.h"

// Xe2 logical ring context (LRC) for Arc 130V render and compute, ported from
// the Linux Arc driver.
//
// Linux builds this image inside a GEM object it allocates, maps and pins,
// then hands the engine a descriptor. A macOS port has none of that: the image
// has to be built in memory the kext owns, at GGTT addresses the kext reserved
// itself, and every address inside the image is a GGTT address, not a system
// or DMA address. This module is that step: it computes the layout, produces
// the exact context-image dword writes, the ring control word, the PPGTT root
// entry, the first ring instruction and the context descriptor.
//
// It performs NO MMIO, no GGTT write, no submission. A built image is a CPU
// buffer: the GuC has not seen it, and nothing here proves a context runs.
constexpr uint32_t LB_LRC_ABI = 1;
constexpr uint64_t LB_LRC_PPHWSP_BYTES = LB_GPU_PAGE;
constexpr uint64_t LB_LRC_WA_BB_BYTES = LB_GPU_PAGE;
// xe_execlist.c and xe_exec_queue.c both create their LRCs with SZ_16K.
constexpr uint64_t LB_LRC_DEFAULT_RING_BYTES = 16 * 1024;
// RING_CTL_SIZE(size) encodes (size - PAGE_SIZE). A single-page ring would
// encode as zero, which this port refuses rather than interpret; the upper
// bound is this project's own conservative cap, not an upstream limit.
// The size must also be a power of two: xe_lrc_ring_space() computes
// ((head - tail - 1) & (size - 1)) + 1, which is only correct for one.
constexpr uint64_t LB_LRC_MIN_RING_BYTES = 2 * LB_GPU_PAGE;
constexpr uint64_t LB_LRC_MAX_RING_BYTES = 512 * LB_GPU_PAGE;
constexpr uint32_t LB_LRC_MAX_WRITES = 12;
constexpr uint32_t LB_LRC_WRITE_COUNT = 11;
constexpr uint32_t LB_LRC_MAX_PROLOGUE = 4;
// RING_TAIL carries the tail in TAIL_ADDR = bits 20:3, so the tail is
// 8-byte granular and anything in bits 2:0 is lost. RING_HEAD is 4-byte
// granular (HEAD_ADDR = bits 20:2). Upstream reconciles a 4-byte payload with
// that granularity by appending MI_NOOP in xe_lrc_write_ring(), which is why
// the ring prologue here is two dwords, not one.
constexpr uint64_t LB_LRC_TAIL_ALIGNMENT = 8;
constexpr uint64_t LB_LRC_TAIL_LIMIT = 0x1FFFF8;

// Context-image dword indices from regs/xe_lrc_layout.h. Each one is the
// documented "register offset + 1", because the image stores a register
// address followed by its value.
constexpr uint32_t LB_CTX_CONTEXT_CONTROL = 0x02 + 1;
constexpr uint32_t LB_CTX_RING_HEAD = 0x04 + 1;
constexpr uint32_t LB_CTX_RING_TAIL = 0x06 + 1;
constexpr uint32_t LB_CTX_RING_START = 0x08 + 1;
constexpr uint32_t LB_CTX_RING_CTL = 0x0a + 1;
constexpr uint32_t LB_CTX_TIMESTAMP = 0x22 + 1;
constexpr uint32_t LB_CTX_TIMESTAMP_UDW = 0x24 + 1;
constexpr uint32_t LB_CTX_INDIRECT_RING_STATE = 0x26 + 1;
constexpr uint32_t LB_CTX_ASID = 0x2e + 1;
constexpr uint32_t LB_CTX_PDP0_UDW = 0x30 + 1;
constexpr uint32_t LB_CTX_PDP0_LDW = 0x32 + 1;
// lrc_ring_mi_mode() returns 0x70 for GRAPHICS_VERx100 >= 1250, and
// reset_stop_ring() clears STOP_RING in the dword after it. A context built
// from scratch — which is what this port builds — must carry that clear, or
// it could be restored with its ring stopped.
constexpr uint32_t LB_LRC_RING_MI_MODE_XE2 = 0x70;
constexpr uint32_t LB_CTX_RING_MI_MODE = LB_LRC_RING_MI_MODE_XE2 + 1;
constexpr uint32_t LB_RING_STOP_RING = 1u << 8;

// Driver-defined offsets inside the PPHWSP page (xe_lrc.c).
constexpr uint32_t LB_LRC_SEQNO_OFFSET = 512;
constexpr uint32_t LB_LRC_START_SEQNO_OFFSET = LB_LRC_SEQNO_OFFSET + 8;
constexpr uint32_t LB_LRC_CTX_JOB_TIMESTAMP_OFFSET = LB_LRC_START_SEQNO_OFFSET + 8;
constexpr uint32_t LB_LRC_ENGINE_ID_OFFSET = 1024;
constexpr uint32_t LB_LRC_PARALLEL_OFFSET = 2048;

// CTX_CTRL_* bits from regs/xe_engine_regs.h, applied as a masked write
// (_MASKED_BIT_ENABLE puts the mask in the upper half of the dword).
constexpr uint32_t LB_CTX_CTRL_ENGINE_CTX_RESTORE_INHIBIT = 1u << 0;
constexpr uint32_t LB_CTX_CTRL_INHIBIT_SYN_CTX_SWITCH = 1u << 3;
constexpr uint32_t LB_CTX_CTRL_INDIRECT_RING_STATE_ENABLE = 1u << 4;
constexpr uint32_t LB_RING_VALID = 0x00000001;

// Context descriptor bits from xe_lrc.c. LRC_ENGINE_CLASS / LRC_ENGINE_INSTANCE
// are deliberately absent: upstream sets them only below GRAPHICS_VERx100 1250,
// and Lunar Lake is 2004.
// This is the GuC-path descriptor. xe_guc_submit.c registers exactly these
// bits, split into hwlrca_lo/hi. An execlist path would additionally OR a
// software context id into XEHP_SW_CTX_ID (bits 54:39 on Xe2, id 0 reserved
// for the kernel context), which overlaps the pre-1250 engine-instance bits —
// so those upper bits are not free, and this port leaves them clear.
constexpr uint64_t LB_LRC_SW_CTX_ID_SHIFT = 39;
constexpr uint64_t LB_LRC_SW_CTX_ID_WIDTH = 16;
constexpr uint64_t LB_LRC_VALID = 1ull << 0;
constexpr uint64_t LB_LRC_PRIVILEGE = 1ull << 8;
constexpr uint64_t LB_LRC_ADDRESSING_MODE_SHIFT = 3;
constexpr uint64_t LB_LRC_LEGACY_64B_CONTEXT = 3;

// MI_ARB_ON_OFF | MI_ARB_ENABLE: command type 0, opcode 0x8 in bits 28:23.
constexpr uint32_t LB_MI_ARB_ON_OFF = 0x8u << 23;
constexpr uint32_t LB_MI_ARB_ENABLE = 1u << 0;
constexpr uint32_t LB_MI_BATCH_BUFFER_END = 0xAu << 23;
constexpr uint32_t LB_MI_NOOP = 0u;
// MI_LOAD_REGISTER_IMM (opcode 0x22), MI_STORE_DATA_IMM (0x20) and their
// fields from instructions/xe_mi_commands.h and xe_instr_defs.h.
constexpr uint32_t LB_MI_LOAD_REGISTER_IMM = 0x22u << 23;
constexpr uint32_t LB_MI_LRI_LRM_CS_MMIO = 1u << 19, LB_MI_LRI_FORCE_POSTED = 1u << 12;
constexpr uint32_t LB_MI_STORE_DATA_IMM = 0x20u << 23, LB_MI_SDI_GGTT = 1u << 22;
constexpr uint32_t LB_MI_STORE_DWORD_DWORDS = 4;
// MI_COPY_MEM_MEM (opcode 0x2e, 5 dwords) with both addresses in the GGTT.
constexpr uint32_t LB_MI_COPY_MEM_MEM = (0x2eu << 23) | (5 - 2);
constexpr uint32_t LB_MI_COPY_SRC_GGTT = 1u << 22, LB_MI_COPY_DST_GGTT = 1u << 21;
constexpr uint32_t LB_MI_COPY_DWORD_DWORDS = 5;
// xe_ring_ops.c job emission (__emit_job_gen12_render_compute). MI and
// PIPE_CONTROL encodings from instructions/xe_mi_commands.h and
// xe_gpu_commands.h; the scratch dword from xe_lrc.h.
constexpr uint32_t LB_MI_USER_INTERRUPT = 0x2u << 23, LB_MI_ARB_CHECK = 0x5u << 23;
constexpr uint32_t LB_MI_BATCH_BUFFER_START = 0x31u << 23, LB_MI_BB_PPGTT = 1u << 8;
constexpr uint32_t LB_MI_STORE_REGISTER_MEM = (0x24u << 23) | (4 - 2);
constexpr uint32_t LB_MI_SRM_USE_GGTT = 1u << 22, LB_MI_SRM_ADD_CS_OFFSET = 1u << 19;
constexpr uint32_t LB_GFX_OP_PIPE_CONTROL6 = (0x3u << 29) | (0x3u << 27) | (0x2u << 24) | (6 - 2);
constexpr uint32_t LB_PC0_L3_READ_ONLY_CACHE_INVALIDATE = 1u << 10, LB_PC0_HDC_PIPELINE_FLUSH = 1u << 9;
constexpr uint32_t LB_PC_COMMAND_CACHE_INVALIDATE = 1u << 29, LB_PC_TILE_CACHE_FLUSH = 1u << 28;
constexpr uint32_t LB_PC_AMFS_FLUSH = 1u << 25, LB_PC_GLOBAL_GTT_IVB = 1u << 24;
constexpr uint32_t LB_PC_LRI_POST_SYNC = 1u << 23, LB_PC_STORE_DATA_INDEX = 1u << 21;
constexpr uint32_t LB_PC_CS_STALL = 1u << 20, LB_PC_GLOBAL_SNAPSHOT_RESET = 1u << 19;
constexpr uint32_t LB_PC_TLB_INVALIDATE = 1u << 18, LB_PC_PSD_SYNC = 1u << 17;
constexpr uint32_t LB_PC_QW_WRITE = 1u << 14, LB_PC_DEPTH_STALL = 1u << 13;
constexpr uint32_t LB_PC_RENDER_TARGET_CACHE_FLUSH = 1u << 12;
constexpr uint32_t LB_PC_INSTRUCTION_CACHE_INVALIDATE = 1u << 11;
constexpr uint32_t LB_PC_TEXTURE_CACHE_INVALIDATE = 1u << 10, LB_PC_FLUSH_ENABLE = 1u << 7;
constexpr uint32_t LB_PC_DC_FLUSH_ENABLE = 1u << 5, LB_PC_VF_CACHE_INVALIDATE = 1u << 4;
constexpr uint32_t LB_PC_CONST_CACHE_INVALIDATE = 1u << 3, LB_PC_STATE_CACHE_INVALIDATE = 1u << 2;
constexpr uint32_t LB_PC_STALL_AT_SCOREBOARD = 1u << 1, LB_PC_DEPTH_CACHE_FLUSH = 1u << 0;
// PIPE_CONTROL_3D_ENGINE_FLAGS: cleared for compute-class queues.
constexpr uint32_t LB_PC_3D_ENGINE_FLAGS = LB_PC_RENDER_TARGET_CACHE_FLUSH | LB_PC_DEPTH_CACHE_FLUSH |
    LB_PC_TILE_CACHE_FLUSH | LB_PC_DEPTH_STALL | LB_PC_STALL_AT_SCOREBOARD | LB_PC_PSD_SYNC |
    LB_PC_AMFS_FLUSH | LB_PC_VF_CACHE_INVALIDATE | LB_PC_GLOBAL_SNAPSHOT_RESET;
constexpr uint32_t LB_LRC_PPHWSP_FLUSH_INVAL_SCRATCH = 0x34 * 4;
constexpr uint32_t LB_RING_CTX_TIMESTAMP = 0x3a8, LB_RING_NOPID = 0x94;
constexpr uint32_t LB_RING_JOB_MAX_DWORDS = 48;
// Wa_16020292621 covers graphics 20.04 steps A0 up to B0; GMD revid 4 is B0.
constexpr uint32_t LB_GMD_REVID_B0 = 4;

// LBRingJob flags: job->ring_ops_flush_tlb after a rebind, and a batch in
// the GGTT as a kernel queue without a VM emits it (no PPGTT bit: privileged).
constexpr uint32_t LB_RING_JOB_FLUSH_TLB = 1u << 0, LB_RING_JOB_GGTT_BATCH = 1u << 1;
struct LBRingJob {
    uint32_t engineClass;    // LBLrcRenderClass or LBLrcComputeClass
    uint32_t pphwspGgtt;     // the context's PPHWSP: seqno, start seqno, timestamp
    uint64_t batchAddress;   // PPGTT (or GGTT) address of the first batch dword
    uint32_t seqno;
    uint32_t flags;          // LB_RING_JOB_*
    uint32_t graphicsRevid;  // GMD_ID revid, for Wa_16020292621
    uint32_t mmioBase;       // engine ring base, for RING_NOPID
};
static_assert(sizeof(LBRingJob) == 32, "ring job ABI");
// Engine MMIO bases (regs/xe_engine_regs.h): RCS0 and CCS0-3.
constexpr uint32_t LB_RENDER_RING_BASE = 0x02000;
constexpr uint32_t LB_COMPUTE_RING_BASE[4] = {0x1a000, 0x1c000, 0x1e000, 0x26000};
// Engine bring-up writes of hw_engine_init() under GuC submission for RCS0,
// in register order as xe_reg_sr_apply_mmio() walks them: RING_PSMI_CTL
// RC_SEMA_IDLE_MSG_DISABLE (Wa_16023105232), RING_CMD_CCTL with the Xe2
// uncached MOCS index 3, CSFE_CHICKEN1 priority memory read plus the CSB
// report disables (Wa_18032095049/16021639441), all masked; then
// xe_hw_engine_enable_ring(): HWSTAM, HWS_PGA, RING_MODE legacy-mode off,
// RING_MI_MODE STOP_RING clear.
constexpr uint32_t LB_ENGINE_ENABLE_WRITES = 7;
constexpr uint32_t LB_RING_PSMI_CTL = 0x50;
constexpr uint32_t LB_RING_MI_MODE_REG = 0x9c, LB_RING_HWS_PGA = 0x80, LB_RING_HWSTAM = 0x98;
constexpr uint32_t LB_RING_MODE = 0x29c, LB_RING_CMD_CCTL = 0xc4, LB_CSFE_CHICKEN1 = 0xd4;
constexpr uint32_t LB_XE2_MOCS_UC_INDEX = 3;
// CCS engines get the same seven writes at their own base (every rule above
// carries ENGINE_BASE without an engine class on 20.04); the first enabled
// compute engine also sets RCU_MODE CCS_ENABLE (masked) before them. With one
// CCS, xe_gt_ccs_mode_enabled() is false: no CCS_MODE and no fixed-slice mode.
constexpr uint32_t LB_RCU_MODE = 0x14800, LB_RCU_MODE_CCS_ENABLE = 1u << 0;
struct LBEngineWrite { uint32_t offset, value; };
// set_offsets() over xe2_rcs_offsets / xe2_xcs_offsets: the LRI skeleton of
// an engine context image, ending in MI_BATCH_BUFFER_END | 1. The render
// table reaches dword 0x4a, the compute (xcs) table dword 0x34.
constexpr uint32_t LB_LRC_SKELETON_MAX_DWORDS = 0x50;

enum LBLrcResult : uint32_t {
    LBLrcOK = 0, LBLrcInput = 1, LBLrcAlignment = 2, LBLrcRange = 3,
    LBLrcEngine = 4, LBLrcUnsupported = 5, LBLrcAliasing = 6,
    LBLrcCapacity = 7, LBLrcPolicy = 8, LBLrcAbi = 9
};

// GuC and Xe engine-class numbering agree for these two classes.
enum LBLrcEngineClass : uint32_t { LBLrcRenderClass = 0, LBLrcComputeClass = 4 };

// Hardware work a built image still needs before it could ever run.
enum LBLrcQualification : uint32_t {
    LBLrcQualGgttReservation = 1 << 0,  // image and ring bound in global space
    LBLrcQualPpgttRoot = 1 << 1,        // a real, populated page-table root
    LBLrcQualGuCRunning = 1 << 2,       // authenticated firmware with a CT queue
    LBLrcQualFenceMemory = 1 << 3,      // PPHWSP seqno readable by both sides
    LBLrcQualEngineReset = 1 << 4       // reset and error handling
};
constexpr uint32_t LB_LRC_REQUIRED_QUALIFICATIONS = (1 << 5) - 1;

struct LBLrcLayout {
    uint64_t totalBytes, ringOffset, ringBytes, pphwspOffset;
    uint64_t imageOffset, imageBytes, waBatchOffset;
    uint32_t abi, structBytes, engineClass, imagePages;
    uint32_t requiredQualifications, reserved[3];
};

struct LBLrcWrite {
    uint32_t dwordIndex, value;
};

struct LBLrcImage {
    uint32_t abi, structBytes, engineClass, writeCount;
    uint32_t contextControl, ringControl, asid, prologueDwords;
    uint64_t descriptor, pphwspGpuAddress, ringGpuAddress;
    uint64_t pageDirectoryEntry, seqnoGpuAddress;
    uint32_t hardwareBound, gpuExecuted, requiredQualifications, reserved;
    LBLrcWrite writes[LB_LRC_MAX_WRITES];
    uint32_t prologue[LB_LRC_MAX_PROLOGUE];
};

static_assert(sizeof(LBLrcLayout) == 88, "LRC layout wire ABI");
static_assert(sizeof(LBLrcWrite) == 8, "LRC write wire ABI");
static_assert(sizeof(LBLrcImage) == 200, "LRC image wire ABI");

extern "C" {
// Compute the LRC allocation layout for one engine class and ring size.
// Only the direct ring-state path is produced: no graphics IP descriptor at
// the pinned Linux revision enables indirect ring state, so an indirect
// layout would be an unqualified claim and is refused instead.
LNL_API uint32_t lb_lrc_layout(uint32_t engineClass, uint64_t ringBytes,
                              uint32_t indirectRingState, LBLrcLayout *out,
                              uint32_t outputBytes);
// Compose the context descriptor for a PPGTT context from the GGTT address of
// its PPHWSP page. Engine class and instance are not part of it on Xe2.
LNL_API uint32_t lb_lrc_descriptor(uint64_t pphwspGpuAddress, uint32_t privileged,
                                  uint64_t *out);
// Build the context-image writes, ring control word, PPGTT root entry, first
// ring instruction and descriptor. `ggttAddress` is the GGTT address of the
// whole allocation; `pageDirectoryAddress` is the DMA address of the PPGTT
// root page. Failure leaves every output byte unchanged.
LNL_API uint32_t lb_lrc_build(const LBLrcLayout *layout, uint64_t ggttAddress,
                             uint64_t pageDirectoryAddress, uint32_t asid,
                             uint32_t ringTail, LBLrcImage *out, uint32_t outputBytes);
// The two control words a context of this ring size carries, without needing
// an allocation or an address. Used by the diagnostic port report.
LNL_API uint32_t lb_lrc_control_words(uint64_t ringBytes, uint32_t *contextControl,
                                     uint32_t *ringControl);
// Apply a built image to a caller-owned context-image buffer of `dwords`
// dwords. The buffer must be the context image itself, not the allocation.
LNL_API uint32_t lb_lrc_apply(const LBLrcImage *image, uint32_t *imageDwords,
                             uint32_t dwordCapacity);
// empty_lrc_data() without memory-based interrupts (not used without MSI-X
// or SR-IOV): writes the register-offset skeleton for `engineClass` at
// `mmioBase` into a zeroed context image, before lb_lrc_apply(). Only RCS0 and
// CCS0-3 are accepted. *dwords is the skeleton length.
LNL_API uint32_t lb_lrc_skeleton(uint32_t engineClass, uint32_t mmioBase, uint32_t *imageDwords,
                                uint32_t dwordCapacity, uint32_t *dwords);
// emit_store_imm_ggtt(): one MI_STORE_DATA_IMM of `value` to a dword-aligned
// GGTT address, 4 dwords. Valid in a ring or privileged batch only.
LNL_API uint32_t lb_engine_enable_writes(uint32_t mmioBase, uint32_t hwspGgtt,
                                        LBEngineWrite out[LB_ENGINE_ENABLE_WRITES]);
// One dword copied by the command streamer from one GGTT address to another.
LNL_API uint32_t lb_mi_copy_dword_ggtt(uint32_t dstGgtt, uint32_t srcGgtt,
                                      uint32_t out[LB_MI_COPY_DWORD_DWORDS]);
LNL_API uint32_t lb_mi_store_dword_ggtt(uint32_t ggttAddress, uint32_t value,
                                       uint32_t out[LB_MI_STORE_DWORD_DWORDS]);
// One render or compute job exactly as __emit_job_gen12_render_compute()
// emits it on Xe2 without a user fence: timestamp copy, preparser off,
// PIPE_CONTROL invalidate, preparser on, start seqno, MI_BATCH_BUFFER_START
// (PPGTT), render cache flush, PIPE_CONTROL seqno write, user interrupt and,
// below B0, the RING_NOPID post-sync workaround. *dwords is even.
LNL_API uint32_t lb_ring_job_emit(const LBRingJob *job, uint32_t *out, uint32_t capacity,
                                 uint32_t *dwords);
// emit_wa_job() (xe_gt.c) for graphics 20.04: one MI_LOAD_REGISTER_IMM with
// every masked context workaround, an MI_MATH read-modify-write for each
// plain one, then the SVG state headers of Wa_14019789679 on render. The plan
// holds the reg_lrc entries of lrc_was (xe_wa.c) and lrc_setup
// (xe_hw_engine.c, WMTP when XEHP_FUSE4 CFEG_WMTP_DISABLE is set), sorted by
// offset as the reg_sr xarray iterates them; xe_tuning has none for 20.04.
// readbackGgtt != 0 appends one GGTT MI_STORE_REGISTER_MEM per entry (own
// verification, valid only in a privileged batch); then MI_BATCH_BUFFER_END.
constexpr uint32_t LB_LRC_WA_MAX = 10;
constexpr uint32_t LB_XE2_SVG_STATES = 50, LB_XE2_SVG_DWORDS = 322;
constexpr uint32_t LB_LRC_WA_JOB_MAX_DWORDS =
    1 + 2 * LB_LRC_WA_MAX + 20 * LB_LRC_WA_MAX + 7 + LB_XE2_SVG_DWORDS + 4 * LB_LRC_WA_MAX + 2;
constexpr uint32_t LB_XEHP_FUSE4 = 0x9114, LB_CFEG_WMTP_DISABLE = 1u << 20;
constexpr uint32_t LB_MI_LOAD_REGISTER_REG = (0x2au << 23) | (3 - 2);
constexpr uint32_t LB_MI_LRR_DST_CS_MMIO = 1u << 19, LB_MI_LRR_SRC_CS_MMIO = 1u << 18;
constexpr uint32_t LB_MI_MATH8 = (0x1au << 23) | (9 - 2);
constexpr uint32_t LB_CS_GPR0 = 0x600, LB_CS_GPR1 = 0x608, LB_CS_GPR2 = 0x610;
struct LBLrcWaPlan {
    uint32_t count, rmwCount;
    uint32_t offset[LB_LRC_WA_MAX], clear[LB_LRC_WA_MAX], set[LB_LRC_WA_MAX], masked[LB_LRC_WA_MAX];
};
LNL_API uint32_t lb_xe2_lrc_wa_plan(uint32_t engineClass, uint32_t mmioBase, uint32_t graphicsRevid,
                                   uint32_t fuse4, LBLrcWaPlan *plan);
LNL_API uint32_t lb_xe2_lrc_wa_job(const LBLrcWaPlan *plan, uint32_t engineClass, uint32_t readbackGgtt,
                                  uint32_t *out, uint32_t capacity, uint32_t *dwords);
// The same store through the context's PPGTT (MI_SDI_GGTT clear): a 48-bit
// canonical-low virtual address, dword aligned.
LNL_API uint32_t lb_mi_store_dword_ppgtt(uint64_t gpuAddress, uint32_t value,
                                        uint32_t out[LB_MI_STORE_DWORD_DWORDS]);
}
