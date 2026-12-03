// SPDX-License-Identifier: GPL-3.0-only
// Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
#pragma once
#if defined(LB_FORCEWAKE_HOST_TEST)
#include "../tests/forcewake_adapter_fake.h"
#else
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>
#endif
#include "../gpu-prototype/lb_forcewake.h"
#include "../gpu-prototype/lb_xe2_pat.h"
#include "../gpu-prototype/lb_ggtt_plan.h"
#include "../gpu-prototype/lb_guc_load.h"
#include "../gpu-prototype/lb_guc_ads.h"
#include "../gpu-prototype/lb_guc_mmio.h"
#include "../gpu-prototype/lb_gt_topology.h"
#include "../gpu-prototype/lb_lrc.h"
#include "../gpu-prototype/lb_ppgtt.h"
#include "../gpu-prototype/lb_guc_scheduler.h"
#include "../gpu-prototype/lb_diagnostics.h"

// A sleepable service lock serializes all calls. This adapter owns the BAR
// mapping and exclusive provider open until its own request is released.
// It never changes PCI command, power state, firmware, GGTT or engine registers.
// With the separate PAT opt-in it also programs the graphics-GT PAT table, and
// only inside the held wake: the PAT offsets and MCR steering open for that run.
// Where a GuC bring-up stopped; status holds that stage's own result code.
enum LBBringupStage : uint32_t {
    LBBringupNone = 0, LBBringupOpen = 1, LBBringupPreflight = 2, LBBringupIdentity = 3,
    LBBringupWake = 4, LBBringupPat = 5, LBBringupGgtt = 6, LBBringupLoadPlan = 7,
    LBBringupLoad = 8, LBBringupRelease = 9, LBBringupDone = 10, LBBringupCt = 11,
    LBBringupHwconfig = 12, LBBringupCtRoundtrip = 13, LBBringupReset = 14,
    LBBringupFullAds = 15, LBBringupReload = 16, LBBringupReloadCt = 17,
    LBBringupReloadRoundtrip = 18, LBBringupEngine = 19, LBBringupContext = 20,
    LBBringupRegister = 21, LBBringupEnable = 22, LBBringupSubmit = 23,
    LBBringupComplete = 24, LBBringupMocs = 25
};
// Page-aligned regions of the one bring-up buffer behind the firmware image.
// lrc: one render LRC (ring, PPHWSP, image, WA page); hwsp: the RCS0 engine
// status page; pdp: LB_FIRST_PPGTT_TABLES pages for the context's PPGTT tree
// (page 0 is the level-4 root); target: the page the first commands write,
// reached through the GGTT and, at LB_FIRST_PPGTT_VA, through the PPGTT.
// remap: the page LB_FIRST_PPGTT_VA is moved to before the second submission;
// batch: the batch buffer of the third; ccsLrc and ccsHwsp: the compute
// context and the CCS engine status page. tableDma, targetDma, remapDma and
// batchDma are the DMA addresses of those pages.
constexpr uint32_t LB_FIRST_PPGTT_TABLES = LB_PPGTT_MIN_TABLES;
constexpr uint64_t LB_FIRST_PPGTT_VA = 0x100000000ull;
struct LBGucBuffers {
    uint32_t ads, log, hwconfig, ct, lrc, hwsp, pdp, target, remap, batch, ccsLrc, ccsHwsp, end, reserved;
    uint64_t tableDma[LB_FIRST_PPGTT_TABLES], targetDma, remapDma, batchDma;
};
constexpr uint32_t LB_FIRST_SUBMIT_VALUE = 0x4c420001;  // 'LB', 1
// The ring first copies LB_FIRST_COPY_DWORDS pattern dwords inside the target
// page (GPU reads and writes), then stores the marker at its start.
constexpr uint32_t LB_FIRST_COPY_DWORDS = 4, LB_FIRST_COPY_SRC = 0x100, LB_FIRST_COPY_DST = 0x200;
constexpr uint32_t LB_FIRST_COPY_PATTERN = 0x5a3c0000;
constexpr uint32_t LB_FIRST_SUBMIT_TIMEOUT_US = 100000;
constexpr uint32_t LB_FIRST_CONTEXT_ID = 1;
// After the GGTT marker the ring stores this through the context's PPGTT at
// LB_FIRST_PPGTT_VA + LB_FIRST_PPGTT_OFFSET: the first GPU page-table walk.
constexpr uint32_t LB_FIRST_PPGTT_VALUE = 0x4c420002, LB_FIRST_PPGTT_OFFSET = 0x300;
// Then the leaf moves to the remap page, the GuC invalidates every TLB
// (TLB_INVALIDATION, FULL, heavy, with cache flush, awaited through its DONE
// event) and a second SCHED_CONTEXT runs a store through the same address and
// a GGTT marker at target + 4. Remap steps: 1 rebound, 2 invalidated,
// 3 resubmitted, 4 marker seen, 5 value in the remap page and the old page
// untouched (no stale translation).
constexpr uint32_t LB_REMAP_VALUE = 0x4c420003, LB_REMAP_MARKER = 0x4c420004;
constexpr uint32_t LB_REMAP_MARKER_OFFSET = 4, LB_TLB_INVAL_SEQNO = 1;
// Third submission, a job as xe_ring_ops emits it: the batch page is bound at
// LB_JOB_BATCH_VA and stores LB_JOB_VALUE at LB_FIRST_PPGTT_VA +
// LB_JOB_OFFSET (the remap page); the job writes seqno LB_JOB_SEQNO to the
// PPHWSP. Job steps: 1 batch bound, 2 submitted, 3 seqno seen, 4 batch value
// and start seqno match.
constexpr uint64_t LB_JOB_BATCH_VA = LB_FIRST_PPGTT_VA + 0x1000;
constexpr uint32_t LB_JOB_VALUE = 0x4c420005, LB_JOB_OFFSET = 0x400, LB_JOB_SEQNO = 1;
// Then the first fused-in CCS runs the batch page, rewritten to store
// LB_CCS_VALUE at LB_FIRST_PPGTT_VA + LB_CCS_OFFSET, from its own context.
// CCS steps: 1 context built, 2 registered, 3 enabled, 4 scheduled, 5 seqno
// seen, 6 value matches.
constexpr uint32_t LB_CCS_VALUE = 0x4c420006, LB_CCS_OFFSET = 0x500, LB_CCS_CONTEXT_ID = 2;
constexpr uint32_t LB_CCS_NONE = 0xffffffffu;
// Then emit_wa_job() on the render context: the batch page, now the context
// workaround program, runs as a privileged GGTT batch with seqno
// LB_JOB_SEQNO + 1 and stores each register back to the remap page at
// LB_LRC_WA_READBACK. Steps: 1 built, 2 scheduled, 3 seqno seen, 4 every
// planned bit read back.
constexpr uint32_t LB_LRC_WA_READBACK = 0x800;
// LBSubmit: a client batch on the render context of a completed bring-up.
// The client buffer is bound at LB_USER_VA (L0 slots 256..511 of the first
// table, so at most LB_VM_MAX_BUFFER); its first dword starts the batch. One
// xe_ring_ops job per call, then unbind and a GuC TLB invalidation before the
// call returns. Steps: 1 bound, 2 scheduled, 3 seqno seen, 4 unbound and
// invalidated. pinned: the GPU may still reach the client pages; the caller
// must never release them.
constexpr uint64_t LB_USER_VA = LB_FIRST_PPGTT_VA + 0x100000;
// LBSubmit runs on the render queue, LBSubmitCompute on the first CCS.
constexpr uint32_t LB_QUEUE_RENDER = 0, LB_QUEUE_COMPUTE = 1, LB_QUEUE_COUNT = 2;
// H2G fences of a queue recovery: policy, disable, deregister, register,
// enable, workaround job. Each rebuilt context starts a fresh ledger.
constexpr uint32_t LB_RECOVERY_FENCE = 0x8200;
constexpr uint32_t LB_USER_FENCE_BASE = 0x8100, LB_USER_SUBMIT_TIMEOUT_US = 2000000;
// Engine state for a hang report: the ring and error registers of
// regs/xe_engine_regs.h relative to the engine's MMIO base, in this order.
constexpr uint32_t LB_ENGINE_SNAPSHOT_REGS = 20;
constexpr uint32_t LB_ENGINE_SNAPSHOT_OFFSETS[LB_ENGINE_SNAPSHOT_REGS] = {
    0x34, 0x30, 0x38, 0x3c,      // RING_HEAD, RING_TAIL, RING_START, RING_CTL
    0x74, 0x5c, 0x140, 0x168,    // RING_ACTHD, RING_ACTHD_UDW, RING_BBADDR, RING_BBADDR_UDW
    0x78, 0x68, 0x6c, 0xb0,      // RING_DMA_FADD, RING_IPEHR, RING_INSTDONE, RING_EIR
    0xb4, 0xb8, 0x234, 0x238,    // RING_EMR, RING_ESR, RING_EXECLIST_STATUS_LO/HI
    0x29c, 0x80, 0x9c, 0x3a8};   // RING_MODE, RING_HWS_PGA, RING_MI_MODE, RING_CTX_TIMESTAMP
