// SPDX-License-Identifier: GPL-3.0-only
// Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
// GuC MMIO HXG requests (xe_guc_mmio_send_recv, guc_self_cfg) and CT buffer
// registration (xe_guc_ct_enable without IRQ setup) from MIT-licensed Linux
// v6.17 xe_guc.c, xe_guc_ct.c, xe_mmio.c, regs/xe_guc_regs.h and
// abi/guc_{messages,actions,klvs,communication_ctb}_abi.h (Intel).
#pragma once
#include "lb_forcewake.h"
#include "lb_guc_transport.h"

constexpr uint32_t LB_GUC_MMIO_ABI = 1;
// Graphics GT request/reply scratch and doorbell (VF_SW_FLAG, GUC_HOST_INTERRUPT).
constexpr uint32_t LB_GUC_VF_SW_FLAG0 = 0x190240, LB_GUC_VF_SW_FLAG_COUNT = 4;
constexpr uint32_t LB_GUC_HOST_INTERRUPT = 0x1901f0;
constexpr uint32_t LB_GUC_SOFT_SCRATCH15 = 0xc180 + 15 * 4;
constexpr uint32_t LB_GUC_RECV_MSG_CRASH_DUMP_POSTED = 1u << 1, LB_GUC_RECV_MSG_EXCEPTION = 1u << 30;
// HXG header.
constexpr uint32_t LB_HXG_ORIGIN = 1u << 31, LB_HXG_TYPE_SHIFT = 28, LB_HXG_TYPE_MASK = 7u << 28;
constexpr uint32_t LB_HXG_TYPE_REQUEST = 0, LB_HXG_TYPE_EVENT = 1, LB_HXG_TYPE_FAST_REQUEST = 2;
constexpr uint32_t LB_HXG_TYPE_BUSY = 3, LB_HXG_TYPE_RETRY = 5;
constexpr uint32_t LB_HXG_TYPE_FAILURE = 6, LB_HXG_TYPE_SUCCESS = 7;
constexpr uint32_t LB_HXG_AUX_MASK = 0x0fffffff;
constexpr uint32_t LB_GUC_ACTION_SELF_CFG = 0x0508, LB_GUC_ACTION_CONTROL_CTB = 0x4509;
constexpr uint32_t LB_GUC_CTB_CONTROL_ENABLE = 1, LB_GUC_ACTION_GET_HWCONFIG = 0x4100;
// Own reservation for the hwconfig table (xe_guc_hwconfig.c sizes it at run time).
constexpr uint32_t LB_GUC_HWCONFIG_BYTES = 8192;
constexpr uint32_t LB_KLV_H2G_CTB_ADDR = 0x0902, LB_KLV_H2G_CTB_DESC = 0x0903, LB_KLV_H2G_CTB_SIZE = 0x0904;
constexpr uint32_t LB_KLV_G2H_CTB_ADDR = 0x0905, LB_KLV_G2H_CTB_DESC = 0x0906, LB_KLV_G2H_CTB_SIZE = 0x0907;
// xe_guc_reset(): GDRST (regs/xe_gt_regs.h) GuC domain, 5 ms, then
// GUC_STATUS must report the MIA core in reset.
// xe_gt_tlb_invalidation: TLB_INVALIDATION with MAKE_INVAL_OP(FULL) (type 0,
// heavy mode 0 << 8, FLUSH_CACHE bit 31), completed by a DONE event whose
// first payload dword is the seqno.
constexpr uint32_t LB_GUC_ACTION_TLB_INVALIDATION = 0x7000, LB_GUC_ACTION_TLB_INVALIDATION_DONE = 0x7001;
// HOST2GUC_UPDATE_CONTEXT_POLICIES with the PREEMPTION_TIMEOUT KLV.
constexpr uint32_t LB_GUC_ACTION_UPDATE_CONTEXT_POLICIES = 0x100B, LB_GUC_KLV_PREEMPTION_TIMEOUT = 0x2002;
constexpr uint32_t LB_GUC_ACTION_SCHED_CONTEXT_MODE_DONE = 0x1002, LB_GUC_ACTION_DEREGISTER_CONTEXT_DONE = 0x4600;
constexpr uint32_t LB_GUC_TLB_INVAL_FULL_HEAVY_FLUSH = 1u << 31;
constexpr uint32_t LB_GT_GDRST = 0x941c, LB_GT_GRDOM_GUC = 1u << 3;
constexpr uint32_t LB_GUC_RESET_US = 5000, LB_GUC_STATUS_MIA_IN_RESET = 1u << 0;
// Reply timeouts (µs) and own bound on NO_RESPONSE_RETRY loops.
constexpr uint32_t LB_GUC_MMIO_REPLY_US = 50000, LB_GUC_MMIO_BUSY_US = 1000000;
constexpr uint32_t LB_GUC_MMIO_MAX_RETRIES = 16;
// CT buffer: two 2 KiB descriptors, H2G 4 KiB, G2H 128 KiB.
constexpr uint32_t LB_CT_DESC_BYTES = 2048, LB_CT_H2G_BYTES = 4096, LB_CT_G2H_BYTES = 128 * 1024;
constexpr uint32_t LB_CT_BYTES = 2 * LB_CT_DESC_BYTES + LB_CT_H2G_BYTES + LB_CT_G2H_BYTES;

