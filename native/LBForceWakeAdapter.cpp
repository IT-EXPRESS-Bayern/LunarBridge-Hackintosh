// SPDX-License-Identifier: GPL-3.0-only
// Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
// LNL read flush WA15015404425 and Forcewake protocol from Linux Xe v6.17.
#include "LBForceWakeAdapter.h"
#if !defined(LB_FORCEWAKE_HOST_TEST)
#include <IOKit/IOLib.h>
#include <kern/clock.h>
static uint32_t LBAdapterRead32(uintptr_t base, uint32_t offset) {
    return *reinterpret_cast<volatile uint32_t *>(base + offset);
}
static bool LBAdapterWrite32(uintptr_t base, uint32_t offset, uint32_t value) {
    *reinterpret_cast<volatile uint32_t *>(base + offset) = value;
    return true;
}
// A single 64-bit uncached access on x86_64, like writeq/readq on the GSM.
static uint64_t LBAdapterRead64(uintptr_t base, uint64_t offset) {
    return *reinterpret_cast<volatile uint64_t *>(base + offset);
}
static bool LBAdapterWrite64(uintptr_t base, uint64_t offset, uint64_t value) {
    *reinterpret_cast<volatile uint64_t *>(base + offset) = value;
    return true;
}
#endif

void LBForceWakeAdapter::initialize() {
    _info.abi = 1;
    _info.structBytes = sizeof(_info);
    _info.primaryStatus = _info.cleanupStatus = LBWakeIdle;
    _info.preflight = LBOptInMissing;
    lb_forcewake_init(&_wake);
}

bool LBForceWakeAdapter::guard(uint32_t offset) {
    if (!_pci || !_owner || !_map || !_opened || !_pci->isOpen(_owner) || !_base ||
        offset > _map->getLength() || _map->getLength() - offset < 4 ||
        (offset & 3) || _pmOffset < 0x40 || _pmOffset > 0xf8) return false;
    const uint32_t classCode = _pci->configRead32(kIOPCIConfigRevisionID) >> 8;
    const uint16_t command = _pci->configRead16(kIOPCIConfigCommand);
    const uint16_t pmcsr = _pci->configRead16(static_cast<uint8_t>(_pmOffset + 4));
    return _pci->configRead16(kIOPCIConfigVendorID) == 0x8086 &&
           _pci->configRead16(kIOPCIConfigDeviceID) == 0x64a0 &&
           _pci->configRead16(kIOPCIConfigSubSystemVendorID) == 0x144d &&
           _pci->configRead16(kIOPCIConfigSubSystemID) == 0xc1dd &&
           (classCode == 0x030000 || classCode == 0x038000) && command != 0xffff &&
           (command & 2) && pmcsr != 0xffff && !(pmcsr & 3) && _pci->getPowerState() == 2;
}

static bool LBPatOffset(uint32_t offset) {
    if (offset == LB_PAT_ATS_OFFSET) return true;
    for (uint32_t i = 0; i < LB_PAT_ENTRIES; ++i) {
        uint32_t entry = 0;
        if (lb_xe2_pat_register_offset(i, &entry) == LBPatOK && entry == offset) return true;
    }
    return false;
}

bool LBForceWakeAdapter::read32(uint32_t offset, uint32_t *value) {
    // No user-supplied offsets: exactly GMD main/media and FW CTL/ACK, plus
    // the PAT readback and steering semaphore while a PAT run holds the wake,
    // and the five topology fuses while readTopology() holds it.
    const bool mocs = _mocsWindow && !(offset & 3) &&
        (offset == LB_PAT_STEER_SEMAPHORE ||
         (offset >= LB_MOCS_GLOBAL0 && offset < LB_MOCS_GLOBAL0 + 4 * LB_MOCS_ENTRIES));
    const bool eu = _euWaWindow && (offset == LB_PAT_STEER_SEMAPHORE || lb_xe2_eu_wa_register_allowed(offset));
    const bool pat = mocs || eu || (_patWindow && (offset == LB_PAT_STEER_SEMAPHORE || LBPatOffset(offset)));
    const bool topo = (_topoWindow && lb_gt_topology_register_allowed(offset)) ||
                      (_engineWindow && offset == _engineBase + LB_RING_MI_MODE_REG);
    bool snapshot = false;
    for (uint32_t i = 0; _snapshotBase && i < LB_ENGINE_SNAPSHOT_REGS; ++i)
        snapshot |= offset == _snapshotBase + LB_ENGINE_SNAPSHOT_OFFSETS[i];
    snapshot |= _snapshotBase && offset == LB_GUC_STATUS;
    const bool guc = _gucWindow &&
        (lb_guc_load_register_allowed(offset) || lb_guc_mmio_register_allowed(offset) ||
         offset == LB_GGTT_VF_CAP_REG || offset == LB_GT_GDRST ||
         offset == LB_GUC_DIST_DBS_POPULATED || offset == LB_XEHP_FUSE4);
    if (!value || (offset != 0xd8c && offset != 0x380d8c &&
                   offset != LB_FW_CONTROL && offset != LB_FW_ACK && !pat && !guc && !topo && !snapshot) ||
        !guard(offset) || !guard(LB_LNL_READ_FLUSH) ||
        _info.flushWrites > UINT32_MAX - 4) return false;
    // WA15015404425: four root-tile dummy writes BEFORE EVERY MMIO read.
    // Inhibit-cache volatile accesses on x86 preserve device access ordering.
    for (uint32_t i = 0; i < 4; ++i) {
        if (!LBAdapterWrite32(_base, LB_LNL_READ_FLUSH, 0)) return false;
        ++_info.flushWrites;
    }
    *value = LBAdapterRead32(_base, offset);
    if (offset == 0xd8c || offset == 0x380d8c) ++_gmdReads;
    return true;
}

bool LBForceWakeAdapter::write32(uint32_t offset, uint32_t value) {
    const bool wake = offset == LB_FW_CONTROL && (value == LB_FW_REQUEST || value == LB_FW_RELEASE);
    // PAT values are checked against the pinned table by lb_xe2_pat_execute.
    const bool pat = _patWindow &&
        ((offset == LB_PAT_STEER_SEMAPHORE && value == 1) ||
         (offset == LB_PAT_MCR_SELECTOR && value == LB_PAT_MCR_MULTICAST) || LBPatOffset(offset));
    uint32_t mocsValue = 0;
    const bool mocs = _mocsWindow &&
        ((offset == LB_PAT_STEER_SEMAPHORE && value == 1) ||
         (offset == LB_PAT_MCR_SELECTOR && value == LB_PAT_MCR_MULTICAST) ||
         (offset >= LB_MOCS_GLOBAL0 && offset < LB_MOCS_GLOBAL0 + 4 * LB_MOCS_ENTRIES && !(offset & 3) &&
          lb_xe2_mocs_value((offset - LB_MOCS_GLOBAL0) / 4, &mocsValue) == LBPatOK && value == mocsValue));
    // EU workarounds: the steering semaphore, the one DSS selector value and
    // exactly the planned bits (masked) or a value carrying them (LSC RMW).
    bool eu = _euWaWindow &&
        ((offset == LB_PAT_STEER_SEMAPHORE && value == 1) ||
         (offset == LB_PAT_MCR_SELECTOR && value == _euSteer));
    if (_euWaWindow && !eu) {
        LBEuWaPlan plan{};
        lb_xe2_eu_wa_plan(_graphicsRevid, &plan);
        for (uint32_t i = 0; i < plan.count; ++i)
            eu |= offset == plan.offset[i] &&
                  (plan.masked[i] ? value == ((plan.set[i] << 16) | plan.set[i])
                                  : (value & plan.set[i]) == plan.set[i]);
    }
    const bool guc = _gucWindow &&
        (lb_guc_load_register_allowed(offset) || lb_guc_mmio_register_allowed(offset) ||
         (offset == LB_GGTT_WA_GMD_ID && value == 0) ||
         (offset == LB_GT_GDRST && value == LB_GT_GRDOM_GUC) ||
         (offset == LB_GGTT_TLB_INV_DESC1 && value == LB_GGTT_TLB_INV_DESC1_INVALIDATE) ||
         (offset == LB_GGTT_TLB_INV_DESC0 && value == LB_GGTT_TLB_INV_DESC0_VALID));
    bool engine = false;
    for (const auto &w : _engineWrites)
        engine |= _engineWindow && w.offset == offset && w.value == value;
    engine |= _engineWindow && _engineBase != LB_RENDER_RING_BASE && offset == LB_RCU_MODE &&
              value == ((LB_RCU_MODE_CCS_ENABLE << 16) | LB_RCU_MODE_CCS_ENABLE);
    if ((!wake && !pat && !mocs && !eu && !guc && !engine) || !guard(offset)) return false;
    return LBAdapterWrite32(_base, offset, value);
}

// GSM entries only: 8-byte aligned inside BAR +8 MiB .. +16 MiB, GuC window open.
bool LBForceWakeAdapter::read64(uint64_t offset, uint64_t *value) {
    if (!value || !_gucWindow || (offset & 7) || offset < LB_GGTT_GSM_BAR_OFFSET ||
        offset >= LB_GGTT_GSM_BAR_OFFSET + LB_GGTT_GSM_BYTES ||
        !guard(static_cast<uint32_t>(offset)) || !guard(static_cast<uint32_t>(offset + 4))) return false;
    *value = LBAdapterRead64(_base, offset);
    return true;
}
bool LBForceWakeAdapter::write64(uint64_t offset, uint64_t value) {
    if (!_gucWindow || (offset & 7) || offset < LB_GGTT_GSM_BAR_OFFSET ||
        offset >= LB_GGTT_GSM_BAR_OFFSET + LB_GGTT_GSM_BYTES ||
        !guard(static_cast<uint32_t>(offset)) || !guard(static_cast<uint32_t>(offset + 4))) return false;
    return LBAdapterWrite64(_base, offset, value);
}
bool LBForceWakeAdapter::read64Thunk(void *p, uint64_t o, uint64_t *v) {
    return static_cast<LBForceWakeAdapter *>(p)->read64(o, v);
}
bool LBForceWakeAdapter::write64Thunk(void *p, uint64_t o, uint64_t v) {
    return static_cast<LBForceWakeAdapter *>(p)->write64(o, v);
}

bool LBForceWakeAdapter::readThunk(void *p, uint32_t o, uint32_t *v) {
    return static_cast<LBForceWakeAdapter *>(p)->read32(o, v);
}
bool LBForceWakeAdapter::writeThunk(void *p, uint32_t o, uint32_t v) {
    return static_cast<LBForceWakeAdapter *>(p)->write32(o, v);
}
bool LBForceWakeAdapter::sleepThunk(void *p, uint32_t us) {
    auto adapter = static_cast<LBForceWakeAdapter *>(p);
    if (!us || us > 1000 || !adapter->guard(LB_FW_ACK)) return false;
    if (us == 1000) { IOSleep(1); return true; }
    // GuC MMIO and CT polls step in 10 µs: a short bounded spin, not a sleep.
    const uint64_t until = clockThunk(p) + us;
    while (clockThunk(p) < until) {}
    return true;
}
uint64_t LBForceWakeAdapter::clockThunk(void *) {
    uint64_t ticks = 0, ns = 0;
    clock_get_uptime(&ticks);
    absolutetime_to_nanoseconds(ticks, &ns);
    return ns / 1000;
}
LBRegisterIO LBForceWakeAdapter::io() {
    return {this, readThunk, writeThunk, sleepThunk, clockThunk};
}

