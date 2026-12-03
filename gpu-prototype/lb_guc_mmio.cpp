// SPDX-License-Identifier: GPL-3.0-only
// Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
// Values and order from Intel MIT source (Linux v6.17 Xe); see lb_guc_mmio.h.
#include "lb_guc_mmio.h"

namespace {
constexpr uint32_t kPollUs = 10;
uint32_t type_of(uint32_t header) { return (header & LB_HXG_TYPE_MASK) >> LB_HXG_TYPE_SHIFT; }
uint32_t request_header(uint32_t action) {
    return (LB_HXG_TYPE_REQUEST << LB_HXG_TYPE_SHIFT) | (action & 0xffff);
}
// __xe_mmio_wait32 with a fixed poll step; one last read after the deadline.
uint32_t wait(const LBRegisterIO *io, uint32_t reg, uint32_t mask, uint32_t value,
              uint32_t timeoutUs, uint32_t *last) {
    const uint64_t begin = io->nowUs(io->context);
    for (;;) {
        if (!io->read32(io->context, reg, last)) return LBGucMmioIO;
        if ((*last & mask) == value) return LBGucMmioOK;
        if (io->nowUs(io->context) - begin >= timeoutUs) break;
        if (!io->sleepUs(io->context, kPollUs)) return LBGucMmioIO;
    }
    if (!io->read32(io->context, reg, last)) return LBGucMmioIO;
    return (*last & mask) == value ? LBGucMmioOK : LBGucMmioTimeout;
}
// Descriptor words are shared with the GuC: single atomic loads and stores.
uint32_t load(const uint32_t *word) { return __atomic_load_n(word, __ATOMIC_ACQUIRE); }
void store(uint32_t *word, uint32_t value) { __atomic_store_n(word, value, __ATOMIC_RELEASE); }
LBCtDescriptor snapshot(const LBCtDescriptor *shared) {
    LBCtDescriptor copy{};
    copy.head = load(&shared->head);
    copy.tail = load(&shared->tail);
    copy.status = load(&shared->status);
    for (uint32_t i = 0; i < 13; i++) copy.reserved[i] = load(&shared->reserved[i]);
    return copy;
}
uint32_t self_cfg(const LBForceWakeState *wake, const LBRegisterIO *io, uint32_t key,
                  uint32_t len, uint64_t value, LBGucMmioRun *run) {
    const uint32_t request[4] = {request_header(LB_GUC_ACTION_SELF_CFG), (key << 16) | len,
                                 uint32_t(value), uint32_t(value >> 32)};
    uint32_t accepted = 0;
    const uint32_t status = lb_guc_mmio_send(wake, io, request, 4, run, &accepted);
    // guc_self_cfg(): exactly one KLV must be accepted.
    return status != LBGucMmioOK ? status : accepted == 1 ? LBGucMmioOK : LBGucMmioUnexpectedData;
}
}

extern "C" int lb_guc_mmio_register_allowed(uint32_t offset) {
    return (offset >= LB_GUC_VF_SW_FLAG0 && offset < LB_GUC_VF_SW_FLAG0 + 4 * LB_GUC_VF_SW_FLAG_COUNT &&
            !(offset & 3)) || offset == LB_GUC_HOST_INTERRUPT || offset == LB_GUC_SOFT_SCRATCH15;
}