enum LBGucMmioResult : uint32_t {
    LBGucMmioOK = 0, LBGucMmioBadInput = 1, LBGucMmioNotAwake = 2, LBGucMmioIO = 3,
    LBGucMmioTimeout = 4, LBGucMmioFailure = 5, LBGucMmioProtocol = 6, LBGucMmioRetries = 7,
    LBGucMmioUnexpectedData = 8, LBGucMmioTooLarge = 9, LBGucMmioDescriptor = 10,
    LBGucMmioTransport = 11, LBGucMmioNotInReset = 12
};

// CT: steps 1-3 H2G descriptor, buffer, size; 4-6 the same for G2H; 7 CTB
// enable; 8 SOFT_SCRATCH(15). hwconfig: step 1 size query, 2 copy.
struct LBGucMmioRun {
    uint32_t abi, structBytes, result, step;
    uint32_t sends, replyHeader, error, hint;
    uint32_t retries, lost, scratch15, reserved;
};
static_assert(sizeof(LBGucMmioRun) == 48, "CT run ABI");

// One polled CT request/response (h2g_write, g2h_read, parse_g2h_response
// without IRQ): result, H2G/G2H descriptor snapshots, messages seen.
struct LBGucCtExchange {
    uint32_t abi, structBytes, result, fence;
    uint32_t h2gHead, h2gTail, g2hHead, g2hTail;
    uint32_t descStatus, messages, replyHeader, ctResult;
};
static_assert(sizeof(LBGucCtExchange) == 48, "CT exchange ABI");
constexpr uint32_t LB_GUC_CT_REPLY_US = 1000000;

extern "C" {
LNL_API int lb_guc_mmio_register_allowed(uint32_t offset);
// One HXG request of 1..4 dwords; *data0 receives the success DATA0.
LNL_API uint32_t lb_guc_mmio_send(const LBForceWakeState *wake, const LBRegisterIO *io,
                                  const uint32_t *request, uint32_t dwords,
                                  LBGucMmioRun *run, uint32_t *data0);
// Registers both CTBs of a zeroed LB_CT_BYTES buffer at ctGgtt and enables CT;
// then reads and clears the early SOFT_SCRATCH(15) notification.
// xe_guc_hwconfig_init(): size query, then copy into the page-aligned GGTT
// buffer when it fits `capacity`; *bytes is the reported table size.
LNL_API uint32_t lb_guc_hwconfig_query(const LBForceWakeState *wake, const LBRegisterIO *io,
                                       uint32_t bufferGgtt, uint32_t capacity,
                                       LBGucMmioRun *run, uint32_t runBytes, uint32_t *bytes);
// Sends request[0..dwords) (request[0] = HXG REQUEST header) through the
// enabled CT buffer `ct` (CPU view of the LB_CT_BYTES region) and polls G2H
// for the response with `fence`; *data0 receives a success DATA0. G2H events
// before the response are consumed and counted.
LNL_API uint32_t lb_guc_ct_request(const LBForceWakeState *wake, const LBRegisterIO *io,
                                   uint8_t *ct, uint32_t ctBytes, const uint32_t *request,
                                   uint32_t dwords, uint32_t fence, LBGucCtExchange *run,
                                   uint32_t runBytes, uint32_t *data0);
// xe_guc_hwconfig_lookup_u32(): first value of `attribute` in a copied
// hwconfig table of (attribute, length, values...) records.
LNL_API uint32_t lb_guc_hwconfig_lookup(const uint32_t *table, uint32_t bytes, uint32_t attribute,
                                       uint32_t *value);
// One full GT TLB invalidation as a FAST_REQUEST (fence 0x8000 | seqno).
LNL_API uint32_t lb_guc_tlb_inval_full(uint32_t seqno, LBCtMessage *out);
// set_min_preemption_timeout(): one context's preemption timeout set to 1 us
// as a FAST_REQUEST with `fence` (bit 15 set).
LNL_API uint32_t lb_guc_min_preemption_timeout(uint32_t contextId, uint32_t fence, LBCtMessage *out);
// GDRST GuC-domain reset; *gdrst and *gucStatus are the last values read.
LNL_API uint32_t lb_guc_reset(const LBForceWakeState *wake, const LBRegisterIO *io,
                              uint32_t *gdrst, uint32_t *gucStatus);
// General CT post: a REQUEST waits for its fenced response; a FAST_REQUEST
// returns after the doorbell, or with awaitAction waits for the first G2H
// EVENT with that action (a fenced FAILURE ends it early). Other G2H messages
// are consumed and counted. *reply holds the matching message.
LNL_API uint32_t lb_guc_ct_post(const LBForceWakeState *wake, const LBRegisterIO *io,
                                uint8_t *ct, uint32_t ctBytes, const LBCtMessage *message,
                                uint32_t awaitAction, uint32_t timeoutUs, LBGucCtExchange *run,
                                uint32_t runBytes, LBCtMessage *reply);
LNL_API uint32_t lb_guc_ct_enable(const LBForceWakeState *wake, const LBRegisterIO *io,
                                  uint32_t ctGgtt, LBGucMmioRun *run, uint32_t runBytes);
}