void LBForceWakeAdapter::programPat() {
    LBPatPlan plan{};
    _patStatus = lb_xe2_pat_plan(_info.graphicsIP, LBPatGraphicsGt, 0, _map->getLength(),
                                 &plan, sizeof(plan));
    if (_patStatus != LBPatOK) return;
    auto callbacks = io();
    _patWindow = true;
    _patStatus = lb_xe2_pat_execute(&plan, &_wake, &callbacks, &_patRun, sizeof(_patRun));
    _patWindow = false;
}

void LBForceWakeAdapter::update() {
    _info.reads = _wake.reads + _gmdReads;
    _info.requestWrites = _wake.writes;
    _info.lastAck = _wake.lastAck;
    _info.polls = _wake.polls;
    _info.leaseReferences = _wake.references;
    _info.resourcesRetained = drained() ? 0u : 1u;
}

void LBForceWakeAdapter::closeMapping() {
    // Never destroy a mapping while our request may still be active.
    if (!lb_forcewake_drained(&_wake)) return;
    if (_map) { _map->release(); _map = nullptr; }
    _base = 0;
    if (_opened && _pci && _owner) _pci->close(_owner);
    _opened = false;
    if (_pci) { _pci->release(); _pci = nullptr; }
    _owner = nullptr;
}

void LBForceWakeAdapter::sample(IOPCIDevice *pci, IOService *owner, bool forcewake,
                               LBDeviceSnapshot *snapshot, bool patOptIn) {
    _info.enabled = forcewake ? 1u : 0u;
    if (!pci || !owner || !snapshot || !drained() || _info.attempted) return;
    _info.preflight = snapshot->policy;
    if (snapshot->policy != LBReadAllowed) return;
    if (!pci->findPCICapability(kIOPCIPowerManagementCapability, &_pmOffset) ||
        _pmOffset < 0x40 || _pmOffset > 0xf8) {
        snapshot->policy = _info.preflight = LBPowerUnknown;
        return;
    }
    if (!pci->open(owner)) {
        snapshot->policy = _info.preflight = LBProviderBusy;
        return;
    }
    _pci = pci; _pci->retain(); _owner = owner; _opened = true;
    _map = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, kIOMapInhibitCache);
    _base = _map ? _map->getVirtualAddress() : 0;
    if (!_map || !_base || _map->getLength() < 0x380d90) {
        snapshot->policy = _info.preflight = LBBarTooSmall;
        _info.primaryStatus = LBWakeIOFailed;
        closeMapping(); update(); return;
    }
    LBMMIOInput current{pci->configRead16(kIOPCIConfigVendorID), pci->configRead16(kIOPCIConfigDeviceID),
        pci->configRead16(kIOPCIConfigSubSystemVendorID), pci->configRead16(kIOPCIConfigSubSystemID),
        pci->configRead32(kIOPCIConfigRevisionID) >> 8, pci->configRead16(kIOPCIConfigCommand),
        pci->configRead16(static_cast<uint8_t>(_pmOffset + 4)), pci->getPowerState(), 1, 1};
    uint32_t gfxOffset = 0, mediaOffset = 0;
    snapshot->policy = _info.preflight = lb_mmio_preflight(&current, _map->getLength(), &gfxOffset, &mediaOffset);
    snapshot->pciCommand = current.command;
    snapshot->pmcsr = current.pmcsr;
    if (snapshot->policy != LBReadAllowed) {
        _info.primaryStatus = LBWakeIOFailed;
        closeMapping(); update(); return;
    }
    uint32_t gfx = 0, media = 0;
    if (!read32(gfxOffset, &gfx) || !read32(mediaOffset, &media)) {
        _info.primaryStatus = LBWakeIOFailed;
        closeMapping(); update(); return;
    }
    snapshot->gmdRawGraphics = gfx;
    snapshot->gmdRawMedia = media;
    snapshot->flags |= 16; // Reads occurred; validity is the separate capability.
    if (gfx == UINT32_MAX || media == UINT32_MAX) {
        _info.primaryStatus = LBWakeInvalidMMIO;
        closeMapping(); update(); return;
    }
    const bool graphicsValid = lnl_decode_gmd(gfx, &snapshot->graphics);
    const bool mediaValid = media == 0 || lnl_decode_gmd(media, &snapshot->media);
    if (graphicsValid && mediaValid) snapshot->capabilities |= LBGmdSample;
    _info.graphicsIP = snapshot->graphics.version_x100;
    _info.mediaIP = snapshot->media.version_x100;
    if (forcewake) {
        _info.attempted = 1;
        if (!graphicsValid || !mediaValid || _info.graphicsIP != 2004 ||
            (media != 0 && _info.mediaIP != 2000)) {
            _info.primaryStatus = LBWakeUnsupportedIP;
        } else {
            auto callbacks = io();
            _info.primaryStatus = lb_forcewake_get(&_wake, &callbacks);
            // Fuse topology only with the PAT opt-in: the plain probe keeps
            // touching exactly GMD and the forcewake pair.
            if (patOptIn && _info.primaryStatus == LBWakeOK) { readTopology(); programPat(); }
            // An error from get may follow a request write. Cleanup is mandatory.
            _info.cleanupStatus = _wake.owned ? lb_forcewake_put(&_wake, &callbacks) : LBWakeIdle;
            _info.completed = _info.primaryStatus == LBWakeOK && _info.cleanupStatus == LBWakeOK;
        }
    }
    closeMapping(); update();
}

// xe_gt_topology_init() and read_compute_fuses_from_reg(): read-only fuses
// of the graphics GT, only inside the held wake.
void LBForceWakeAdapter::readTopology() {
    _topology = {};
    const uint32_t *registers = lb_gt_topology_registers();
    _topoWindow = lb_forcewake_held(&_wake);
    for (uint32_t i = 0; i < LB_TOPO_REGISTERS; i++)
        if (!_topoWindow || !read32(registers[i], &_topology.raw[i])) _topology.raw[i] = LB_TOPO_NOT_READ;
    _topoWindow = false;
    _topologyStatus = lb_gt_topology_decode(&_topology);
}

uint32_t LBForceWakeAdapter::reset() {
    if (drained()) return LBWakeIdle;
    auto callbacks = io();
    const uint32_t result = _wake.owned ? lb_forcewake_put(&_wake, &callbacks) : LBWakeIdle;
    _info.cleanupStatus = result;
    _info.completed = _info.primaryStatus == LBWakeOK && result == LBWakeOK;
    closeMapping(); update();
    return result;
}

bool LBForceWakeAdapter::open(IOPCIDevice *pci, IOService *owner, uint64_t minimumBar) {
    if (!pci->findPCICapability(kIOPCIPowerManagementCapability, &_pmOffset) ||
        _pmOffset < 0x40 || _pmOffset > 0xf8 || !pci->open(owner)) return false;
    _pci = pci; _pci->retain(); _owner = owner; _opened = true;
    _map = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, kIOMapInhibitCache);
    _base = _map ? _map->getVirtualAddress() : 0;
    if (!_map || !_base || _map->getLength() < minimumBar) { closeMapping(); return false; }
    return true;
}