extern "C" uint32_t lb_guc_mmio_send(const LBForceWakeState *wake, const LBRegisterIO *io,
                                     const uint32_t *request, uint32_t dwords,
                                     LBGucMmioRun *run, uint32_t *data0) {
    if (!io || !io->read32 || !io->write32 || !io->sleepUs || !io->nowUs || !request || !run ||
        !data0 || !dwords || dwords > LB_GUC_VF_SW_FLAG_COUNT || (request[0] & LB_HXG_ORIGIN) ||
        type_of(request[0]) != LB_HXG_TYPE_REQUEST)
        return LBGucMmioBadInput;
    if (!lb_forcewake_held(wake)) return LBGucMmioNotAwake;
    const uint32_t reply = LB_GUC_VF_SW_FLAG0;
    bool lost = false;
    uint32_t retries = 0, header = 0, status;
    run->sends++;
    for (;;) {
        for (uint32_t i = 0; i < dwords; i++)
            if (!io->write32(io->context, LB_GUC_VF_SW_FLAG0 + 4 * i, request[i])) return LBGucMmioIO;
        uint32_t flush;
        if (!io->read32(io->context, LB_GUC_VF_SW_FLAG0 + 4 * (LB_GUC_VF_SW_FLAG_COUNT - 1), &flush) ||
            !io->write32(io->context, LB_GUC_HOST_INTERRUPT, 0))
            return LBGucMmioIO;
        status = wait(io, reply, LB_HXG_ORIGIN, LB_HXG_ORIGIN, LB_GUC_MMIO_REPLY_US, &header);
        run->replyHeader = header;
        if (status == LBGucMmioTimeout && !header && !lost) { lost = true; run->lost++; continue; }
        if (status != LBGucMmioOK) return status;
        if (!io->read32(io->context, reply, &header)) return LBGucMmioIO;
        run->replyHeader = header;
        if (type_of(header) == LB_HXG_TYPE_BUSY) {
            // SUCCESS and FAILURE differ in one bit; the shared bits mark the final reply.
            const uint32_t mask = (LB_HXG_TYPE_SUCCESS & LB_HXG_TYPE_FAILURE) << LB_HXG_TYPE_SHIFT;
            status = wait(io, reply, mask, mask, LB_GUC_MMIO_BUSY_US, &header);
            run->replyHeader = header;
            if (!(header & LB_HXG_ORIGIN)) return LBGucMmioProtocol;
            if (status == LBGucMmioTimeout)
                return type_of(header) == LB_HXG_TYPE_BUSY ? LBGucMmioTimeout : LBGucMmioProtocol;
            if (status != LBGucMmioOK) return status;
        }
        if (type_of(header) != LB_HXG_TYPE_RETRY) break;
        // Linux retries without bound; this port stops after a fixed count.
        run->retries++;
        if (++retries > LB_GUC_MMIO_MAX_RETRIES) return LBGucMmioRetries;
    }
    if (type_of(header) == LB_HXG_TYPE_FAILURE) {
        run->hint = (header >> 16) & 0xfff;
        run->error = header & 0xffff;
        return LBGucMmioFailure;
    }
    if (type_of(header) != LB_HXG_TYPE_SUCCESS) return LBGucMmioProtocol;
    *data0 = header & LB_HXG_AUX_MASK;
    return LBGucMmioOK;
}

extern "C" uint32_t lb_guc_hwconfig_query(const LBForceWakeState *wake, const LBRegisterIO *io,
                                          uint32_t bufferGgtt, uint32_t capacity,
                                          LBGucMmioRun *run, uint32_t runBytes, uint32_t *bytes) {
    if (!run || runBytes < sizeof(*run) || !bytes) return LBGucMmioBadInput;
    *run = {};
    run->abi = LB_GUC_MMIO_ABI;
    run->structBytes = sizeof(*run);
    *bytes = 0;
    if ((bufferGgtt & 0xfff) || !capacity || uint64_t(bufferGgtt) + capacity > (uint64_t(1) << 32))
        return run->result = LBGucMmioBadInput;
    // send_get_hwconfig(guc, 0, 0) answers with the table size in DATA0.
    run->step = 1;
    const uint32_t query[4] = {request_header(LB_GUC_ACTION_GET_HWCONFIG), 0, 0, 0};
    uint32_t size = 0;
    uint32_t status = lb_guc_mmio_send(wake, io, query, 4, run, &size);
    if (status != LBGucMmioOK) return run->result = status;
    *bytes = size;
    if (!size) return run->result = LBGucMmioUnexpectedData;
    if (size > capacity) return run->result = LBGucMmioTooLarge;
    run->step = 2;
    const uint32_t copy[4] = {request_header(LB_GUC_ACTION_GET_HWCONFIG), bufferGgtt, 0, size};
    uint32_t ignored = 0;
    status = lb_guc_mmio_send(wake, io, copy, 4, run, &ignored);
    if (status != LBGucMmioOK) return run->result = status;
    run->step = 0;
    return run->result = LBGucMmioOK;
}