struct LBEngineSnapshot {
    uint32_t base, count, gucStatus, reserved;
    uint32_t value[LB_ENGINE_SNAPSHOT_REGS];
};
// Context workaround job (emit_wa_job): step, status, XEHP_FUSE4, batch
// dwords, entries, scheduler status, read-back values, planned offsets, CT.
struct LBLrcWaRun {
    uint32_t step, status, fuse4, dwords, count, schedulerStatus;
    uint32_t readback[LB_LRC_WA_MAX], offset[LB_LRC_WA_MAX];
    LBGucCtExchange exchange;
};
// A timed-out job's queue, as guc_exec_queue_timedout_job() leaves it: the
// minimum preemption timeout, scheduling disabled (MODE_DONE), the context
// deregistered (DEREGISTER_DONE); then this driver builds the queue anew.
// step: 1 policy sent, 2 disabled, 3 deregistered, 4 LRC rebuilt,
// 5 registered, 6 enabled, 7 ready (workaround job ran again).
struct LBQueueRecovery {
    uint32_t step, status, schedulerStatus, contextId;
    LBGucCtExchange policy, disable, deregister, registration, enable;
    LBLrcWaRun wa;
};
static_assert(__builtin_offsetof(LBQueueRecovery, enable) - __builtin_offsetof(LBQueueRecovery, policy) ==
              4 * sizeof(LBGucCtExchange), "recovery exchanges are published as one block");