void LBForceWakeAdapter::bringUpGuc(IOPCIDevice *pci, IOService *owner, const LBGgttBinding *binding,
                                    uint8_t *buffer, uint32_t firmwareBytes, const LBGucBuffers *regions,
                                    const LBGucAdsLayout *ads, LBGucLoadPlan *scratch,
                                    LBGucBringup *out) {
    if (!out) return;
    *out = {};
    for (auto &q : _queues) q = {};
    _tlbSeqno = LB_TLB_INVAL_SEQNO + 1;
    out->stage = LBBringupOpen;
    if (!pci || !owner || !binding || !buffer || !regions || !ads || !scratch || !drained()) return;
    const LBGucBuffers &r = *regions;
    // The engine-aware ADS for the reload must fit the same region.
    uint32_t maxMasks[LBGucClassCount];
    LBGucAdsFullLayout maxAds{};
    if (lb_guc_ads_xe2_masks(LB_GUC_XE2_COMPUTE_MAX, maxMasks) != LBGucAdsOK ||
        lb_guc_ads_full_layout(maxMasks, ads->privateBytes, &maxAds) != LBGucAdsOK ||
        uint64_t(r.ads) + maxAds.totalBytes > r.log) return;
    if (((r.ads | r.log | r.hwconfig | r.ct) & (LB_GPU_PAGE - 1)) || r.ads < firmwareBytes ||
        uint64_t(r.ads) + ads->totalBytes > r.log || r.log + LB_GUC_LOG_BYTES > r.hwconfig ||
        r.hwconfig + LB_GUC_HWCONFIG_BYTES > r.ct || r.ct + LB_CT_BYTES > r.lrc ||
        ((r.lrc | r.hwsp | r.pdp | r.target) & (LB_GPU_PAGE - 1)) || r.hwsp < r.lrc ||
        r.pdp < r.hwsp + LB_GPU_PAGE || r.target < r.pdp + LB_FIRST_PPGTT_TABLES * LB_GPU_PAGE ||
        ((r.remap | r.batch | r.ccsLrc | r.ccsHwsp) & (LB_GPU_PAGE - 1)) || r.remap < r.target + LB_GPU_PAGE ||
        r.batch < r.remap + LB_GPU_PAGE || r.ccsLrc < r.batch + LB_GPU_PAGE || r.ccsHwsp < r.ccsLrc ||
        r.ccsHwsp + LB_GPU_PAGE > r.end ||
        r.end > binding->plan.bytes) return;
    for (uint32_t i = 0; i < LB_FIRST_PPGTT_TABLES + 3; ++i) {
        const uint64_t dma = i < LB_FIRST_PPGTT_TABLES ? r.tableDma[i]
                           : i == LB_FIRST_PPGTT_TABLES ? r.targetDma
                           : i == LB_FIRST_PPGTT_TABLES + 1 ? r.remapDma : r.batchDma;
        if (!dma || (dma & (LB_GPU_PAGE - 1)) || dma >= LB_GPU_DMA_LIMIT) return;
    }
    const void *firmware = buffer;
    // The whole GSM; that also covers GMD media, the GuC block and VF_CAP_REG.
    const uint64_t need = LB_GGTT_GSM_BAR_OFFSET + LB_GGTT_GSM_BYTES;
    if (!open(pci, owner, need)) return;
    out->stage = LBBringupPreflight;
    LBMMIOInput current{pci->configRead16(kIOPCIConfigVendorID), pci->configRead16(kIOPCIConfigDeviceID),
        pci->configRead16(kIOPCIConfigSubSystemVendorID), pci->configRead16(kIOPCIConfigSubSystemID),
        pci->configRead32(kIOPCIConfigRevisionID) >> 8, pci->configRead16(kIOPCIConfigCommand),
        pci->configRead16(static_cast<uint8_t>(_pmOffset + 4)), pci->getPowerState(), 1, 1};
    uint32_t gfxOffset = 0, mediaOffset = 0, gmd = 0;
    LnlGmdVersion graphics{};
    out->status = lb_mmio_preflight(&current, _map->getLength(), &gfxOffset, &mediaOffset);
    if (out->status == LBReadAllowed) {
        out->stage = LBBringupIdentity;
        out->status = read32(gfxOffset, &gmd) && lnl_decode_gmd(gmd, &graphics) ? graphics.version_x100 : 0;
        _graphicsRevid = out->graphicsRevid = graphics.revision;
    }
    if (out->stage != LBBringupIdentity || out->status != LB_GUC_LOAD_LNL_VERX100) {
        closeMapping(); update(); return;
    }
    auto callbacks = io();
    out->stage = LBBringupWake;
    out->status = lb_forcewake_get(&_wake, &callbacks);
    if (out->status == LBWakeOK) {
        _info.graphicsIP = graphics.version_x100;
        out->stage = LBBringupPat;
        readTopology();
        programPat();
        out->status = _patStatus;
    }
    // xe_mocs_init(): before any GuC memory traffic.
    if (out->stage == LBBringupPat && out->status == LBPatOK) {
        out->stage = LBBringupMocs;
        _mocsWindow = true;
        out->status = lb_xe2_mocs_execute(&_wake, &callbacks, &out->mocs, sizeof(out->mocs));
        _mocsWindow = false;
    }
    if (out->stage == LBBringupMocs && out->status == LBPatOK) {
        out->stage = LBBringupGgtt;
        LBGsmIO gsm{this, read64Thunk, write64Thunk};
        _gucWindow = true;
        out->status = binding->plan.barWriteEndExclusive <= _map->getLength()
            ? lb_ggtt_execute(&binding->plan, &_wake, &callbacks, &gsm, &out->ggtt, sizeof(out->ggtt))
            : static_cast<uint32_t>(LBGgttWindowInvalid);
        if (out->status == LBVmOK) {
            out->stage = LBBringupLoadPlan;
            LBGucLoadInput input{};
            input.firmwareGgtt = binding->plan.ggttGPUAddress;
            input.mappedBarBytes = _map->getLength();
            input.abi = LB_GUC_LOAD_ABI;
            input.structBytes = sizeof(input);
            input.graphicsVerX100 = graphics.version_x100;
            // LOG_PARAMS, DEBUG, DEVID and ADS; FEATURE and WA stay 0 as in Linux.
            const uint32_t revision = pci->configRead32(kIOPCIConfigRevisionID) & 0xff;
            out->adsGgtt = static_cast<uint32_t>(binding->plan.ggttGPUAddress + r.ads);
            out->logGgtt = static_cast<uint32_t>(binding->plan.ggttGPUAddress + r.log);
            // Minimal ADS as before the hwconfig load; the doorbell count is read now.
            if (lb_guc_load_params_minimal(current.device, revision, input.params,
                                           LB_GUC_CTL_MAX_DWORDS) != LBGucLoadOK ||
                !read32(LB_GUC_DIST_DBS_POPULATED, &out->doorbellsPopulated) ||
                lb_guc_ads_populate_minimal(ads, buffer + r.ads, ads->totalBytes,
                                            out->adsGgtt, out->doorbellsPopulated) != LBGucAdsOK ||
                lb_guc_ads_param(out->adsGgtt, &input.params[LB_GUC_CTL_ADS]) != LBGucAdsOK ||
                lb_guc_log_param(out->logGgtt, &input.params[LB_GUC_CTL_LOG_PARAMS]) != LBGucAdsOK ||
                !read32(LB_GUC_WOPCM_SIZE, &input.wopcmSizeRegister) ||
                !read32(LB_GUC_DMA_WOPCM_OFFSET, &input.wopcmOffsetRegister)) {
                out->status = LBGucLoadIO;
            } else {
                out->wopcmSize = input.wopcmSizeRegister;
                out->wopcmOffset = input.wopcmOffsetRegister;
                out->status = lb_guc_load_plan(&input, static_cast<const uint8_t *>(firmware), firmwareBytes, scratch, sizeof(*scratch));
            }
        }
        if (out->stage == LBBringupLoadPlan && out->status == LBGucLoadOK) {
            out->stage = LBBringupLoad;
            out->status = lb_guc_load_execute(scratch, &_wake, &callbacks, &out->load, sizeof(out->load));
        }
        // xe_guc_min_load_for_hwconfig(): hwconfig, then communication.
        if (out->stage == LBBringupLoad && out->status == LBGucLoadOK) {
            out->stage = LBBringupHwconfig;
            out->hwconfigGgtt = static_cast<uint32_t>(binding->plan.ggttGPUAddress + r.hwconfig);
            out->status = lb_guc_hwconfig_query(&_wake, &callbacks, out->hwconfigGgtt, LB_GUC_HWCONFIG_BYTES,
                                                &out->hwconfig, sizeof(out->hwconfig), &out->hwconfigBytes);
        }
        // xe_guc_enable_communication() without IRQ setup: G2H stays polled.
        if (out->stage == LBBringupHwconfig && out->status == LBGucMmioOK) {
            out->stage = LBBringupCt;
            out->ctGgtt = static_cast<uint32_t>(binding->plan.ggttGPUAddress + r.ct);
            out->status = lb_guc_ct_enable(&_wake, &callbacks, out->ctGgtt, &out->ct, sizeof(out->ct));
        }
        // First CT traffic: the hwconfig size query again, now as H2G with a
        // polled G2H response; it must match the MMIO answer.
        if (out->stage == LBBringupCt && out->status == LBGucMmioOK) {
            out->stage = LBBringupCtRoundtrip;
            const uint32_t query[4] = {LB_GUC_ACTION_GET_HWCONFIG, 0, 0, 0};
            out->status = lb_guc_ct_request(&_wake, &callbacks, buffer + r.ct, LB_CT_BYTES, query, 4, 1,
                                            &out->exchange, sizeof(out->exchange), &out->ctHwconfigBytes);
            if (out->status == LBGucMmioOK && out->ctHwconfigBytes != out->hwconfigBytes)
                out->status = LBGucMmioUnexpectedData;
        }
        // xe_uc_load_hw(): GuC reset, engine-aware ADS, upload, CT again.
        if (out->stage == LBBringupCtRoundtrip && out->status == LBGucMmioOK) {
            out->stage = LBBringupReset;
            out->status = lb_guc_reset(&_wake, &callbacks, &out->gdrst, &out->resetGucStatus);
        }
        // hw_engine_init() before the upload: RCS0 defaults and enable_ring().
        if (out->stage == LBBringupReset && out->status == LBGucMmioOK) {
            out->stage = LBBringupEngine;
            const uint32_t hwsp = static_cast<uint32_t>(binding->plan.ggttGPUAddress + r.hwsp);
            _engineBase = LB_RENDER_RING_BASE;
            out->status = lb_engine_enable_writes(_engineBase, hwsp, _engineWrites);
            _engineWindow = out->status == LBLrcOK;
            for (const auto &w : _engineWrites)
                if (out->status == LBLrcOK && !write32(w.offset, w.value)) out->status = LBGucMmioIO;
            if (out->status == LBLrcOK &&
                !read32(LB_RENDER_RING_BASE + LB_RING_MI_MODE_REG, &out->engineMiMode))
                out->status = LBGucMmioIO;
            _engineWindow = false;
            // The RCS reg_sr also holds the DSS-steered EU workarounds.
            if (out->status == LBLrcOK) {
                out->dssPerGroup = 0;
                uint32_t slices = 0, subslices = 0;
                const auto *table = reinterpret_cast<const uint32_t *>(buffer + r.hwconfig);
                if (lb_guc_hwconfig_lookup(table, out->hwconfigBytes, LB_HWCONFIG_MAX_SLICES, &slices) == LBGucMmioOK &&
                    lb_guc_hwconfig_lookup(table, out->hwconfigBytes, LB_HWCONFIG_MAX_SUBSLICES, &subslices) == LBGucMmioOK &&
                    slices)
                    out->dssPerGroup = (subslices + slices - 1) / slices;
                if (!out->dssPerGroup) out->dssPerGroup = LB_DSS_PER_GROUP_FALLBACK;
                out->status = lb_xe2_dss_steering(_topology.geometryDss | _topology.computeDss, out->dssPerGroup,
                                                  &out->dssGroup, &out->dssInstance);
                _euSteer = (out->dssGroup << LB_MTL_MCR_GROUP_SHIFT) | out->dssInstance | LB_PAT_MCR_MULTICAST;
                _euWaWindow = out->status == LBPatOK;
                if (out->status == LBPatOK)
                    out->status = lb_xe2_eu_wa_execute(&_wake, &callbacks, _graphicsRevid, out->dssGroup,
                                                       out->dssInstance, &out->euWa, sizeof(out->euWa));
                _euWaWindow = false;
            }
            // The first fused-in CCS: RCU_MODE CCS_ENABLE, then the same writes.
            out->ccsInstance = LB_CCS_NONE;
            for (uint32_t i = 0; i < 4 && out->ccsInstance == LB_CCS_NONE; ++i)
                if (_topologyStatus == 0 && (_topology.ccsMask >> i) & 1) out->ccsInstance = i;
            if (out->status == LBLrcOK && out->ccsInstance != LB_CCS_NONE) {
                _engineBase = LB_COMPUTE_RING_BASE[out->ccsInstance];
                const uint32_t ccsHwsp = static_cast<uint32_t>(binding->plan.ggttGPUAddress + r.ccsHwsp);
                out->status = lb_engine_enable_writes(_engineBase, ccsHwsp, _engineWrites);
                _engineWindow = out->status == LBLrcOK;
                if (out->status == LBLrcOK &&
                    !write32(LB_RCU_MODE, (LB_RCU_MODE_CCS_ENABLE << 16) | LB_RCU_MODE_CCS_ENABLE))
                    out->status = LBGucMmioIO;
                for (const auto &w : _engineWrites)
                    if (out->status == LBLrcOK && !write32(w.offset, w.value)) out->status = LBGucMmioIO;
                if (out->status == LBLrcOK && !read32(_engineBase + LB_RING_MI_MODE_REG, &out->ccsMiMode))
                    out->status = LBGucMmioIO;
                _engineWindow = false;
            }
        }
        if (out->stage == LBBringupEngine && out->status == LBLrcOK) {
            out->stage = LBBringupFullAds;
            uint32_t masks[LBGucClassCount];
            out->ccsMask = _topology.ccsMask;
            out->status = _topologyStatus != 0 ? LBGucAdsInput : lb_guc_ads_xe2_masks(out->ccsMask, masks);
            if (out->status == LBGucAdsOK)
                out->status = lb_guc_ads_full_layout(masks, ads->privateBytes, &out->fullAds);
            if (out->status == LBGucAdsOK)
                out->status = lb_guc_ads_populate_full(&out->fullAds, buffer + r.ads, r.log - r.ads,
                                                       out->adsGgtt, out->doorbellsPopulated);
        }
        if (out->stage == LBBringupFullAds && out->status == LBGucAdsOK) {
            out->stage = LBBringupReload;
            // Same parameters and addresses; WOPCM is locked now and is reused.
            LBGucLoadInput input{};
            input.firmwareGgtt = binding->plan.ggttGPUAddress;
            input.mappedBarBytes = _map->getLength();
            input.abi = LB_GUC_LOAD_ABI;
            input.structBytes = sizeof(input);
            input.graphicsVerX100 = graphics.version_x100;
            const uint32_t revision = pci->configRead32(kIOPCIConfigRevisionID) & 0xff;
            if (lb_guc_load_params_full(current.device, revision, out->ccsMask, input.params,
                                        LB_GUC_CTL_MAX_DWORDS) != LBGucLoadOK ||
                lb_guc_ads_param(out->adsGgtt, &input.params[LB_GUC_CTL_ADS]) != LBGucAdsOK ||
                lb_guc_log_param(out->logGgtt, &input.params[LB_GUC_CTL_LOG_PARAMS]) != LBGucAdsOK ||
                !read32(LB_GUC_WOPCM_SIZE, &input.wopcmSizeRegister) ||
                !read32(LB_GUC_DMA_WOPCM_OFFSET, &input.wopcmOffsetRegister)) {
                out->status = LBGucLoadIO;
            } else {
                out->status = lb_guc_load_plan(&input, static_cast<const uint8_t *>(firmware), firmwareBytes,
                                               scratch, sizeof(*scratch));
                if (out->status == LBGucLoadOK)
                    out->status = lb_guc_load_execute(scratch, &_wake, &callbacks, &out->reload,
                                                      sizeof(out->reload));
            }
        }
        // The reset dropped the CT registration: fresh descriptors, register again.
        if (out->stage == LBBringupReload && out->status == LBGucLoadOK) {
            out->stage = LBBringupReloadCt;
            for (uint32_t i = 0; i < LB_CT_BYTES; ++i) buffer[r.ct + i] = 0;
            out->status = lb_guc_ct_enable(&_wake, &callbacks, out->ctGgtt, &out->reloadCt,
                                           sizeof(out->reloadCt));
        }
        if (out->stage == LBBringupReloadCt && out->status == LBGucMmioOK) {
            out->stage = LBBringupReloadRoundtrip;
            const uint32_t query[4] = {LB_GUC_ACTION_GET_HWCONFIG, 0, 0, 0};
            out->status = lb_guc_ct_request(&_wake, &callbacks, buffer + r.ct, LB_CT_BYTES, query, 4, 2,
                                            &out->reloadExchange, sizeof(out->reloadExchange),
                                            &out->reloadHwconfigBytes);
            if (out->status == LBGucMmioOK && out->reloadHwconfigBytes != out->hwconfigBytes)
                out->status = LBGucMmioUnexpectedData;
        }
        if (out->stage == LBBringupReloadRoundtrip && out->status == LBGucMmioOK) {
            submitFirst(buffer, r, binding->plan.ggttGPUAddress, out);
            snapshotEngine(LB_RENDER_RING_BASE, &out->rcsState);
            if (out->ccsInstance < 4) snapshotEngine(LB_COMPUTE_RING_BASE[out->ccsInstance], &out->ccsState);
        }
        _gucWindow = false;
    }
    const bool reached = out->stage == LBBringupComplete && out->status == LBGucMmioOK;
    // Release is mandatory whenever a request may have been written.
    if (_wake.owned) {
        const uint32_t released = lb_forcewake_put(&_wake, &callbacks);
        if (released != LBWakeOK) { out->stage = LBBringupRelease; out->status = released; }
    }
    if (reached && out->stage == LBBringupComplete) out->stage = LBBringupDone;
    closeMapping(); update();
}