extern "C" uint32_t lb_guc_ct_post(const LBForceWakeState *wake, const LBRegisterIO *io,
                                   uint8_t *ct, uint32_t ctBytes, const LBCtMessage *message,
                                   uint32_t awaitAction, uint32_t timeoutUs, LBGucCtExchange *run,
                                   uint32_t runBytes, LBCtMessage *reply) {
    if (!run || runBytes < sizeof(*run)) return LBGucMmioBadInput;
    *run = {};
    run->abi = LB_GUC_MMIO_ABI;
    run->structBytes = sizeof(*run);
    const uint32_t kind = message ? type_of(message->data[0]) : UINT32_MAX;
    if (!io || !io->write32 || !io->sleepUs || !io->nowUs || !ct || (reinterpret_cast<uintptr_t>(ct) & 3) ||
        ctBytes < LB_CT_BYTES || !message || !message->count || message->count > LB_CT_MAX_DATA ||
        !reply || message->fence > 0xffff || (message->data[0] & LB_HXG_ORIGIN) ||
        (kind != LB_HXG_TYPE_REQUEST && kind != LB_HXG_TYPE_FAST_REQUEST) ||
        (kind == LB_HXG_TYPE_REQUEST && awaitAction) || !timeoutUs || timeoutUs > LB_GUC_CT_REPLY_US)
        return run->result = LBGucMmioBadInput;
    run->fence = message->fence;
    *reply = {};
    if (!lb_forcewake_held(wake)) return run->result = LBGucMmioNotAwake;
    auto h2gDesc = reinterpret_cast<LBCtDescriptor *>(ct);
    auto g2hDesc = reinterpret_cast<LBCtDescriptor *>(ct + LB_CT_DESC_BYTES);
    auto h2gRing = reinterpret_cast<uint32_t *>(ct + 2 * LB_CT_DESC_BYTES);
    auto g2hRing = reinterpret_cast<const uint32_t *>(ct + 2 * LB_CT_DESC_BYTES + LB_CT_H2G_BYTES);
    constexpr uint32_t h2gWords = LB_CT_H2G_BYTES / 4, g2hWords = LB_CT_G2H_BYTES / 4;
    // h2g_write(): a non-zero status is fatal; a message never wraps (Linux
    // pads to the end first; this path refuses instead).
    LBCtDescriptor h2g = snapshot(h2gDesc);
    run->h2gHead = h2g.head;
    run->h2gTail = h2g.tail;
    run->descStatus = h2g.status;
    if (h2g.status) return run->result = LBGucMmioDescriptor;
    if (h2g.tail + message->count + 1 > h2gWords) return run->result = LBGucMmioTransport;
    // A full ring would need the GuC to catch up first; do not overwrite.
    const uint32_t used = (h2g.tail + h2gWords - h2g.head) % h2gWords;
    if (used + message->count + 1 >= h2gWords) return run->result = LBGucMmioTransport;
    run->ctResult = lb_ct_shadow_write(LBHostToGuC, &h2g, h2gRing, h2gWords, message);
    if (run->ctResult != LBCtOK) return run->result = LBGucMmioTransport;
    // Ring before descriptor (xe_device_wmb), descriptor before the doorbell.
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    store(&h2gDesc->tail, h2g.tail);
    run->h2gTail = h2g.tail;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!io->write32(io->context, LB_GUC_HOST_INTERRUPT, 0)) return run->result = LBGucMmioIO;
    // A fast request without an awaited event has no reply at all.
    if (kind == LB_HXG_TYPE_FAST_REQUEST && !awaitAction) return run->result = LBGucMmioOK;
    const uint64_t begin = io->nowUs(io->context);
    for (;;) {
        LBCtDescriptor g2h = snapshot(g2hDesc);
        run->g2hHead = g2h.head;
        run->g2hTail = g2h.tail;
        run->h2gHead = load(&h2gDesc->head);
        // g2h_read(): DISABLED alone is tolerated, any other status is fatal.
        const uint32_t status = g2h.status & ~(1u << 3);
        if (status) { run->descStatus = g2h.status; return run->result = LBGucMmioDescriptor; }
        g2h.status = 0;
        if (g2h.head != g2h.tail) {
            LBCtMessage in{};
            run->ctResult = lb_ct_shadow_read(LBGuCToHost, &g2h, g2hRing, g2hWords, &in);
            if (run->ctResult != LBCtOK) return run->result = LBGucMmioTransport;
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            store(&g2hDesc->head, g2h.head);
            run->g2hHead = g2h.head;
            run->messages++;
            const uint32_t header = in.data[0], type = type_of(header);
            // parse_g2h_response(): responses and fast-request failures carry
            // the request fence; events carry their action in bits 15:0.
            if (in.fence == message->fence && (type == LB_HXG_TYPE_SUCCESS || type == LB_HXG_TYPE_FAILURE ||
                                               type == LB_HXG_TYPE_RETRY)) {
                run->replyHeader = header;
                *reply = in;
                if (type == LB_HXG_TYPE_SUCCESS && !awaitAction) return run->result = LBGucMmioOK;
                if (type == LB_HXG_TYPE_FAILURE) return run->result = LBGucMmioFailure;
                if (type == LB_HXG_TYPE_RETRY) return run->result = LBGucMmioRetries;
                return run->result = LBGucMmioProtocol;
            }
            if (awaitAction && type == LB_HXG_TYPE_EVENT && (header & 0xffff) == awaitAction) {
                run->replyHeader = header;
                *reply = in;
                return run->result = LBGucMmioOK;
            }
            continue;
        }
        if (io->nowUs(io->context) - begin >= timeoutUs) return run->result = LBGucMmioTimeout;
        if (!io->sleepUs(io->context, kPollUs)) return run->result = LBGucMmioIO;
    }
}