struct LBUserSubmit {
    uint32_t step, status, pages, seqno;
    uint32_t observedSeqno, startSeqno, dwords, ringTail;
    uint32_t elapsedUs, tlbSeqno, pinned, releaseStatus;
    LBGucCtExchange submit, tlb;
    LBQueueRecovery recovery;
    LBEngineSnapshot hang;  // the queue's engine when the job timed out
};
struct LBGucBringup {
    uint32_t stage, status, wopcmSize, wopcmOffset;
    uint32_t adsGgtt, doorbellsPopulated, logGgtt, ctGgtt;
    LBGgttRun ggtt;
    LBGucLoadRun load;
    uint32_t hwconfigGgtt, hwconfigBytes, ctHwconfigBytes, reserved;
    LBGucMmioRun hwconfig, ct;
    LBGucCtExchange exchange;
    // xe_guc_reset() and xe_guc_upload() with the engine-aware ADS, then CT again.
    uint32_t gdrst, resetGucStatus, ccsMask, reloadHwconfigBytes;
    LBGucAdsFullLayout fullAds;
    LBGucLoadRun reload;
    LBGucMmioRun reloadCt;
    LBGucCtExchange reloadExchange;
    // First submission: RCS0 enable, one LRC, register, enable, schedule and
    // a polled MI_STORE_DATA_IMM result.
    LBPatRun mocs;
    uint32_t engineMiMode, lrcGgtt, targetGgtt, targetValue;
    uint32_t schedulerStatus, submitElapsedUs, skeletonDwords, ringTail;
    uint32_t copied[LB_FIRST_COPY_DWORDS];
    uint64_t descriptor;
    LBGuCSchedulerObservation enableEvent;
    LBGucCtExchange registerExchange, enableExchange, submitExchange;
    // PPGTT tree status (LBVmResult/LBPpgttResult), the polled PPGTT store,
    // its result (LBGucMmioResult), tables used and the root entry.
    uint32_t ppgttStatus, ppgttValue, ppgttResult, ppgttTables;
    uint64_t ppgttRootEntry;
    // Rebind, GuC TLB invalidation and second submission.
    uint32_t remapStep, remapStatus, remapValue, staleValue;
    uint32_t remapMarker, tlbSeqno, remapElapsedUs, remapRingTail;
    LBGucCtExchange tlbExchange, resubmitExchange;
    // Batch job: step, status, PPHWSP seqno and start seqno, the batch value,
    // ring dwords, elapsed time and the GMD revid used for Wa_16020292621.
    uint32_t jobStep, jobStatus, jobSeqno, jobStartSeqno;
    uint32_t jobValue, jobDwords, jobElapsedUs, graphicsRevid;
    LBGucCtExchange jobExchange;
    // Compute engine: instance (LB_CCS_NONE if none), MI_MODE readback, step,
    // status, PPHWSP seqno, value, elapsed time, descriptor, CT exchanges.
    uint32_t ccsInstance, ccsMiMode, ccsStep, ccsStatus;
    uint32_t ccsSeqno, ccsValue, ccsElapsedUs, ccsReserved;
    uint64_t ccsDescriptor;
    LBGucCtExchange ccsExchange[3];
    // DSS steering (hwconfig MAX_SUBSLICES / MAX_SLICES, else 4) and the
    // EU workaround run of the RCS reg_sr.
    uint32_t dssPerGroup, dssGroup, dssInstance, euReserved;
    LBPatRun euWa;
    LBLrcWaRun lrcWa;
    // The same job on the CCS context (xe_gt_record_default_lrcs() primes
    // every engine class), after its first store.
    LBLrcWaRun ccsWa;
    // Both engines after the bring-up's jobs, whatever their outcome.
    LBEngineSnapshot rcsState, ccsState;
};