// One render context through the GuC (xe_lrc_init without a default LRC,
// register_exec_queue, enable_scheduling, submit_exec_queue): the ring holds
// arbitration enable and one MI_STORE_DATA_IMM to the target page, which the
// CPU then polls. A matching value is the first evidence of executed GPU work.
// xe_vm rebind of LB_FIRST_PPGTT_VA to the remap page, the GuC TLB
// invalidation xe_pt issues after it, then submit_exec_queue() again: the
// ring tail in the context image moves past two more stores and the GuC gets
// another SCHED_CONTEXT. The context ran once, so only the tail dword of its
// image is written; the saved head stays where the hardware left it.
void LBForceWakeAdapter::remapAndResubmit(uint8_t *buffer, const LBGucBuffers &r,
                                          LBGuCSchedulerContext *context, uint32_t *ringWords,
                                          uint32_t *imageWords, LBGucBringup *out) {
    auto callbacks = io();
    auto *tables = reinterpret_cast<uint64_t *>(buffer + r.pdp);
    const uint64_t tableBytes = uint64_t(LB_FIRST_PPGTT_TABLES) * LB_GPU_PAGE;
    uint64_t leaf = 0, resolved = 0, dma = 0;
    out->remapStatus = lb_ppgtt_unbind(&_ppgtt, tables, tableBytes, LB_FIRST_PPGTT_VA, 1);
    if (out->remapStatus == LBVmOK)
        out->remapStatus = lb_xe2_page_entry(LBPpgtt4K, r.remapDma, LB_PAT_INDEX_WB, 1, &leaf);
    if (out->remapStatus == LBVmOK)
        out->remapStatus = lb_ppgtt_bind(&_ppgtt, tables, tableBytes, LB_FIRST_PPGTT_VA, &leaf, 1);
    if (out->remapStatus == LBVmOK)
        out->remapStatus = lb_ppgtt_translate(&_ppgtt, tables, tableBytes,
                                              LB_FIRST_PPGTT_VA + LB_FIRST_PPGTT_OFFSET, &resolved, &dma);
    if (out->remapStatus == LBVmOK && dma != r.remapDma + LB_FIRST_PPGTT_OFFSET) out->remapStatus = LBVmCorrupt;
    if (out->remapStatus != LBVmOK) return;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    out->remapStep = 1;

    LBCtMessage message{}, reply{};
    uint8_t *ct = buffer + r.ct;
    out->remapStatus = lb_guc_tlb_inval_full(LB_TLB_INVAL_SEQNO, &message);
    if (out->remapStatus == LBGucMmioOK)
        out->remapStatus = lb_guc_ct_post(&_wake, &callbacks, ct, LB_CT_BYTES, &message,
                                          LB_GUC_ACTION_TLB_INVALIDATION_DONE, LB_GUC_CT_REPLY_US,
                                          &out->tlbExchange, sizeof(out->tlbExchange), &reply);
    out->tlbSeqno = reply.count > 1 ? reply.data[1] : 0;
    if (out->remapStatus == LBGucMmioOK && out->tlbSeqno != LB_TLB_INVAL_SEQNO)
        out->remapStatus = LBGucMmioUnexpectedData;
    if (out->remapStatus != LBGucMmioOK) return;
    out->remapStep = 2;

    uint32_t dwords = out->ringTail / 4;
    out->remapStatus = lb_mi_store_dword_ppgtt(LB_FIRST_PPGTT_VA + LB_FIRST_PPGTT_OFFSET, LB_REMAP_VALUE,
                                               ringWords + dwords);
    dwords += LB_MI_STORE_DWORD_DWORDS;
    if (out->remapStatus == LBLrcOK)
        out->remapStatus = lb_mi_store_dword_ggtt(out->targetGgtt + LB_REMAP_MARKER_OFFSET, LB_REMAP_MARKER,
                                                  ringWords + dwords);
    dwords += LB_MI_STORE_DWORD_DWORDS;
    if (out->remapStatus != LBLrcOK) return;
    out->remapRingTail = dwords * 4;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    imageWords[LB_CTX_RING_TAIL] = out->remapRingTail;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    LBGuCSchedulerPacket packet{};
    out->schedulerStatus = lb_guc_scheduler_encode(context, 1, 1, LBGuCSubmit, nullptr, 0x8005, &packet);
    out->remapStatus = out->schedulerStatus == LBGuCSchedulerOK
        ? lb_guc_ct_post(&_wake, &callbacks, ct, LB_CT_BYTES, &packet.message, 0, LB_GUC_CT_REPLY_US,
                         &out->resubmitExchange, sizeof(out->resubmitExchange), &reply)
        : static_cast<uint32_t>(LBGucMmioProtocol);
    if (out->remapStatus == LBGucMmioOK) out->schedulerStatus = lb_guc_scheduler_commit(context, 1, 1, &packet);
    if (out->remapStatus != LBGucMmioOK || out->schedulerStatus != LBGuCSchedulerOK) {
        if (out->remapStatus == LBGucMmioOK) out->remapStatus = LBGucMmioProtocol;
        return;
    }
    out->remapStep = 3;

    const auto *marker = reinterpret_cast<const uint32_t *>(buffer + r.target + LB_REMAP_MARKER_OFFSET);
    const uint64_t begin = clockThunk(this);
    for (;;) {
        out->remapMarker = __atomic_load_n(marker, __ATOMIC_ACQUIRE);
        out->remapElapsedUs = static_cast<uint32_t>(clockThunk(this) - begin);
        if (out->remapMarker == LB_REMAP_MARKER) break;
        if (out->remapElapsedUs >= LB_FIRST_SUBMIT_TIMEOUT_US) { out->remapStatus = LBGucMmioTimeout; return; }
        if (!sleepThunk(this, 10)) { out->remapStatus = LBGucMmioIO; return; }
    }
    out->remapStep = 4;
    out->remapValue = __atomic_load_n(reinterpret_cast<const uint32_t *>(buffer + r.remap + LB_FIRST_PPGTT_OFFSET),
                                      __ATOMIC_ACQUIRE);
    out->staleValue = __atomic_load_n(reinterpret_cast<const uint32_t *>(buffer + r.target + LB_FIRST_PPGTT_OFFSET),
                                      __ATOMIC_ACQUIRE);
    if (out->remapValue != LB_REMAP_VALUE || out->staleValue != LB_FIRST_PPGTT_VALUE) {
        out->remapStatus = LBGucMmioUnexpectedData;
        return;
    }
    out->remapStep = 5;
}