extern "C" uint32_t lb_guc_ct_request(const LBForceWakeState *wake, const LBRegisterIO *io,
                                      uint8_t *ct, uint32_t ctBytes, const uint32_t *request,
                                      uint32_t dwords, uint32_t fence, LBGucCtExchange *run,
                                      uint32_t runBytes, uint32_t *data0) {
    if (!request || !dwords || dwords > LB_CT_MAX_DATA || !data0 ||
        type_of(request[0]) != LB_HXG_TYPE_REQUEST) {
        if (run && runBytes >= sizeof(*run)) { *run = {}; run->abi = LB_GUC_MMIO_ABI;
            run->structBytes = sizeof(*run); run->fence = fence; run->result = LBGucMmioBadInput; }
        return LBGucMmioBadInput;
    }
    LBCtMessage message{}, reply{};
    message.fence = fence;
    message.count = dwords;
    for (uint32_t i = 0; i < dwords; i++) message.data[i] = request[i];
    const uint32_t status = lb_guc_ct_post(wake, io, ct, ctBytes, &message, 0, LB_GUC_CT_REPLY_US,
                                           run, runBytes, &reply);
    if (status == LBGucMmioOK) *data0 = reply.data[0] & LB_HXG_AUX_MASK;
    return status;
}

extern "C" uint32_t lb_guc_ct_enable(const LBForceWakeState *wake, const LBRegisterIO *io,
                                     uint32_t ctGgtt, LBGucMmioRun *run, uint32_t runBytes) {
    if (!run || runBytes < sizeof(*run)) return LBGucMmioBadInput;
    *run = {};
    run->abi = LB_GUC_MMIO_ABI;
    run->structBytes = sizeof(*run);
    if ((ctGgtt & 0xfff) || uint64_t(ctGgtt) + LB_CT_BYTES > (uint64_t(1) << 32))
        return run->result = LBGucMmioBadInput;
    // guc_ct_ctb_h2g_register(), guc_ct_ctb_g2h_register(), guc_ct_control_toggle().
    const struct { uint32_t key, len, value; } steps[6] = {
        {LB_KLV_H2G_CTB_DESC, 2, ctGgtt},
        {LB_KLV_H2G_CTB_ADDR, 2, ctGgtt + 2 * LB_CT_DESC_BYTES},
        {LB_KLV_H2G_CTB_SIZE, 1, LB_CT_H2G_BYTES},
        {LB_KLV_G2H_CTB_DESC, 2, ctGgtt + LB_CT_DESC_BYTES},
        {LB_KLV_G2H_CTB_ADDR, 2, ctGgtt + 2 * LB_CT_DESC_BYTES + LB_CT_H2G_BYTES},
        {LB_KLV_G2H_CTB_SIZE, 1, LB_CT_G2H_BYTES},
    };
    for (uint32_t i = 0; i < 6; i++) {
        run->step = i + 1;
        const uint32_t status = self_cfg(wake, io, steps[i].key, steps[i].len, steps[i].value, run);
        if (status != LBGucMmioOK) return run->result = status;
    }
    run->step = 7;
    const uint32_t control[2] = {request_header(LB_GUC_ACTION_CONTROL_CTB), LB_GUC_CTB_CONTROL_ENABLE};
    uint32_t data0 = 0;
    uint32_t status = lb_guc_mmio_send(wake, io, control, 2, run, &data0);
    if (status == LBGucMmioOK && data0) status = LBGucMmioUnexpectedData;
    if (status != LBGucMmioOK) return run->result = status;
    // guc_handle_mmio_msg(): report and clear early exception/crash-dump notices.
    run->step = 8;
    if (!io->read32(io->context, LB_GUC_SOFT_SCRATCH15, &run->scratch15) ||
        !io->write32(io->context, LB_GUC_SOFT_SCRATCH15, 0))
        return run->result = LBGucMmioIO;
    run->scratch15 &= LB_GUC_RECV_MSG_EXCEPTION | LB_GUC_RECV_MSG_CRASH_DUMP_POSTED;
    run->step = 0;
    return run->result = LBGucMmioOK;
}