class LBForceWakeAdapter {
    IOPCIDevice *_pci = nullptr;
    IOService *_owner = nullptr;
    IOMemoryMap *_map = nullptr;
    uintptr_t _base = 0;
    uint8_t _pmOffset = 0;
    uint32_t _gmdReads = 0;
    LBForceWakeState _wake{};
    LBForceWakeInfo _info{};
    bool _opened = false;
    bool _patWindow = false, _gucWindow = false, _topoWindow = false;
    bool _engineWindow = false, _mocsWindow = false, _euWaWindow = false;
    uint32_t _snapshotBase = 0;  // nonzero while snapshotEngine() reads
    void snapshotEngine(uint32_t base, LBEngineSnapshot *out);
    LBEngineWrite _engineWrites[LB_ENGINE_ENABLE_WRITES]{};
    LBPpgttTree _ppgtt{};
    // The render and compute queues after a completed bring-up: scheduler
    // context as committed then, LRC offsets in the bring-up buffer, ring tail,
    // next job, engine. ready drops on any failed submission (hung). Both
    // share the one PPGTT, so the TLB seqno is shared.
    struct Queue {
        LBGuCSchedulerContext context;
        uint32_t ring, image, pphwsp, pphwspGgtt, tail, seqno, ready, engineClass, mmioBase;
    } _queues[LB_QUEUE_COUNT]{};
    uint32_t _tlbSeqno = 0;
    uint64_t _userLeaves[LB_PPGTT_MAX_BIND_PAGES]{};
    void submitFirst(uint8_t *buffer, const LBGucBuffers &r, uint64_t ggttBase, LBGucBringup *out);
    void remapAndResubmit(uint8_t *buffer, const LBGucBuffers &r, LBGuCSchedulerContext *context,
                          uint32_t *ringWords, uint32_t *imageWords, LBGucBringup *out);
    void runBatchJob(uint8_t *buffer, const LBGucBuffers &r, LBGuCSchedulerContext *context,
                     uint32_t *ringWords, uint32_t *imageWords, uint32_t pphwsp, LBGucBringup *out);
    void runComputeJob(uint8_t *buffer, const LBGucBuffers &r, LBGucBringup *out);
    // The workaround job as job `seqno` on the engineClass context (ring at
    // mmioBase) whose PPHWSP is at buffer offset pphwsp; ggttBase maps buffer
    // offsets to GGTT.
    void runWaJob(uint8_t *buffer, const LBGucBuffers &r, uint32_t ggttBase, LBGuCSchedulerContext *context,
                  uint32_t *ringWords, uint32_t *imageWords, uint32_t pphwsp, uint32_t seqno, uint32_t fence,
                  uint32_t engineClass, uint32_t mmioBase, LBLrcWaRun *out);
    // After a timeout: stop the queue's context, then (rebuild) build it again.
    bool stopQueue(uint8_t *buffer, const LBGucBuffers &r, uint32_t queue, LBQueueRecovery *out);
    void rebuildQueue(uint8_t *buffer, const LBGucBuffers &r, uint32_t queue, LBQueueRecovery *out);
    uint32_t _ggttBase = 0;
    uint32_t _graphicsRevid = 0;
    uint32_t _engineBase = LB_RENDER_RING_BASE;
    uint32_t _euSteer = 0;
    LBGtTopology _topology{};
    uint32_t _topologyStatus = 1;
    void readTopology();
    uint32_t _patStatus = LB_PAT_NOT_ATTEMPTED;
    LBPatRun _patRun{};
    void programPat();
    bool open(IOPCIDevice *, IOService *, uint64_t minimumBar);
    bool read64(uint64_t offset, uint64_t *value);
    bool write64(uint64_t offset, uint64_t value);
    static bool read64Thunk(void *, uint64_t, uint64_t *);
    static bool write64Thunk(void *, uint64_t, uint64_t);
    bool guard(uint32_t offset);
    bool read32(uint32_t offset, uint32_t *value);
    bool write32(uint32_t offset, uint32_t value);
    void closeMapping();
    LBRegisterIO io();
    static bool readThunk(void *, uint32_t, uint32_t *);
    static bool writeThunk(void *, uint32_t, uint32_t);
    static bool sleepThunk(void *, uint32_t);
    static uint64_t clockThunk(void *);
    void update();
public:
    void initialize();
    // The MMIO sample already requires four LNL dummy writes before each read.
    void sample(IOPCIDevice *, IOService *, bool forcewake, LBDeviceSnapshot *,
                bool programPat = false);
    uint32_t reset();
    // One session after sample(): wake, PAT, GGTT bind of the mapped buffer
    // (firmware image, then the zeroed ADS, log, hwconfig and CT regions),
    // minimal ADS, GuC load, hwconfig query, CT registration, one polled CT
    // round trip; then GuC reset, engine-aware ADS from the fused CCS mask,
    // reload, CT registration and round trip again; RCS0 enable before the
    // reload; then one render context: register, enable, schedule one
    // MI_STORE_DATA_IMM and poll its result, then one store through a PPGTT
    // tree built for that context, a rebind with GuC TLB invalidation and a
    // second submission through the moved address, then one batch-buffer job
    // as xe_ring_ops emits it, and the same on the first CCS; release.
    // Binding and plan scratch live on the heap.
    void bringUpGuc(IOPCIDevice *, IOService *, const LBGgttBinding *binding,
                    uint8_t *buffer, uint32_t firmwareBytes, const LBGucBuffers *regions,
                    const LBGucAdsLayout *ads, LBGucLoadPlan *scratch, LBGucBringup *out);
    // LBSubmit on the bring-up buffer and regions, serialized like bringUpGuc.
    void submitUser(IOPCIDevice *, IOService *, uint32_t queue, uint8_t *buffer, const LBGucBuffers *regions,
                    const LBDmaSegment *segments, uint32_t segmentCount, uint64_t bytes, LBUserSubmit *out);
    bool queueReady(uint32_t queue) const { return queue < LB_QUEUE_COUNT && _queues[queue].ready != 0; }
    bool drained() const { return _pci == nullptr && _map == nullptr && !_opened; }
    const LBForceWakeInfo &info() const { return _info; }
    uint32_t patStatus() const { return _patStatus; }
    // Fuse topology read in the last successful wake; status 0 when decoded.
    const LBGtTopology &topology() const { return _topology; }
    uint32_t topologyStatus() const { return _topologyStatus; }
    const LBPatRun &patRun() const { return _patRun; }
};