// A second exec queue on the same VM: one CCS context (xe2_xcs_offsets at the
// fused-in CCS base, GuC class compute, logical mask 1) registered, enabled
// and scheduled with one compute-class job that runs the rewritten batch page.
void LBForceWakeAdapter::runComputeJob(uint8_t *buffer, const LBGucBuffers &r, LBGucBringup *out) {
    auto callbacks = io();
    const uint32_t base = LB_COMPUTE_RING_BASE[out->ccsInstance];
    const uint32_t lrcGgtt = out->lrcGgtt + (r.ccsLrc - r.lrc);
    LBLrcLayout layout{};
    LBLrcImage image{};
    out->ccsStatus = lb_lrc_layout(LBLrcComputeClass, LB_LRC_DEFAULT_RING_BYTES, 0, &layout, sizeof(layout));
    if (out->ccsStatus == LBLrcOK && uint64_t(r.ccsLrc) + layout.totalBytes > r.ccsHwsp) out->ccsStatus = LBLrcRange;
    if (out->ccsStatus == LBLrcOK)
        out->ccsStatus = lb_lrc_build(&layout, lrcGgtt, r.tableDma[0], 1, 0, &image, sizeof(image));
    if (out->ccsStatus != LBLrcOK) return;
    uint32_t ring[LB_LRC_MAX_PROLOGUE + LB_RING_JOB_MAX_DWORDS] = {}, dwords = 0, jobDwords = 0;
    for (uint32_t i = 0; i < image.prologueDwords; ++i) ring[dwords++] = image.prologue[i];
    const LBRingJob job{LBLrcComputeClass, static_cast<uint32_t>(lrcGgtt + layout.pphwspOffset),
                        LB_JOB_BATCH_VA, LB_JOB_SEQNO, 1, _graphicsRevid, base};
    out->ccsStatus = lb_ring_job_emit(&job, ring + dwords, LB_RING_JOB_MAX_DWORDS, &jobDwords);
    dwords += jobDwords;
    if (out->ccsStatus == LBLrcOK)
        out->ccsStatus = lb_lrc_build(&layout, lrcGgtt, r.tableDma[0], 1, dwords * 4, &image, sizeof(image));
    auto *words = reinterpret_cast<uint32_t *>(buffer + r.ccsLrc + layout.imageOffset);
    const uint32_t capacity = static_cast<uint32_t>(layout.imageBytes / 4);
    uint32_t skeleton = 0;
    if (out->ccsStatus == LBLrcOK) {
        for (uint64_t i = 0; i < layout.totalBytes; ++i) buffer[r.ccsLrc + i] = 0;
        out->ccsStatus = lb_lrc_skeleton(LBLrcComputeClass, base, words, capacity, &skeleton);
    }
    if (out->ccsStatus == LBLrcOK) out->ccsStatus = lb_lrc_apply(&image, words, capacity);
    if (out->ccsStatus != LBLrcOK) return;
    auto *ringWords = reinterpret_cast<uint32_t *>(buffer + r.ccsLrc + layout.ringOffset);
    for (uint32_t i = 0; i < dwords; ++i) ringWords[i] = ring[i];
    // The batch page now stores LB_CCS_VALUE; the render job has completed.
    auto *batch = reinterpret_cast<uint32_t *>(buffer + r.batch);
    out->ccsStatus = lb_mi_store_dword_ppgtt(LB_FIRST_PPGTT_VA + LB_CCS_OFFSET, LB_CCS_VALUE, batch);
    if (out->ccsStatus != LBLrcOK) return;
    out->ccsDescriptor = image.descriptor;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    out->ccsStep = 1;

    LBGuCSchedulerContext context{};
    LBGuCSchedulerPacket packet{};
    LBCtMessage reply{};
    uint8_t *ct = buffer + r.ct;
    const LBGuCSchedulerRegistration registration{image.descriptor, LBLrcComputeClass, 1, {0, 0}};
    const uint32_t fences[3] = {0x8007, 0x8008, 0x8009};
    const uint32_t ops[3] = {LBGuCRegister, LBGuCEnable, LBGuCSubmit};
    const uint32_t awaits[3] = {0, 0x1002, 0};
    out->schedulerStatus = lb_guc_scheduler_init(&context, 1, LB_CCS_CONTEXT_ID, 1);
    for (uint32_t k = 0; k < 3; ++k) {
        if (out->schedulerStatus == LBGuCSchedulerOK)
            out->schedulerStatus = lb_guc_scheduler_encode(&context, 1, 1, ops[k], k ? nullptr : &registration,
                                                           fences[k], &packet);
        out->ccsStatus = out->schedulerStatus == LBGuCSchedulerOK
            ? lb_guc_ct_post(&_wake, &callbacks, ct, LB_CT_BYTES, &packet.message, awaits[k], LB_GUC_CT_REPLY_US,
                             &out->ccsExchange[k], sizeof(out->ccsExchange[k]), &reply)
            : static_cast<uint32_t>(LBGucMmioProtocol);
        if (out->ccsStatus == LBGucMmioOK)
            out->schedulerStatus = lb_guc_scheduler_commit(&context, 1, 1, &packet);
        if (out->ccsStatus == LBGucMmioOK && out->schedulerStatus == LBGuCSchedulerOK && ops[k] == LBGuCEnable) {
            LBGuCSchedulerObservation event{};
            out->schedulerStatus = lb_guc_scheduler_receive(&context, 1, 1, &reply, &event);
            if (out->schedulerStatus == LBGuCSchedulerOK && context.phase != LBGuCEnabledEventObserved)
                out->schedulerStatus = LBGuCSchedulerState;
        }
        if (out->ccsStatus != LBGucMmioOK || out->schedulerStatus != LBGuCSchedulerOK) {
            if (out->ccsStatus == LBGucMmioOK) out->ccsStatus = LBGucMmioProtocol;
            return;
        }
        out->ccsStep = 2 + k;  // 2 registered, 3 enabled, 4 scheduled
    }

    const auto *seqno = reinterpret_cast<const uint32_t *>(buffer + r.ccsLrc + layout.pphwspOffset + LB_LRC_SEQNO_OFFSET);
    const uint64_t begin = clockThunk(this);
    for (;;) {
        out->ccsSeqno = __atomic_load_n(seqno, __ATOMIC_ACQUIRE);
        out->ccsElapsedUs = static_cast<uint32_t>(clockThunk(this) - begin);
        if (out->ccsSeqno == LB_JOB_SEQNO) break;
        if (out->ccsElapsedUs >= LB_FIRST_SUBMIT_TIMEOUT_US) { out->ccsStatus = LBGucMmioTimeout; return; }
        if (!sleepThunk(this, 10)) { out->ccsStatus = LBGucMmioIO; return; }
    }
    out->ccsStep = 5;
    out->ccsValue = __atomic_load_n(reinterpret_cast<const uint32_t *>(buffer + r.remap + LB_CCS_OFFSET),
                                    __ATOMIC_ACQUIRE);
    if (out->ccsValue != LB_CCS_VALUE) { out->ccsStatus = LBGucMmioUnexpectedData; return; }
    out->ccsStep = 6;
    const uint32_t pphwsp = static_cast<uint32_t>(r.ccsLrc + layout.pphwspOffset);
    runWaJob(buffer, r, _ggttBase, &context, ringWords, words, pphwsp, LB_JOB_SEQNO + 1, 0x800A,
             LBLrcComputeClass, base, &out->ccsWa);
    // A job written to the ring but never seen complete leaves the queue unusable.
    if (out->ccsWa.step != 0 && out->ccsWa.step < 3) return;
    _queues[LB_QUEUE_COMPUTE] = {context, static_cast<uint32_t>(r.ccsLrc + layout.ringOffset),
                                 static_cast<uint32_t>(r.ccsLrc + layout.imageOffset), pphwsp,
                                 static_cast<uint32_t>(lrcGgtt + layout.pphwspOffset), words[LB_CTX_RING_TAIL],
                                 LB_JOB_SEQNO + (out->ccsWa.step >= 3 ? 2 : 1), 1, LBLrcComputeClass, base};
}

// The third submission in the form every later job takes: a batch buffer in
// the context's PPGTT, started from the ring by the xe_ring_ops sequence with
// its seqno written to the PPHWSP by a PIPE_CONTROL, which the CPU polls the
// way the Linux fence does. The batch lands in a page not bound before, so no
// TLB invalidation precedes it; flushTlb follows the earlier rebind.
void LBForceWakeAdapter::runBatchJob(uint8_t *buffer, const LBGucBuffers &r,
                                     LBGuCSchedulerContext *context, uint32_t *ringWords,
                                     uint32_t *imageWords, uint32_t pphwsp, LBGucBringup *out) {
    auto callbacks = io();
    auto *tables = reinterpret_cast<uint64_t *>(buffer + r.pdp);
    const uint64_t tableBytes = uint64_t(LB_FIRST_PPGTT_TABLES) * LB_GPU_PAGE;
    auto *batch = reinterpret_cast<uint32_t *>(buffer + r.batch);
    uint64_t leaf = 0;
    out->jobStatus = lb_mi_store_dword_ppgtt(LB_FIRST_PPGTT_VA + LB_JOB_OFFSET, LB_JOB_VALUE, batch);
    batch[LB_MI_STORE_DWORD_DWORDS] = LB_MI_BATCH_BUFFER_END;
    batch[LB_MI_STORE_DWORD_DWORDS + 1] = LB_MI_NOOP;
    if (out->jobStatus == LBLrcOK)
        out->jobStatus = lb_xe2_page_entry(LBPpgtt4K, r.batchDma, LB_PAT_INDEX_WB, 1, &leaf);
    if (out->jobStatus == LBVmOK)
        out->jobStatus = lb_ppgtt_bind(&_ppgtt, tables, tableBytes, LB_JOB_BATCH_VA, &leaf, 1);
    if (out->jobStatus != LBVmOK) return;
    out->jobStep = 1;

    const LBRingJob job{LBLrcRenderClass, out->lrcGgtt + (pphwsp - r.lrc), LB_JOB_BATCH_VA, LB_JOB_SEQNO,
                        1, _graphicsRevid, LB_RENDER_RING_BASE};
    const uint32_t at = out->remapRingTail / 4;
    out->jobStatus = lb_ring_job_emit(&job, ringWords + at, LB_RING_JOB_MAX_DWORDS, &out->jobDwords);
    if (out->jobStatus != LBLrcOK) return;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    imageWords[LB_CTX_RING_TAIL] = (at + out->jobDwords) * 4;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    LBGuCSchedulerPacket packet{};
    LBCtMessage reply{};
    out->schedulerStatus = lb_guc_scheduler_encode(context, 1, 1, LBGuCSubmit, nullptr, 0x8006, &packet);
    out->jobStatus = out->schedulerStatus == LBGuCSchedulerOK
        ? lb_guc_ct_post(&_wake, &callbacks, buffer + r.ct, LB_CT_BYTES, &packet.message, 0, LB_GUC_CT_REPLY_US,
                         &out->jobExchange, sizeof(out->jobExchange), &reply)
        : static_cast<uint32_t>(LBGucMmioProtocol);
    if (out->jobStatus == LBGucMmioOK) out->schedulerStatus = lb_guc_scheduler_commit(context, 1, 1, &packet);
    if (out->jobStatus != LBGucMmioOK || out->schedulerStatus != LBGuCSchedulerOK) {
        if (out->jobStatus == LBGucMmioOK) out->jobStatus = LBGucMmioProtocol;
        return;
    }
    out->jobStep = 2;

    const auto *seqno = reinterpret_cast<const uint32_t *>(buffer + pphwsp + LB_LRC_SEQNO_OFFSET);
    const uint64_t begin = clockThunk(this);
    for (;;) {
        out->jobSeqno = __atomic_load_n(seqno, __ATOMIC_ACQUIRE);
        out->jobElapsedUs = static_cast<uint32_t>(clockThunk(this) - begin);
        if (out->jobSeqno == LB_JOB_SEQNO) break;
        if (out->jobElapsedUs >= LB_FIRST_SUBMIT_TIMEOUT_US) { out->jobStatus = LBGucMmioTimeout; return; }
        if (!sleepThunk(this, 10)) { out->jobStatus = LBGucMmioIO; return; }
    }
    out->jobStep = 3;
    out->jobStartSeqno = __atomic_load_n(reinterpret_cast<const uint32_t *>(
        buffer + pphwsp + LB_LRC_START_SEQNO_OFFSET), __ATOMIC_ACQUIRE);
    out->jobValue = __atomic_load_n(reinterpret_cast<const uint32_t *>(buffer + r.remap + LB_JOB_OFFSET),
                                    __ATOMIC_ACQUIRE);
    if (out->jobValue != LB_JOB_VALUE || out->jobStartSeqno != LB_JOB_SEQNO) {
        out->jobStatus = LBGucMmioUnexpectedData;
        return;
    }
    out->jobStep = 4;
}