extern "C" uint32_t lb_guc_reset(const LBForceWakeState *wake, const LBRegisterIO *io,
                                 uint32_t *gdrst, uint32_t *gucStatus) {
    if (!io || !io->read32 || !io->write32 || !io->sleepUs || !io->nowUs || !gdrst || !gucStatus)
        return LBGucMmioBadInput;
    *gdrst = *gucStatus = 0;
    if (!lb_forcewake_held(wake)) return LBGucMmioNotAwake;
    if (!io->write32(io->context, LB_GT_GDRST, LB_GT_GRDOM_GUC)) return LBGucMmioIO;
    const uint32_t status = wait(io, LB_GT_GDRST, LB_GT_GRDOM_GUC, 0, LB_GUC_RESET_US, gdrst);
    if (status != LBGucMmioOK) return status;
    if (!io->read32(io->context, 0xc000 /* GUC_STATUS */, gucStatus)) return LBGucMmioIO;
    return (*gucStatus & LB_GUC_STATUS_MIA_IN_RESET) ? LBGucMmioOK : LBGucMmioNotInReset;
}

extern "C" uint32_t lb_guc_tlb_inval_full(uint32_t seqno, LBCtMessage *out) {
    if (!out || !seqno || seqno > 0x7fff) return LBGucMmioBadInput;
    *out = {};
    out->fence = 0x8000 | seqno;
    out->count = 3;
    out->data[0] = (LB_HXG_TYPE_FAST_REQUEST << LB_HXG_TYPE_SHIFT) | LB_GUC_ACTION_TLB_INVALIDATION;
    out->data[1] = seqno;
    out->data[2] = LB_GUC_TLB_INVAL_FULL_HEAVY_FLUSH;
    return LBGucMmioOK;
}

extern "C" uint32_t lb_guc_min_preemption_timeout(uint32_t contextId, uint32_t fence, LBCtMessage *out) {
    if (!out || contextId > 0xffff || !(fence & 0x8000) || fence > 0xffff) return LBGucMmioBadInput;
    *out = {};
    out->fence = fence;
    out->count = 4;
    out->data[0] = (LB_HXG_TYPE_FAST_REQUEST << LB_HXG_TYPE_SHIFT) | LB_GUC_ACTION_UPDATE_CONTEXT_POLICIES;
    out->data[1] = contextId;
    out->data[2] = (LB_GUC_KLV_PREEMPTION_TIMEOUT << 16) | 1;
    out->data[3] = 1;
    return LBGucMmioOK;
}

extern "C" uint32_t lb_guc_hwconfig_lookup(const uint32_t *table, uint32_t bytes, uint32_t attribute,
                                          uint32_t *value) {
    if (!table || !value || (bytes & 3) || bytes > LB_GUC_HWCONFIG_BYTES) return LBGucMmioBadInput;
    uint32_t size = bytes / 4;
    while (size >= 3) {
        const uint32_t key = *table++, length = *table++;
        if (length > size - 2) return LBGucMmioProtocol;
        if (key == attribute) {
            if (!length) return LBGucMmioProtocol;
            *value = *table;
            return LBGucMmioOK;
        }
        table += length;
        size -= length + 2;
    }
    return LBGucMmioUnexpectedData;
}