void LBForceWakeAdapter::runWaJob(uint8_t *buffer, const LBGucBuffers &r, uint32_t ggttBase,
                                  LBGuCSchedulerContext *context, uint32_t *ringWords, uint32_t *imageWords,
                                  uint32_t pphwsp, uint32_t seqno, uint32_t fence, uint32_t engineClass,
                                  uint32_t mmioBase, LBLrcWaRun *out) {
    auto callbacks = io();
    LBLrcWaPlan plan{};
    if (!read32(LB_XEHP_FUSE4, &out->fuse4)) { out->status = LBGucMmioIO; return; }
    out->status = lb_xe2_lrc_wa_plan(engineClass, mmioBase, _graphicsRevid, out->fuse4, &plan);
    auto *batch = reinterpret_cast<uint32_t *>(buffer + r.batch);
    auto *readback = reinterpret_cast<uint32_t *>(buffer + r.remap + LB_LRC_WA_READBACK);
    if (out->status == LBLrcOK) {
        out->count = plan.count;
        for (uint32_t i = 0; i < plan.count; ++i) { out->offset[i] = plan.offset[i]; readback[i] = 0; }
        out->status = lb_xe2_lrc_wa_job(&plan, engineClass, ggttBase + r.remap + LB_LRC_WA_READBACK,
                                        batch, LB_GPU_PAGE / 4, &out->dwords);
    }
    if (out->status != LBLrcOK) return;
    const LBRingJob job{engineClass, ggttBase + pphwsp, uint64_t(ggttBase) + r.batch,
                        seqno, LB_RING_JOB_GGTT_BATCH, _graphicsRevid, mmioBase};
    const uint32_t at = imageWords[LB_CTX_RING_TAIL] / 4;
    uint32_t dwords = 0;
    out->status = lb_ring_job_emit(&job, ringWords + at, LB_RING_JOB_MAX_DWORDS, &dwords);
    if (out->status != LBLrcOK) return;
    LBGuCSchedulerPacket packet{};
    out->schedulerStatus = lb_guc_scheduler_encode(context, 1, context->epoch, LBGuCSubmit, nullptr, fence, &packet);
    if (out->schedulerStatus != LBGuCSchedulerOK) { out->status = LBGucMmioProtocol; return; }
    out->step = 1;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    imageWords[LB_CTX_RING_TAIL] = (at + dwords) * 4;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    LBCtMessage reply{};
    out->status = lb_guc_ct_post(&_wake, &callbacks, buffer + r.ct, LB_CT_BYTES, &packet.message, 0,
                                 LB_GUC_CT_REPLY_US, &out->exchange, sizeof(out->exchange), &reply);
    if (out->status == LBGucMmioOK)
        out->schedulerStatus = lb_guc_scheduler_commit(context, 1, context->epoch, &packet);
    if (out->status != LBGucMmioOK || out->schedulerStatus != LBGuCSchedulerOK) {
        if (out->status == LBGucMmioOK) out->status = LBGucMmioProtocol;
        return;
    }
    out->step = 2;
    const auto *seen = reinterpret_cast<const uint32_t *>(buffer + pphwsp + LB_LRC_SEQNO_OFFSET);
    const uint64_t begin = clockThunk(this);
    while (__atomic_load_n(seen, __ATOMIC_ACQUIRE) != seqno) {
        if (static_cast<uint32_t>(clockThunk(this) - begin) >= LB_FIRST_SUBMIT_TIMEOUT_US) {
            out->status = LBGucMmioTimeout; return;
        }
        if (!sleepThunk(this, 10)) { out->status = LBGucMmioIO; return; }
    }
    out->step = 3;
    for (uint32_t i = 0; i < plan.count; ++i) {
        out->readback[i] = __atomic_load_n(readback + i, __ATOMIC_ACQUIRE);
        if ((out->readback[i] & plan.set[i]) != plan.set[i]) out->status = LBGucMmioUnexpectedData;
    }
    if (out->status == LBGucMmioOK) out->step = 4;
}

void LBForceWakeAdapter::submitFirst(uint8_t *buffer, const LBGucBuffers &r, uint64_t ggttBase,
                                     LBGucBringup *out) {
    auto callbacks = io();
    out->stage = LBBringupContext;
    out->ppgttStatus = LBVmInput;          // tree not built
    out->ppgttResult = LBGucMmioFailure;   // PPGTT store not observed
    _ggttBase = static_cast<uint32_t>(ggttBase);
    out->lrcGgtt = static_cast<uint32_t>(ggttBase + r.lrc);
    out->targetGgtt = static_cast<uint32_t>(ggttBase + r.target);
    LBLrcLayout layout{};
    LBLrcImage image{};
    out->status = lb_lrc_layout(LBLrcRenderClass, LB_LRC_DEFAULT_RING_BYTES, 0, &layout, sizeof(layout));
    if (out->status == LBLrcOK && uint64_t(r.lrc) + layout.totalBytes > r.hwsp) out->status = LBLrcRange;
    uint32_t ring[40] = {};
    uint32_t dwords = 0;
    if (out->status == LBLrcOK) {
        // Ring: the prologue lb_lrc_build() returns, then the store, then a
        // NOOP pair so the tail stays 8-byte aligned.
        out->status = lb_lrc_build(&layout, out->lrcGgtt, r.tableDma[0], 1, 0, &image, sizeof(image));
        for (uint32_t i = 0; out->status == LBLrcOK && i < image.prologueDwords; ++i) ring[dwords++] = image.prologue[i];
        for (uint32_t i = 0; out->status == LBLrcOK && i < LB_FIRST_COPY_DWORDS; ++i) {
            out->status = lb_mi_copy_dword_ggtt(out->targetGgtt + LB_FIRST_COPY_DST + 4 * i,
                                                out->targetGgtt + LB_FIRST_COPY_SRC + 4 * i, ring + dwords);
            dwords += LB_MI_COPY_DWORD_DWORDS;
        }
        if (out->status == LBLrcOK)
            out->status = lb_mi_store_dword_ggtt(out->targetGgtt, LB_FIRST_SUBMIT_VALUE, ring + dwords);
        dwords += LB_MI_STORE_DWORD_DWORDS;
        if (out->status == LBLrcOK)
            out->status = lb_mi_store_dword_ppgtt(LB_FIRST_PPGTT_VA + LB_FIRST_PPGTT_OFFSET,
                                                  LB_FIRST_PPGTT_VALUE, ring + dwords);
        dwords += LB_MI_STORE_DWORD_DWORDS;
        if (dwords & 1) ring[dwords++] = LB_MI_NOOP;
        out->ringTail = dwords * 4;
    }
    if (out->status == LBLrcOK)
        out->status = lb_lrc_build(&layout, out->lrcGgtt, r.tableDma[0], 1, out->ringTail, &image, sizeof(image));
    auto *words = reinterpret_cast<uint32_t *>(buffer + r.lrc + layout.imageOffset);
    const uint32_t capacity = static_cast<uint32_t>(layout.imageBytes / 4);
    if (out->status == LBLrcOK) {
        for (uint64_t i = 0; i < layout.totalBytes; ++i) buffer[r.lrc + i] = 0;
        for (uint32_t i = 0; i < LB_GPU_PAGE; ++i) buffer[r.target + i] = buffer[r.remap + i] = buffer[r.batch + i] = 0;
        for (uint32_t i = 0; i < LB_GPU_PAGE; ++i) buffer[r.hwsp + i] = 0;
        out->status = lb_lrc_skeleton(LBLrcRenderClass, LB_RENDER_RING_BASE, words, capacity,
                                      &out->skeletonDwords);
    }
    if (out->status == LBLrcOK) {
        // The tree: zeroed tables, one write-back leaf for the target page.
        auto *tables = reinterpret_cast<uint64_t *>(buffer + r.pdp);
        const uint64_t tableBytes = uint64_t(LB_FIRST_PPGTT_TABLES) * LB_GPU_PAGE;
        uint64_t leaf = 0;
        out->ppgttStatus = lb_xe2_page_entry(LBPpgtt4K, r.targetDma, LB_PAT_INDEX_WB, 1, &leaf);
        if (out->ppgttStatus == LBVmOK)
            out->ppgttStatus = lb_ppgtt_init(&_ppgtt, sizeof(_ppgtt), r.tableDma, LB_FIRST_PPGTT_TABLES,
                                             tables, tableBytes);
        if (out->ppgttStatus == LBVmOK)
            out->ppgttStatus = lb_ppgtt_bind(&_ppgtt, tables, tableBytes, LB_FIRST_PPGTT_VA, &leaf, 1);
        uint64_t resolved = 0, dma = 0;
        if (out->ppgttStatus == LBVmOK)
            out->ppgttStatus = lb_ppgtt_translate(&_ppgtt, tables, tableBytes,
                                                  LB_FIRST_PPGTT_VA + LB_FIRST_PPGTT_OFFSET, &resolved, &dma);
        if (out->ppgttStatus == LBVmOK && (dma != r.targetDma + LB_FIRST_PPGTT_OFFSET ||
                                           image.pageDirectoryEntry != _ppgtt.rootEntry))
            out->ppgttStatus = LBVmCorrupt;
        out->ppgttTables = _ppgtt.tablesUsed;
        out->ppgttRootEntry = _ppgtt.rootEntry;
        if (out->ppgttStatus != LBVmOK) out->status = LBLrcRange;
    }
    if (out->status == LBLrcOK) out->status = lb_lrc_apply(&image, words, capacity);
    if (out->status != LBLrcOK) return;
    auto *ringWords = reinterpret_cast<uint32_t *>(buffer + r.lrc + layout.ringOffset);
    for (uint32_t i = 0; i < dwords; ++i) ringWords[i] = ring[i];
    auto *pattern = reinterpret_cast<uint32_t *>(buffer + r.target + LB_FIRST_COPY_SRC);
    for (uint32_t i = 0; i < LB_FIRST_COPY_DWORDS; ++i) pattern[i] = LB_FIRST_COPY_PATTERN | i;
    out->descriptor = image.descriptor;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    LBGuCSchedulerContext context{};
    LBGuCSchedulerPacket packet{};
    LBCtMessage reply{};
    LBGuCSchedulerRegistration registration{image.descriptor, LBLrcRenderClass, 1, {0, 0}};
    uint8_t *ct = buffer + r.ct;
    out->stage = LBBringupRegister;
    out->schedulerStatus = lb_guc_scheduler_init(&context, 1, LB_FIRST_CONTEXT_ID, 1);
    if (out->schedulerStatus == LBGuCSchedulerOK)
        out->schedulerStatus = lb_guc_scheduler_encode(&context, 1, 1, LBGuCRegister, &registration, 0x8001, &packet);
    out->status = out->schedulerStatus == LBGuCSchedulerOK
        ? lb_guc_ct_post(&_wake, &callbacks, ct, LB_CT_BYTES, &packet.message, 0, LB_GUC_CT_REPLY_US,
                         &out->registerExchange, sizeof(out->registerExchange), &reply)
        : static_cast<uint32_t>(LBGucMmioProtocol);
    if (out->status == LBGucMmioOK) out->schedulerStatus = lb_guc_scheduler_commit(&context, 1, 1, &packet);
    if (out->status != LBGucMmioOK || out->schedulerStatus != LBGuCSchedulerOK) {
        if (out->status == LBGucMmioOK) out->status = LBGucMmioProtocol;
        return;
    }
    // SCHED_CONTEXT_MODE_SET enable, answered by SCHED_CONTEXT_MODE_DONE.
    out->stage = LBBringupEnable;
    out->schedulerStatus = lb_guc_scheduler_encode(&context, 1, 1, LBGuCEnable, nullptr, 0x8002, &packet);
    out->status = out->schedulerStatus == LBGuCSchedulerOK
        ? lb_guc_ct_post(&_wake, &callbacks, ct, LB_CT_BYTES, &packet.message, 0x1002, LB_GUC_CT_REPLY_US,
                         &out->enableExchange, sizeof(out->enableExchange), &reply)
        : static_cast<uint32_t>(LBGucMmioProtocol);
    if (out->status == LBGucMmioOK) out->schedulerStatus = lb_guc_scheduler_commit(&context, 1, 1, &packet);
    if (out->status == LBGucMmioOK && out->schedulerStatus == LBGuCSchedulerOK)
        out->schedulerStatus = lb_guc_scheduler_receive(&context, 1, 1, &reply, &out->enableEvent);
    if (out->status != LBGucMmioOK || out->schedulerStatus != LBGuCSchedulerOK ||
        context.phase != LBGuCEnabledEventObserved) {
        if (out->status == LBGucMmioOK) out->status = LBGucMmioProtocol;
        return;
    }
    // SCHED_CONTEXT: the GuC loads the context and runs its ring to the tail.
    out->stage = LBBringupSubmit;
    out->schedulerStatus = lb_guc_scheduler_encode(&context, 1, 1, LBGuCSubmit, nullptr, 0x8003, &packet);
    out->status = out->schedulerStatus == LBGuCSchedulerOK
        ? lb_guc_ct_post(&_wake, &callbacks, ct, LB_CT_BYTES, &packet.message, 0, LB_GUC_CT_REPLY_US,
                         &out->submitExchange, sizeof(out->submitExchange), &reply)
        : static_cast<uint32_t>(LBGucMmioProtocol);
    if (out->status == LBGucMmioOK) out->schedulerStatus = lb_guc_scheduler_commit(&context, 1, 1, &packet);
    if (out->status != LBGucMmioOK || out->schedulerStatus != LBGuCSchedulerOK) {
        if (out->status == LBGucMmioOK) out->status = LBGucMmioProtocol;
        return;
    }
    out->stage = LBBringupComplete;
    const auto *target = reinterpret_cast<const uint32_t *>(buffer + r.target);
    const uint64_t begin = clockThunk(this);
    for (;;) {
        out->targetValue = __atomic_load_n(target, __ATOMIC_ACQUIRE);
        out->submitElapsedUs = static_cast<uint32_t>(clockThunk(this) - begin);
        if (out->targetValue == LB_FIRST_SUBMIT_VALUE) {
            // The marker comes last in the ring: the copies must be complete.
            const auto *copied = reinterpret_cast<const uint32_t *>(buffer + r.target + LB_FIRST_COPY_DST);
            out->status = LBGucMmioOK;
            for (uint32_t i = 0; i < LB_FIRST_COPY_DWORDS; ++i) {
                out->copied[i] = __atomic_load_n(copied + i, __ATOMIC_ACQUIRE);
                if (out->copied[i] != (LB_FIRST_COPY_PATTERN | i)) out->status = LBGucMmioUnexpectedData;
            }
            break;
        }
        if (out->submitElapsedUs >= LB_FIRST_SUBMIT_TIMEOUT_US) { out->status = LBGucMmioTimeout; return; }
        if (!sleepThunk(this, 10)) { out->status = LBGucMmioIO; return; }
    }
    // The PPGTT store follows the marker; a fault there leaves the GGTT result.
    const auto *walked = reinterpret_cast<const uint32_t *>(buffer + r.target + LB_FIRST_PPGTT_OFFSET);
    for (;;) {
        out->ppgttValue = __atomic_load_n(walked, __ATOMIC_ACQUIRE);
        if (out->ppgttValue == LB_FIRST_PPGTT_VALUE) {
            out->ppgttResult = LBGucMmioOK;
            remapAndResubmit(buffer, r, &context, ringWords, words, out);
            if (out->remapStep == 5)
                runBatchJob(buffer, r, &context, ringWords, words,
                            static_cast<uint32_t>(r.lrc + layout.pphwspOffset), out);
            if (out->jobStep == 4)
                runWaJob(buffer, r, static_cast<uint32_t>(ggttBase), &context, ringWords, words,
                         static_cast<uint32_t>(r.lrc + layout.pphwspOffset), LB_JOB_SEQNO + 1, 0x8004,
                         LBLrcRenderClass, LB_RENDER_RING_BASE, &out->lrcWa);
            // A job written to the ring but never seen complete leaves the queue unusable.
            if (out->jobStep == 4 && (out->lrcWa.step == 0 || out->lrcWa.step >= 3))
                _queues[LB_QUEUE_RENDER] = {context, static_cast<uint32_t>(r.lrc + layout.ringOffset),
                          static_cast<uint32_t>(r.lrc + layout.imageOffset),
                          static_cast<uint32_t>(r.lrc + layout.pphwspOffset),
                          static_cast<uint32_t>(out->lrcGgtt + layout.pphwspOffset),
                          words[LB_CTX_RING_TAIL], LB_JOB_SEQNO + (out->lrcWa.step >= 3 ? 2 : 1), 1,
                          LBLrcRenderClass, LB_RENDER_RING_BASE};
            if (out->jobStep == 4 && out->ccsInstance != LB_CCS_NONE) runComputeJob(buffer, r, out);
            return;
        }
        if (static_cast<uint32_t>(clockThunk(this) - begin) >= LB_FIRST_SUBMIT_TIMEOUT_US) {
            out->ppgttResult = LBGucMmioTimeout; return;
        }
        if (!sleepThunk(this, 10)) { out->ppgttResult = LBGucMmioIO; return; }
    }
}

// Read-only engine state while the wake is held: what a hang report needs to
// tell a stuck ring (HEAD != TAIL, ACTHD, BBADDR) from a faulted one (EIR,
// ESR, IPEHR) and whether the context ran (EXECLIST status, timestamp).
void LBForceWakeAdapter::snapshotEngine(uint32_t base, LBEngineSnapshot *out) {
    *out = {};
    out->base = base;
    if (!_wake.owned) return;
    _snapshotBase = base;
    uint32_t n = 0;
    while (n < LB_ENGINE_SNAPSHOT_REGS && read32(base + LB_ENGINE_SNAPSHOT_OFFSETS[n], &out->value[n])) ++n;
    out->count = n;
    if (!read32(LB_GUC_STATUS, &out->gucStatus)) out->gucStatus = 0xffffffffu;
    _snapshotBase = 0;
}

// One scheduler transition of a recovery: encode, post (awaiting `event` if
// set), commit, and for awaited events parse the reply into `phase`.
static uint32_t lb_recovery_step(const LBForceWakeState *wake, const LBRegisterIO *io, uint8_t *ct,
                                 LBGuCSchedulerContext *context, uint32_t operation,
                                 const LBGuCSchedulerRegistration *registration, uint32_t fence,
                                 uint32_t event, uint32_t phase, LBGucCtExchange *run, uint32_t *scheduler) {
    LBGuCSchedulerPacket packet{};
    LBCtMessage reply{};
    *scheduler = lb_guc_scheduler_encode(context, 1, context->epoch, operation, registration, fence, &packet);
    if (*scheduler != LBGuCSchedulerOK) return LBGucMmioProtocol;
    uint32_t status = lb_guc_ct_post(wake, io, ct, LB_CT_BYTES, &packet.message, event, LB_GUC_CT_REPLY_US,
                                     run, sizeof(*run), &reply);
    if (status != LBGucMmioOK) return status;
    *scheduler = lb_guc_scheduler_commit(context, 1, context->epoch, &packet);
    if (*scheduler == LBGuCSchedulerOK && event) {
        LBGuCSchedulerObservation observed{};
        *scheduler = lb_guc_scheduler_receive(context, 1, context->epoch, &reply, &observed);
    }
    if (*scheduler == LBGuCSchedulerOK && context->phase != phase) *scheduler = LBGuCSchedulerState;
    return *scheduler == LBGuCSchedulerOK ? static_cast<uint32_t>(LBGucMmioOK)
                                          : static_cast<uint32_t>(LBGucMmioProtocol);
}

// guc_exec_queue_timedout_job() for a hung queue: set_min_preemption_timeout(),
// SCHED_CONTEXT_MODE_SET disable and its MODE_DONE (the GuC preempts, or
// resets the engine when the context does not yield), then
// DEREGISTER_CONTEXT and DEREGISTER_DONE. After that the GuC no longer reads
// the LRC. Linux bans such a queue; here rebuildQueue() replaces it.
bool LBForceWakeAdapter::stopQueue(uint8_t *buffer, const LBGucBuffers &r, uint32_t queue, LBQueueRecovery *out) {
    auto callbacks = io();
    Queue &q = _queues[queue];
    LBGuCSchedulerContext context = q.context;
    uint8_t *ct = buffer + r.ct;
    LBCtMessage message{}, reply{};
    out->contextId = context.contextId;
    out->status = lb_guc_min_preemption_timeout(context.contextId, LB_RECOVERY_FENCE, &message);
    if (out->status == LBGucMmioOK)
        out->status = lb_guc_ct_post(&_wake, &callbacks, ct, LB_CT_BYTES, &message, 0, LB_GUC_CT_REPLY_US,
                                     &out->policy, sizeof(out->policy), &reply);
    if (out->status != LBGucMmioOK) return false;
    out->step = 1;
    out->status = lb_recovery_step(&_wake, &callbacks, ct, &context, LBGuCDisable, nullptr, LB_RECOVERY_FENCE + 1,
                                   LB_GUC_ACTION_SCHED_CONTEXT_MODE_DONE, LBGuCDisabledEventObserved,
                                   &out->disable, &out->schedulerStatus);
    if (out->status != LBGucMmioOK) return false;
    out->step = 2;
    out->status = lb_recovery_step(&_wake, &callbacks, ct, &context, LBGuCDeregister, nullptr, LB_RECOVERY_FENCE + 2,
                                   LB_GUC_ACTION_DEREGISTER_CONTEXT_DONE, LBGuCDeregisterEventObserved,
                                   &out->deregister, &out->schedulerStatus);
    if (out->status != LBGucMmioOK) return false;
    out->step = 3;
    q.context = context;
    return true;
}

// A fresh LRC at the same place (prologue only in the ring), registered and
// enabled under the same GuC ID with the next epoch; then the context
// workaround job runs again, as every new Linux context starts from the
// default LRC that carries it.
void LBForceWakeAdapter::rebuildQueue(uint8_t *buffer, const LBGucBuffers &r, uint32_t queue, LBQueueRecovery *out) {
    auto callbacks = io();
    Queue &q = _queues[queue];
    LBLrcLayout layout{};
    LBLrcImage image{};
    out->status = lb_lrc_layout(q.engineClass, LB_LRC_DEFAULT_RING_BYTES, 0, &layout, sizeof(layout));
    if (out->status != LBLrcOK) return;
    const uint32_t lrc = static_cast<uint32_t>(q.pphwsp - layout.pphwspOffset);
    const uint32_t lrcGgtt = static_cast<uint32_t>(q.pphwspGgtt - layout.pphwspOffset);
    uint32_t ring[LB_LRC_MAX_PROLOGUE + 1] = {}, dwords = 0, skeleton = 0;
    out->status = lb_lrc_build(&layout, lrcGgtt, r.tableDma[0], 1, 0, &image, sizeof(image));
    if (out->status != LBLrcOK) return;
    for (uint32_t i = 0; i < image.prologueDwords; ++i) ring[dwords++] = image.prologue[i];
    if (dwords & 1) ring[dwords++] = LB_MI_NOOP;
    out->status = lb_lrc_build(&layout, lrcGgtt, r.tableDma[0], 1, dwords * 4, &image, sizeof(image));
    auto *words = reinterpret_cast<uint32_t *>(buffer + lrc + layout.imageOffset);
    const uint32_t capacity = static_cast<uint32_t>(layout.imageBytes / 4);
    if (out->status == LBLrcOK) {
        for (uint64_t i = 0; i < layout.totalBytes; ++i) buffer[lrc + i] = 0;
        out->status = lb_lrc_skeleton(q.engineClass, q.mmioBase, words, capacity, &skeleton);
    }
    if (out->status == LBLrcOK) out->status = lb_lrc_apply(&image, words, capacity);
    if (out->status != LBLrcOK) return;
    auto *ringWords = reinterpret_cast<uint32_t *>(buffer + lrc + layout.ringOffset);
    for (uint32_t i = 0; i < dwords; ++i) ringWords[i] = ring[i];
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    out->step = 4;

    LBGuCSchedulerContext context{};
    out->schedulerStatus = lb_guc_scheduler_init(&context, 1, q.context.contextId, q.context.epoch + 1);
    if (out->schedulerStatus != LBGuCSchedulerOK) { out->status = LBGucMmioProtocol; return; }
    const LBGuCSchedulerRegistration registration{image.descriptor, q.engineClass, 1, {0, 0}};
    uint8_t *ct = buffer + r.ct;
    out->status = lb_recovery_step(&_wake, &callbacks, ct, &context, LBGuCRegister, &registration,
                                   LB_RECOVERY_FENCE + 3, 0, LBGuCRegisterCommitted,
                                   &out->registration, &out->schedulerStatus);
    if (out->status != LBGucMmioOK) return;
    out->step = 5;
    out->status = lb_recovery_step(&_wake, &callbacks, ct, &context, LBGuCEnable, nullptr, LB_RECOVERY_FENCE + 4,
                                   LB_GUC_ACTION_SCHED_CONTEXT_MODE_DONE, LBGuCEnabledEventObserved,
                                   &out->enable, &out->schedulerStatus);
    if (out->status != LBGucMmioOK) return;
    out->step = 6;
    q.context = context;
    q.tail = dwords * 4;
    q.seqno = LB_JOB_SEQNO;
    runWaJob(buffer, r, _ggttBase, &q.context, ringWords, words, q.pphwsp, LB_JOB_SEQNO,
             LB_RECOVERY_FENCE + 5, q.engineClass, q.mmioBase, &out->wa);
    if (out->wa.step < 3) { out->status = out->wa.status; return; }
    q.tail = words[LB_CTX_RING_TAIL];
    q.seqno = LB_JOB_SEQNO + 1;
    out->step = 7;
    q.ready = 1;
}

// LBSubmit: bind the client pages at LB_USER_VA, append one job to the render
// ring (wrapping at the ring size), move the image tail and send SCHED_CONTEXT,
// poll the PPHWSP seqno, then unbind and invalidate (xe_vm unbind). Repeated
// submissions are encoded against the scheduler context as committed at the
// end of the bring-up and never committed: the codec ledger keeps the
// register/enable history and cleanup credits, not every doorbell.
void LBForceWakeAdapter::submitUser(IOPCIDevice *pci, IOService *owner, uint32_t queue, uint8_t *buffer,
                                    const LBGucBuffers *regions, const LBDmaSegment *segments,
                                    uint32_t segmentCount, uint64_t bytes, LBUserSubmit *out) {
    if (!out) return;
    *out = {};
    out->status = LBGucMmioBadInput;
    if (queue >= LB_QUEUE_COUNT) return;
    Queue &q = _queues[queue];
    if (!pci || !owner || !buffer || !regions || !segments || !q.ready || !drained() ||
        !bytes || bytes > LB_VM_MAX_BUFFER || (bytes & (LB_GPU_PAGE - 1))) return;
    const LBGucBuffers &r = *regions;
    uint32_t pages = 0;
    for (uint32_t i = 0; i < segmentCount; ++i)
        for (uint64_t at = 0; at < segments[i].bytes; at += LB_GPU_PAGE) {
            if (pages == LB_PPGTT_MAX_BIND_PAGES ||
                lb_xe2_page_entry(LBPpgtt4K, segments[i].address + at, LB_PAT_INDEX_WB, 1,
                                  &_userLeaves[pages]) != LBVmOK) return;
            ++pages;
        }
    if (uint64_t(pages) * LB_GPU_PAGE != bytes) return;
    out->pages = pages;
    if (!open(pci, owner, LB_GGTT_GSM_BAR_OFFSET + LB_GGTT_GSM_BYTES)) { out->status = LBGucMmioIO; return; }
    auto callbacks = io();
    out->status = lb_forcewake_get(&_wake, &callbacks) == LBWakeOK ? LBGucMmioOK : LBGucMmioNotAwake;
    _gucWindow = out->status == LBGucMmioOK;
    auto *tables = reinterpret_cast<uint64_t *>(buffer + r.pdp);
    const uint64_t tableBytes = uint64_t(LB_FIRST_PPGTT_TABLES) * LB_GPU_PAGE;
    if (_gucWindow) {
        out->status = lb_ppgtt_bind(&_ppgtt, tables, tableBytes, LB_USER_VA, _userLeaves, pages);
        if (out->status == LBVmOK) out->step = 1;
    }
    auto *ring = reinterpret_cast<uint32_t *>(buffer + q.ring);
    auto *image = reinterpret_cast<uint32_t *>(buffer + q.image);
    uint32_t job[LB_RING_JOB_MAX_DWORDS] = {};
    if (out->step == 1) {
        out->seqno = q.seqno;
        const LBRingJob emit{q.engineClass, q.pphwspGgtt, LB_USER_VA, q.seqno, LB_RING_JOB_FLUSH_TLB,
                             _graphicsRevid, q.mmioBase};
        out->status = lb_ring_job_emit(&emit, job, LB_RING_JOB_MAX_DWORDS, &out->dwords);
    }
    LBGuCSchedulerPacket packet{};
    if (out->step == 1 && out->status == LBLrcOK) {
        // The ring is idle (each call waits for its job), so a wrap only needs
        // the dwords placed modulo the ring size.
        const uint32_t ringDwords = static_cast<uint32_t>(LB_LRC_DEFAULT_RING_BYTES / 4);
        const uint32_t at = q.tail / 4;
        for (uint32_t i = 0; i < out->dwords; ++i) ring[(at + i) % ringDwords] = job[i];
        out->ringTail = ((at + out->dwords) % ringDwords) * 4;
        out->status = lb_guc_scheduler_encode(&q.context, 1, q.context.epoch, LBGuCSubmit, nullptr,
                                              LB_USER_FENCE_BASE | (q.seqno & 0xff), &packet);
    }
    if (out->step == 1 && out->status == LBGuCSchedulerOK) {
        q.ready = 0;  // set again only once this job completed
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        image[LB_CTX_RING_TAIL] = out->ringTail;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        LBCtMessage reply{};
        out->status = lb_guc_ct_post(&_wake, &callbacks, buffer + r.ct, LB_CT_BYTES, &packet.message, 0,
                                     LB_GUC_CT_REPLY_US, &out->submit, sizeof(out->submit), &reply);
        if (out->status == LBGucMmioOK) out->step = 2;
    }
    if (out->step == 2) {
        const auto *seqno = reinterpret_cast<const uint32_t *>(buffer + q.pphwsp + LB_LRC_SEQNO_OFFSET);
        const uint64_t begin = clockThunk(this);
        for (;;) {
            out->observedSeqno = __atomic_load_n(seqno, __ATOMIC_ACQUIRE);
            out->elapsedUs = static_cast<uint32_t>(clockThunk(this) - begin);
            if (out->observedSeqno == out->seqno) break;
            if (out->elapsedUs >= LB_USER_SUBMIT_TIMEOUT_US) { out->status = LBGucMmioTimeout; break; }
            if (!sleepThunk(this, 10)) { out->status = LBGucMmioIO; break; }
        }
        out->startSeqno = __atomic_load_n(reinterpret_cast<const uint32_t *>(
            buffer + q.pphwsp + LB_LRC_START_SEQNO_OFFSET), __ATOMIC_ACQUIRE);
        if (out->observedSeqno == out->seqno) {
            out->step = 3;
            q.tail = out->ringTail;
            ++q.seqno;
            q.ready = 1;
        }
    }
    // A job posted but not seen complete: stop its context before the pages
    // go, as the Linux TDR disables scheduling before it signals anything.
    bool stopped = false;
    if (out->step == 2 || (out->step == 1 && !q.ready)) {
        snapshotEngine(q.mmioBase, &out->hang);
        stopped = stopQueue(buffer, r, queue, &out->recovery);
    }
    // Unbind whatever was bound; a stale translation would let the GPU reach
    // pages the client may free, so a failed invalidation pins them.
    if (out->step >= 1) {
        const uint32_t ran = out->step;
        uint32_t result = lb_ppgtt_unbind(&_ppgtt, tables, tableBytes, LB_USER_VA, pages);
        LBCtMessage message{}, reply{};
        out->tlbSeqno = _tlbSeqno++;
        if (result == LBVmOK) result = lb_guc_tlb_inval_full(out->tlbSeqno, &message);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (result == LBGucMmioOK)
            result = lb_guc_ct_post(&_wake, &callbacks, buffer + r.ct, LB_CT_BYTES, &message,
                                    LB_GUC_ACTION_TLB_INVALIDATION_DONE, LB_GUC_CT_REPLY_US,
                                    &out->tlb, sizeof(out->tlb), &reply);
        if (result == LBGucMmioOK && (reply.count < 2 || reply.data[1] != out->tlbSeqno))
            result = LBGucMmioUnexpectedData;
        if (result != LBGucMmioOK) { out->pinned = 1; q.ready = 0; }
        if (ran == 3) { out->status = result; if (result == LBGucMmioOK) out->step = 4; }
    }
    if (stopped && !out->pinned) rebuildQueue(buffer, r, queue, &out->recovery);
    _gucWindow = false;
    if (_wake.owned) {
        out->releaseStatus = lb_forcewake_put(&_wake, &callbacks);
        if (out->releaseStatus != LBWakeOK) q.ready = 0;
    }
    closeMapping(); update();
}
