// SPDX-License-Identifier: GPL-3.0-only
// Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
#include "LunarBridgeDriver.h"
#include "../gpu-prototype/lb_arc_interface.h"
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/c++/OSBoolean.h>
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <IOKit/IOLib.h>

// Fixed GGTT home of the GuC image: above every WOPCM size, below GUC_GGTT_TOP
// with room for LB_VM_MAX_BUFFER. lb_ggtt_execute refuses it if occupied.
static constexpr uint64_t LBGucImageGgtt = 0xFE000000;
static constexpr uint32_t LBGucOwner = 0x47755243; // 'GuRC'
static const char LBGucFirmwareName[] = "lnl_guc_70.bin";

#if !defined(__x86_64__)
#error The current Lunar Lake diagnostic backend requires x86_64.
#endif

OSDefineMetaClassAndStructors(LunarBridgePCI, IOService)
OSDefineMetaClassAndStructors(LunarBridgeUserClient, IOUserClient)

bool LunarBridgePCI::init(OSDictionary *dictionary) {
    if (!IOService::init(dictionary)) return false;
    _lock = IOLockAlloc();
    if (!_lock) return false;
    _hardwareLock = IOLockAlloc();
    if (!_hardwareLock) return false;
    _forcewake.initialize();
    lb_trace_init(&_trace);
    _snapshot.abi = LB_ABI_VERSION;
    _snapshot.structBytes = sizeof(_snapshot);
    _snapshot.capabilities = LBPciSnapshot | LBTraceAvailable | LBCpuSharedBuffer;
    return true;
}

void LunarBridgePCI::trace(uint32_t event, IOReturn status, uint32_t context,
                           uint64_t arg0, uint64_t arg1) {
    if (!_lock) return;
    uint64_t ticks = 0;
    clock_get_uptime(&ticks);
    IOLockLock(_lock);
    const uint64_t sequence = lb_trace_push(&_trace, ticks, event, static_cast<uint32_t>(status), context, arg0, arg1);
    const bool print = (_verbose || status != kIOReturnSuccess || event == LBStart ||
                        event == LBReady || event == LBStop) && _printed < 256;
    if (print) ++_printed;
    IOLockUnlock(_lock);
    if (print)
        IOLog("[LunarBridge] seq=%llu event=%u status=0x%08x context=%u a0=%llu a1=%llu\n",
              static_cast<unsigned long long>(sequence), event, static_cast<uint32_t>(status), context,
              static_cast<unsigned long long>(arg0), static_cast<unsigned long long>(arg1));
}

void LunarBridgePCI::publishSnapshot() {
    setProperty("LBDriverVersion", "0.2.0d1");
    setProperty("LBDriverABI", LB_ABI_VERSION, 32);
    setProperty("LBPCIIdentifier", (_snapshot.device << 16) | _snapshot.vendor, 32);
    setProperty("LBSubsystemIdentifier", (_snapshot.subdevice << 16) | _snapshot.subvendor, 32);
    setProperty("LBRevision", _snapshot.revision, 32);
    setProperty("LBBarBytes", _snapshot.barBytes, 64);
    setProperty("LBMMIOPolicy", _snapshot.policy, 32);
    setProperty("LBGmdSamplesValid", _snapshot.capabilities & LBGmdSample ? true : false);
    setProperty("LBActualMMIOPerformed", _snapshot.flags & 16 ? true : false);
    setProperty("LBGraphicsIP", _snapshot.graphics.version_x100, 32);
    setProperty("LBMediaIP", _snapshot.media.version_x100, 32);
    setProperty("LBTraceCapacity", LB_TRACE_CAPACITY, 32);
    setProperty("LBCpuBufferMaxBytes", LB_BUFFER_MAX_BYTES, 64);
    setProperty("LBEnableDMAPreparation", _dmaProbe);
    setProperty("LBAllowUnmappedDMA", _unmappedDma);
    setProperty("LBDMAMappingVerifiedOnTarget", false);
    setProperty("LBDMATeardownQuarantined", false);
    setProperty("LBDMAQuarantineSlots", static_cast<uint64_t>(0), 32);
    setProperty("LBDMAResourcesDrained", false);
    setProperty("LBGPUExecutionSupported", false);
    setProperty("LBMetalSupported", false);
    setProperty("LBStage", "native-diagnostic-source; hardware validation pending");
    const auto &wake = _forcewake.info();
    setProperty("LBEnableForceWakeProbe", wake.enabled != 0);
    setProperty("LBForceWakeCompleted", wake.completed != 0);
    setProperty("LBForceWakeStatus", wake.primaryStatus, 32);
    setProperty("LBForceWakeCleanupStatus", wake.cleanupStatus, 32);
    setProperty("LBForceWakeResourcesRetained", wake.resourcesRetained != 0);
    setProperty("LBLunarLakeReadFlushWrites", wake.flushWrites, 32);
    const auto &pat = _forcewake.patRun();
    setProperty("LBPATStatus", _forcewake.patStatus(), 32);
    if (_forcewake.topologyStatus() == 0) {
        LBGtTopology topology = _forcewake.topology();
        setProperty("LBGTTopology", &topology, sizeof(topology));
        setProperty("LBGTEUCount", topology.totalEus, 32);
        setProperty("LBGTComputeEngines", topology.ccsMask, 32);
        setProperty("LBGTL3Banks", topology.l3Banks, 32);
    }
    setProperty("LBPATProgrammedAndVerified", _forcewake.patStatus() == LBPatOK);
    setProperty("LBPATSemaphoreAcquires", pat.semaphores, 32);
    setProperty("LBPATFirstMismatch", pat.firstMismatch, 32);
}

bool LunarBridgePCI::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    auto pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) { trace(LBStart, kIOReturnBadArgument); return false; }
    auto verbose = OSDynamicCast(OSBoolean, getProperty("LBDebugLogging"));
    _verbose = verbose && verbose->isTrue();
    auto dma = OSDynamicCast(OSBoolean, getProperty("LBEnableDMAPreparation"));
    _dmaProbe = dma && dma->isTrue();
    auto unmapped = OSDynamicCast(OSBoolean, getProperty("LBAllowUnmappedDMA"));
    _unmappedDma = _dmaProbe && unmapped && unmapped->isTrue();
    trace(LBStart);
    _snapshot.vendor = pci->configRead16(kIOPCIConfigVendorID);
    _snapshot.device = pci->configRead16(kIOPCIConfigDeviceID);
    _snapshot.subvendor = pci->configRead16(kIOPCIConfigSubSystemVendorID);
    _snapshot.subdevice = pci->configRead16(kIOPCIConfigSubSystemID);
    const uint32_t classRevision = pci->configRead32(kIOPCIConfigRevisionID);
    _snapshot.revision = classRevision & 0xff;
    _snapshot.classCode = classRevision >> 8;
    if (_snapshot.vendor != 0x8086 || _snapshot.device != 0x64a0 ||
        _snapshot.subvendor != 0x144d || _snapshot.subdevice != 0xc1dd) {
        trace(LBPciIdentified, kIOReturnUnsupported);
        return false;
    }
    trace(LBPciIdentified, kIOReturnSuccess, 0, _snapshot.device, _snapshot.revision);
    auto memory = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    _snapshot.barBytes = memory ? memory->getLength() : 0;
    _snapshot.pciCommand = pci->configRead16(kIOPCIConfigCommand);
    uint8_t pmOffset = 0;
    const bool pmPresent = pci->findPCICapability(kIOPCIPowerManagementCapability, &pmOffset) &&
                           pmOffset >= 0x40 && pmOffset <= 0xf8;
    _snapshot.pmcsr = pmPresent ? pci->configRead16(static_cast<uint8_t>(pmOffset + 4)) : 0xffff;
    auto optIn = OSDynamicCast(OSBoolean, getProperty("LBEnableMMIORead"));
    auto wakeOptIn = OSDynamicCast(OSBoolean, getProperty("LBEnableForceWakeProbe"));
    const bool wakeEnabled = wakeOptIn && wakeOptIn->isTrue();
    // PAT programming is a separate opt-in and only runs inside a held wake.
    auto patOptIn = OSDynamicCast(OSBoolean, getProperty("LBEnablePATProgramming"));
    const bool patEnabled = wakeEnabled && patOptIn && patOptIn->isTrue();
    auto gucOptIn = OSDynamicCast(OSBoolean, getProperty("LBEnableGuCLoad"));
    const bool gucEnabled = patEnabled && gucOptIn && gucOptIn->isTrue();
    _gucEnabled = gucEnabled;
    const bool enabled = (optIn && optIn->isTrue()) || wakeEnabled;
    _snapshot.flags = (pmPresent ? 1u : 0u) | (enabled ? 2u : 0u) |
                      (_dmaProbe ? 32u : 0u) | (wakeEnabled ? 64u : 0u);
    LBMMIOInput input{_snapshot.vendor, _snapshot.device, _snapshot.subvendor, _snapshot.subdevice,
                      _snapshot.classCode, _snapshot.pciCommand, _snapshot.pmcsr,
                      pci->getPowerState(), enabled ? 1u : 0u, pmPresent ? 1u : 0u};
    uint32_t gfxOffset = 0, mediaOffset = 0;
    _snapshot.policy = lb_mmio_preflight(&input, _snapshot.barBytes, &gfxOffset, &mediaOffset);
    IOLockLock(_hardwareLock);
    _forcewake.sample(pci, this, wakeEnabled, &_snapshot, patEnabled);
    if (!_forcewake.drained()) {
        // Exactly one service reference owns a possibly active request, BAR
        // mapping and provider-open token. A failed put must not unload them.
        retain();
        _forcewakeRetained = true;
    }
    const auto wake = _forcewake.info();
    IOLockUnlock(_hardwareLock);
    if (_snapshot.flags & 16) {
        trace(LBGmdRead, kIOReturnSuccess, 0, _snapshot.gmdRawGraphics, _snapshot.gmdRawMedia);
        if (!(_snapshot.capabilities & LBGmdSample)) trace(LBGmdInvalid, kIOReturnNotReady);
    } else {
        trace(LBReadBlocked, enabled ? kIOReturnNotReady : kIOReturnSuccess, 0, _snapshot.policy);
        if (enabled && _snapshot.policy == LBBarTooSmall) trace(LBMapFailed, kIOReturnNotReady);
        if (wake.primaryStatus == LBWakeInvalidMMIO) trace(LBGmdInvalid, kIOReturnNotReady);
    }
    if (wake.enabled && (wake.attempted || wake.primaryStatus != LBWakeIdle))
        trace(wake.completed ? LBForceWakeFinished : LBForceWakeFailed,
              wake.completed ? kIOReturnSuccess : kIOReturnNotReady, 0, wake.primaryStatus, wake.cleanupStatus);
    publishSnapshot();
    IOLockLock(_lock);
    _stopping = false;
    IOLockUnlock(_lock);
    trace(LBReady);
    registerService();
    if (gucEnabled) {
        // The image is read from Contents/Resources by the kext daemon; the
        // callback holds this reference until it has run or is cancelled.
        retain();
        OSKextRequestTag tag = kOSKextRequestTagInvalid;
        const OSReturn requested = OSKextRequestResource("de.nordapps.LunarBridge",
                                                         LBGucFirmwareName, gucResourceArrived, this, &tag);
        if (requested == kOSReturnSuccess) {
            IOLockLock(_lock);
            _gucRequest = tag;
            IOLockUnlock(_lock);
        } else {
            _bringup.stage = LBBringupOpen;
            _bringup.status = static_cast<uint32_t>(requested);
            publishBringup();
            release();
        }
    }
    return true;
}

void LunarBridgePCI::gucResourceArrived(OSKextRequestTag, OSReturn result, const void *data,
                                        uint32_t bytes, void *context) {
    auto self = static_cast<LunarBridgePCI *>(context);
    IOLockLock(self->_lock);
    self->_gucRequest = kOSKextRequestTagInvalid;
    const bool stopping = self->_stopping;
    IOLockUnlock(self->_lock);
    if (!stopping) {
        if (result == kOSReturnSuccess && data && bytes) {
            self->loadGucFirmware(data, bytes);
        } else {
            self->_bringup.stage = LBBringupOpen;
            self->_bringup.status = static_cast<uint32_t>(result);
        }
        self->publishBringup();
    }
    self->release();
}

void LunarBridgePCI::freeGucResources() {
    if (_gucQuarantined) return;
    if (_gucDma && _gucDma->reset() != kIOReturnSuccess) { _gucQuarantined = true; return; }
    if (_gucDma) { delete _gucDma; _gucDma = nullptr; }
    if (_gucImage) { _gucImage->release(); _gucImage = nullptr; }
    if (_gucBinding) { IOFree(_gucBinding, sizeof(LBGgttBinding)); _gucBinding = nullptr; }
    if (_gucPlan) { IOFree(_gucPlan, sizeof(LBGucLoadPlan)); _gucPlan = nullptr; }
}

void LunarBridgePCI::bringUpGuc(const void *firmware, uint32_t bytes) {
    _bringup = {};
    _bringup.stage = LBBringupOpen;
    _bringup.ccsInstance = LB_CCS_NONE;
    auto pci = OSDynamicCast(IOPCIDevice, getProvider());
    // One buffer: the image, the minimal ADS sized by the CSS private data, the
    // zeroed GuC log, hwconfig table and CT buffer, each page-aligned.
    LBGuCFirmwareLayout css{};
    LBGucAdsLayout ads{};
    // The region also holds the reload's engine-aware ADS with all four CCS.
    uint32_t masks[LBGucClassCount];
    LBGucAdsFullLayout full{};
    if (lb_guc_parse_css(static_cast<const uint8_t *>(firmware), bytes, &css) != LBFirmwareOK ||
        lb_guc_ads_layout(css.privateDataBytes, &ads) != LBGucAdsOK ||
        lb_guc_ads_xe2_masks(LB_GUC_XE2_COMPUTE_MAX, masks) != LBGucAdsOK ||
        lb_guc_ads_full_layout(masks, ads.privateBytes, &full) != LBGucAdsOK) {
        _bringup.stage = LBBringupLoadPlan; _bringup.status = kIOReturnBadArgument; return;
    }
    const uint64_t adsOffset = (uint64_t(bytes) + LB_GPU_PAGE - 1) & ~(LB_GPU_PAGE - 1);
    const uint32_t adsBytes = full.totalBytes > ads.totalBytes ? full.totalBytes : ads.totalBytes;
    const uint64_t logOffset = (adsOffset + adsBytes + LB_GPU_PAGE - 1) & ~(LB_GPU_PAGE - 1);
    LBLrcLayout lrc{}, ccs{};
    if (lb_lrc_layout(LBLrcRenderClass, LB_LRC_DEFAULT_RING_BYTES, 0, &lrc, sizeof(lrc)) != LBLrcOK ||
        lb_lrc_layout(LBLrcComputeClass, LB_LRC_DEFAULT_RING_BYTES, 0, &ccs, sizeof(ccs)) != LBLrcOK) {
        _bringup.stage = LBBringupLoadPlan; _bringup.status = kIOReturnBadArgument; return;
    }
    // Then one render LRC, the RCS0 status page, the PPGTT tables, the target
    // the page the PPGTT address is moved to, the batch page, then one compute
    // LRC and the CCS status page.
    const uint64_t lrcOffset = logOffset + LB_GUC_LOG_BYTES + LB_GUC_HWCONFIG_BYTES + LB_CT_BYTES;
    const uint64_t rounded = lrcOffset + lrc.totalBytes + (4 + LB_FIRST_PPGTT_TABLES) * LB_GPU_PAGE +
                            ccs.totalBytes + LB_GPU_PAGE;
    if (!pci || _gucImage || rounded > LB_VM_MAX_BUFFER) { _bringup.status = kIOReturnBadArgument; return; }
    _gucRegions.ads = static_cast<uint32_t>(adsOffset);
    _gucRegions.log = static_cast<uint32_t>(logOffset);
    _gucRegions.hwconfig = _gucRegions.log + LB_GUC_LOG_BYTES;
    _gucRegions.ct = _gucRegions.hwconfig + LB_GUC_HWCONFIG_BYTES;
    _gucRegions.lrc = static_cast<uint32_t>(lrcOffset);
    _gucRegions.hwsp = static_cast<uint32_t>(lrcOffset + lrc.totalBytes);
    _gucRegions.pdp = _gucRegions.hwsp + LB_GPU_PAGE;
    _gucRegions.target = _gucRegions.pdp + LB_FIRST_PPGTT_TABLES * LB_GPU_PAGE;
    _gucRegions.remap = _gucRegions.target + LB_GPU_PAGE;
    _gucRegions.batch = _gucRegions.remap + LB_GPU_PAGE;
    _gucRegions.ccsLrc = _gucRegions.batch + LB_GPU_PAGE;
    _gucRegions.ccsHwsp = static_cast<uint32_t>(_gucRegions.ccsLrc + ccs.totalBytes);
    _gucRegions.end = static_cast<uint32_t>(rounded);
    _gucImage = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut, rounded, LB_GPU_PAGE);
    _gucBinding = static_cast<LBGgttBinding *>(IOMalloc(sizeof(LBGgttBinding)));
    _gucPlan = static_cast<LBGucLoadPlan *>(IOMalloc(sizeof(LBGucLoadPlan)));
    _gucDma = new LBDMAContext();
    if (!_gucImage || !_gucBinding || !_gucPlan || !_gucDma) {
        _bringup.status = kIOReturnNoMemory; freeGucResources(); return;
    }
    bzero(_gucBinding, sizeof(LBGgttBinding));
    bzero(_gucPlan, sizeof(LBGucLoadPlan));
    auto image = static_cast<uint8_t *>(_gucImage->getBytesNoCopy());
    bzero(image, rounded);
    memcpy(image, firmware, bytes);
    IOReturn status = _gucDma->prepare(pci, _gucImage, LBGucOwner, rounded, _unmappedDma);
    if (status != kIOReturnSuccess) { _bringup.status = status; freeGucResources(); return; }
    _bringup.status = lb_ggtt_bind_prepare(_gucBinding, LBGucOwner, _gucDma->segmentData(),
                                           _gucDma->segments(), LBGucImageGgtt, _snapshot.barBytes);
    if (_bringup.status != LBVmOK) { freeGucResources(); return; }
    // DMA addresses of the PPGTT tables, target, remap and batch page.
    for (uint32_t page = 0; page < LB_FIRST_PPGTT_TABLES + 3; ++page) {
        const uint64_t offset = page < LB_FIRST_PPGTT_TABLES ? _gucRegions.pdp + page * LB_GPU_PAGE
                              : page == LB_FIRST_PPGTT_TABLES ? _gucRegions.target
                              : page == LB_FIRST_PPGTT_TABLES + 1 ? _gucRegions.remap : _gucRegions.batch;
        uint64_t dma = 0, at = 0;
        for (uint32_t i = 0; i < _gucDma->segments(); at += _gucDma->segmentData()[i].bytes, ++i) {
            const LBDmaSegment &seg = _gucDma->segmentData()[i];
            if (offset >= at && offset + LB_GPU_PAGE <= at + seg.bytes) dma = seg.address + (offset - at);
        }
        if (!dma) { _bringup.status = kIOReturnDMAError; freeGucResources(); return; }
        if (page < LB_FIRST_PPGTT_TABLES) _gucRegions.tableDma[page] = dma;
        else if (page == LB_FIRST_PPGTT_TABLES) _gucRegions.targetDma = dma;
        else if (page == LB_FIRST_PPGTT_TABLES + 1) _gucRegions.remapDma = dma;
        else _gucRegions.batchDma = dma;
    }
    IOLockLock(_hardwareLock);
    if (_forcewake.drained())
        _forcewake.bringUpGuc(pci, this, _gucBinding, image, bytes, &_gucRegions, &ads, _gucPlan, &_bringup);
    else
        _bringup.status = kIOReturnBusy;
    IOLockUnlock(_hardwareLock);
    // Any written PTE may still be cached or used by the GuC: keep everything.
    if (_bringup.ggtt.ptesWritten) _gucQuarantined = true;
    else freeGucResources();
    IOLog("[LunarBridge] GuC bring-up stage=%u status=0x%08x guc=0x%08x ptes=%u ct=%u/0x%08x reload=0x%08x\n",
          _bringup.stage, _bringup.status, _bringup.load.status.state, _bringup.ggtt.ptesWritten,
          _bringup.ct.step, _bringup.ct.replyHeader, _bringup.reload.status.state);
}

IOReturn LunarBridgePCI::loadGucFirmware(const void *image, uint64_t bytes) {
    if (!image || !bytes || bytes > LB_VM_MAX_BUFFER) return kIOReturnBadArgument;
    IOLockLock(_lock);
    // One bring-up per service: a second would need a GuC reset first.
    const bool admitted = _gucEnabled && !_stopping && !_gucBusy && !_gucImage && !_gucQuarantined;
    if (admitted) _gucBusy = true;
    IOLockUnlock(_lock);
    if (!admitted) return _gucEnabled ? kIOReturnExclusiveAccess : kIOReturnUnsupported;
    bringUpGuc(image, static_cast<uint32_t>(bytes));
    publishBringup();
    IOLockLock(_lock);
    _gucBusy = false;
    IOLockUnlock(_lock);
    return _bringup.stage == LBBringupDone ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn LunarBridgePCI::submitUserBatch(uint32_t queue, LBDMAContext *dma, const void *cpu, uint64_t bytes,
                                        bool *pinned) {
    if (!dma || !cpu || !pinned || queue >= LB_QUEUE_COUNT) return kIOReturnBadArgument;
    IOLockLock(_lock);
    const bool ready = _gucEnabled && !_stopping && !_gucBusy && _gucImage &&
                       _bringup.stage == LBBringupDone && _bringup.jobStep == 4 &&
                       (queue == LB_QUEUE_RENDER || _bringup.ccsStep == 6);
    if (ready) _gucBusy = true;
    IOLockUnlock(_lock);
    if (!ready) return _gucEnabled ? kIOReturnNotReady : kIOReturnUnsupported;
    // The batch must end somewhere inside the buffer; the GPU reads it through
    // the PPGTT, so the client may still change it until the job runs.
    bool ends = false;
    const auto *words = static_cast<const uint32_t *>(cpu);
    for (uint64_t i = 0; !ends && i < bytes / 4; ++i) ends = words[i] == LB_MI_BATCH_BUFFER_END;
    IOReturn status = kIOReturnBadArgument;
    if (ends && dma->ready() && dma->bytes() == bytes) {
        auto pci = OSDynamicCast(IOPCIDevice, getProvider());
        IOLockLock(_hardwareLock);
        if (pci && _forcewake.drained() && _forcewake.queueReady(queue))
            _forcewake.submitUser(pci, this, queue, static_cast<uint8_t *>(_gucImage->getBytesNoCopy()), &_gucRegions,
                                  dma->segmentData(), dma->segments(), bytes, &_userSubmit);
        else
            _userSubmit = {};
        IOLockUnlock(_hardwareLock);
        ++_userSubmits;
        *pinned = _userSubmit.pinned != 0;
        status = _userSubmit.step == 4 ? kIOReturnSuccess
               : _userSubmit.status == LBGucMmioTimeout ? kIOReturnTimeout
               : _userSubmit.step ? kIOReturnIOError : kIOReturnNotReady;
        setProperty("LBUserSubmitCount", _userSubmits, 32);
        setProperty("LBUserSubmitQueue", queue, 32);
        setProperty("LBUserSubmitStep", _userSubmit.step, 32);
        setProperty("LBUserSubmitStatus", _userSubmit.status, 32);
        setProperty("LBUserSubmitPages", _userSubmit.pages, 32);
        setProperty("LBUserSubmitSeqno", _userSubmit.seqno, 32);
        setProperty("LBUserSubmitObservedSeqno", _userSubmit.observedSeqno, 32);
        setProperty("LBUserSubmitStartSeqno", _userSubmit.startSeqno, 32);
        setProperty("LBUserSubmitElapsedUs", _userSubmit.elapsedUs, 32);
        setProperty("LBUserSubmitRingTail", _userSubmit.ringTail, 32);
        setProperty("LBUserSubmitTLBSeqno", _userSubmit.tlbSeqno, 32);
        setProperty("LBUserSubmitPinned", _userSubmit.pinned != 0);
        setProperty("LBUserSubmitExchange", &_userSubmit.submit, sizeof(_userSubmit.submit));
        setProperty("LBUserSubmitTLBExchange", &_userSubmit.tlb, sizeof(_userSubmit.tlb));
        setProperty("LBUserSubmitCompleted", status == kIOReturnSuccess);
        LBQueueRecovery &recovery = _userSubmit.recovery;
        if (recovery.step) ++_queueRecoveries;
        setProperty("LBQueueRecoveryCount", _queueRecoveries, 32);
        setProperty("LBUserSubmitRecoveryStep", recovery.step, 32);
        setProperty("LBUserSubmitRecoveryStatus", recovery.status, 32);
        setProperty("LBUserSubmitRecoveryScheduler", recovery.schedulerStatus, 32);
        setProperty("LBUserSubmitRecoveryExchanges", &recovery.policy, 5 * sizeof(recovery.policy));
        setProperty("LBQueueRecovered", recovery.step == 7);
        setProperty("LBUserSubmitHangState", &_userSubmit.hang, sizeof(_userSubmit.hang));
    }
    IOLockLock(_lock);
    _gucBusy = false;
    IOLockUnlock(_lock);
    return status;
}

void LunarBridgePCI::publishBringup() {
    setProperty("LBGuCBringupStage", _bringup.stage, 32);
    setProperty("LBGuCBringupStatus", _bringup.status, 32);
    // Running after the first load, and again from the reload on; not between.
    const uint32_t st = _bringup.stage;
    // Stage 19 (engine) runs between reset and reload; 20+ follow the reload.
    const bool reloaded = st == LBBringupDone || st == LBBringupReloadCt ||
                          st == LBBringupReloadRoundtrip || st >= LBBringupContext;
    setProperty("LBGuCLoaded", reloaded || (st >= LBBringupCt && st <= LBBringupCtRoundtrip));
    setProperty("LBGuCState", _bringup.load.status.state, 32);
    setProperty("LBGuCBootrom", _bringup.load.status.bootrom, 32);
    setProperty("LBGuCUkernel", _bringup.load.status.ukernel, 32);
    setProperty("LBGuCAuth", _bringup.load.status.auth, 32);
    setProperty("LBGuCFailedStep", _bringup.load.failedStep, 32);
    setProperty("LBGuCWopcmSize", _bringup.wopcmSize, 32);
    setProperty("LBGGTTPtesWritten", _bringup.ggtt.ptesWritten, 32);
    setProperty("LBGGTTOccupiedPTE", _bringup.ggtt.occupiedPte, 64);
    setProperty("LBGuCADSAddress", _bringup.adsGgtt, 32);
    setProperty("LBGuCDoorbellsPopulated", _bringup.doorbellsPopulated, 32);
    setProperty("LBGuCResourcesQuarantined", _gucQuarantined);
    setProperty("LBGuCLogAddress", _bringup.logGgtt, 32);
    setProperty("LBGuCCTAddress", _bringup.ctGgtt, 32);
    setProperty("LBGuCCTEnabled", st == LBBringupDone || st == LBBringupCtRoundtrip ||
                                  st == LBBringupReloadRoundtrip || st >= LBBringupContext);
    setProperty("LBGuCCTStep", _bringup.ct.step, 32);
    setProperty("LBGuCCTReply", _bringup.ct.replyHeader, 32);
    setProperty("LBGuCCTError", _bringup.ct.error, 32);
    setProperty("LBGuCCTHint", _bringup.ct.hint, 32);
    setProperty("LBGuCScratch15", _bringup.ct.scratch15, 32);
    // Crash, debug and capture state headers as the GuC left them; only the
    // quarantined buffer can still hold them.
    if (_gucQuarantined && _gucImage && _gucRegions.end) {
        auto bytes = static_cast<uint8_t *>(_gucImage->getBytesNoCopy());
        setProperty("LBGuCLogState", bytes + _gucRegions.log, LB_GUC_LOG_STATE_BYTES);
        // The hwconfig KLV table as the GuC copied it.
        if (_bringup.hwconfig.result == LBGucMmioOK && _bringup.hwconfigBytes <= LB_GUC_HWCONFIG_BYTES)
            setProperty("LBGuCHwconfig", bytes + _gucRegions.hwconfig, _bringup.hwconfigBytes);
    }
    setProperty("LBGuCHwconfigBytes", _bringup.hwconfigBytes, 32);
    setProperty("LBGuCCTRoundtrip", _bringup.exchange.result == LBGucMmioOK && (st == LBBringupDone || st >= LBBringupReset));
    // Reset, engine-aware ADS and the reload with its own CT round trip.
    setProperty("LBGuCResetGDRST", _bringup.gdrst, 32);
    setProperty("LBGuCResetStatus", _bringup.resetGucStatus, 32);
    setProperty("LBGuCCCSMask", _bringup.ccsMask, 32);
    setProperty("LBGuCFullADS", &_bringup.fullAds, sizeof(_bringup.fullAds));
    setProperty("LBGuCReloadState", _bringup.reload.status.state, 32);
    setProperty("LBGuCReloadFailedStep", _bringup.reload.failedStep, 32);
    setProperty("LBGuCReloadCTStep", _bringup.reloadCt.step, 32);
    setProperty("LBGuCReloadCTReply", _bringup.reloadCt.replyHeader, 32);
    setProperty("LBGuCReloadExchange", &_bringup.reloadExchange, sizeof(_bringup.reloadExchange));
    setProperty("LBGuCReloaded", reloaded);
    // First submission: one MI_STORE_DATA_IMM through a GuC-scheduled context.
    setProperty("LBMOCSStatus", _bringup.mocs.result, 32);
    setProperty("LBMOCSProgrammedAndVerified", _bringup.mocs.abi && _bringup.mocs.result == LBPatOK);
    setProperty("LBEngineMIMode", _bringup.engineMiMode, 32);
    setProperty("LBFirstContextDescriptor", _bringup.descriptor, 64);
    setProperty("LBFirstSchedulerStatus", _bringup.schedulerStatus, 32);
    setProperty("LBFirstRegisterExchange", &_bringup.registerExchange, sizeof(_bringup.registerExchange));
    setProperty("LBFirstEnableExchange", &_bringup.enableExchange, sizeof(_bringup.enableExchange));
    setProperty("LBFirstEnableEvent", &_bringup.enableEvent, sizeof(_bringup.enableEvent));
    setProperty("LBFirstSubmitExchange", &_bringup.submitExchange, sizeof(_bringup.submitExchange));
    setProperty("LBFirstTargetValue", _bringup.targetValue, 32);
    setProperty("LBFirstSubmitElapsedUs", _bringup.submitElapsedUs, 32);
    setProperty("LBFirstCopiedWords", _bringup.copied, sizeof(_bringup.copied));
    setProperty("LBGPUCommandExecuted", st == LBBringupDone && _bringup.targetValue == LB_FIRST_SUBMIT_VALUE);
    setProperty("LBPPGTTStatus", _bringup.ppgttStatus, 32);
    setProperty("LBPPGTTTables", _bringup.ppgttTables, 32);
    setProperty("LBPPGTTRootEntry", _bringup.ppgttRootEntry, 64);
    setProperty("LBPPGTTValue", _bringup.ppgttValue, 32);
    setProperty("LBPPGTTResult", _bringup.ppgttResult, 32);
    setProperty("LBPPGTTWriteObserved", st == LBBringupDone && _bringup.ppgttResult == LBGucMmioOK &&
                                        _bringup.ppgttValue == LB_FIRST_PPGTT_VALUE);
    setProperty("LBRemapStep", _bringup.remapStep, 32);
    setProperty("LBRemapStatus", _bringup.remapStatus, 32);
    setProperty("LBRemapValue", _bringup.remapValue, 32);
    setProperty("LBRemapStaleValue", _bringup.staleValue, 32);
    setProperty("LBRemapMarker", _bringup.remapMarker, 32);
    setProperty("LBRemapElapsedUs", _bringup.remapElapsedUs, 32);
    setProperty("LBTLBInvalSeqno", _bringup.tlbSeqno, 32);
    setProperty("LBTLBInvalExchange", &_bringup.tlbExchange, sizeof(_bringup.tlbExchange));
    setProperty("LBResubmitExchange", &_bringup.resubmitExchange, sizeof(_bringup.resubmitExchange));
    setProperty("LBTLBInvalidationVerified", st == LBBringupDone && _bringup.remapStep == 5);
    setProperty("LBGraphicsRevid", _bringup.graphicsRevid, 32);
    setProperty("LBJobStep", _bringup.jobStep, 32);
    setProperty("LBJobStatus", _bringup.jobStatus, 32);
    setProperty("LBJobSeqno", _bringup.jobSeqno, 32);
    setProperty("LBJobStartSeqno", _bringup.jobStartSeqno, 32);
    setProperty("LBJobValue", _bringup.jobValue, 32);
    setProperty("LBJobDwords", _bringup.jobDwords, 32);
    setProperty("LBJobElapsedUs", _bringup.jobElapsedUs, 32);
    setProperty("LBJobExchange", &_bringup.jobExchange, sizeof(_bringup.jobExchange));
    setProperty("LBBatchJobCompleted", st == LBBringupDone && _bringup.jobStep == 4);
    setProperty("LBCCSInstance", _bringup.ccsInstance, 32);
    setProperty("LBCCSMIMode", _bringup.ccsMiMode, 32);
    setProperty("LBCCSStep", _bringup.ccsStep, 32);
    setProperty("LBCCSStatus", _bringup.ccsStatus, 32);
    setProperty("LBCCSSeqno", _bringup.ccsSeqno, 32);
    setProperty("LBCCSValue", _bringup.ccsValue, 32);
    setProperty("LBCCSElapsedUs", _bringup.ccsElapsedUs, 32);
    setProperty("LBCCSContextDescriptor", _bringup.ccsDescriptor, 64);
    setProperty("LBCCSExchanges", _bringup.ccsExchange, sizeof(_bringup.ccsExchange));
    setProperty("LBComputeJobCompleted", st == LBBringupDone && _bringup.ccsStep == 6);
    setProperty("LBCCSWorkaroundStep", _bringup.ccsWa.step, 32);
    setProperty("LBCCSWorkaroundStatus", _bringup.ccsWa.status, 32);
    setProperty("LBCCSWorkaroundOffsets", _bringup.ccsWa.offset, 4 * _bringup.ccsWa.count);
    setProperty("LBCCSWorkaroundReadback", _bringup.ccsWa.readback, 4 * _bringup.ccsWa.count);
    setProperty("LBCCSWorkaroundsVerified", st == LBBringupDone && _bringup.ccsWa.step == 4);
    setProperty("LBRCSState", &_bringup.rcsState, sizeof(_bringup.rcsState));
    setProperty("LBCCSState", &_bringup.ccsState, sizeof(_bringup.ccsState));
    setProperty("LBFuse4", _bringup.lrcWa.fuse4, 32);
    setProperty("LBLrcWaStep", _bringup.lrcWa.step, 32);
    setProperty("LBLrcWaStatus", _bringup.lrcWa.status, 32);
    setProperty("LBLrcWaDwords", _bringup.lrcWa.dwords, 32);
    setProperty("LBLrcWaOffsets", _bringup.lrcWa.offset, 4 * _bringup.lrcWa.count);
    setProperty("LBLrcWaReadback", _bringup.lrcWa.readback, 4 * _bringup.lrcWa.count);
    setProperty("LBLrcWaExchange", &_bringup.lrcWa.exchange, sizeof(_bringup.lrcWa.exchange));
    setProperty("LBContextWorkaroundsVerified", st == LBBringupDone && _bringup.lrcWa.step == 4);
    setProperty("LBDSSPerGroup", _bringup.dssPerGroup, 32);
    setProperty("LBDSSSteering", (_bringup.dssGroup << 8) | _bringup.dssInstance, 32);
    setProperty("LBEUWorkarounds", &_bringup.euWa, sizeof(_bringup.euWa));
    setProperty("LBEUWorkaroundsVerified", _bringup.euWa.result == LBPatOK && _bringup.euWa.writes != 0);
    setProperty("LBGuCCTExchange", &_bringup.exchange, sizeof(_bringup.exchange));
    setProperty("LBGuCHwconfigStep", _bringup.hwconfig.step, 32);
    setProperty("LBGuCHwconfigReply", _bringup.hwconfig.replyHeader, 32);
}

void LunarBridgePCI::stop(IOService *provider) {
    IOLockLock(_lock);
    _stopping = true;
    const OSKextRequestTag pendingGuc = _gucRequest;
    _gucRequest = kOSKextRequestTagInvalid;
    const bool drained = _clients == 0 && _dmaSlots.retained() == 0;
    IOLockUnlock(_lock);
    // A cancelled request never calls back, so its reference is dropped here;
    // a callback already running drops its own.
    void *context = nullptr;
    if (pendingGuc != kOSKextRequestTagInvalid &&
        OSKextCancelRequest(pendingGuc, &context) == kOSReturnSuccess && context == this) release();
    retryForcewake();
    setProperty("LBDMAResourcesDrained", drained);
    trace(LBStop);
    IOService::stop(provider);
}

void LunarBridgePCI::free() {
    // An unresolved adapter holds its own service reference; free is reached
    // only after the hardware-lock protected release path has drained it.
    if (_hardwareLock) { IOLockFree(_hardwareLock); _hardwareLock = nullptr; }
    if (_lock) { IOLockFree(_lock); _lock = nullptr; }
    IOService::free();
}

bool LunarBridgePCI::snapshot(LBDeviceSnapshot *out) {
    if (!out || !_lock) return false;
    IOLockLock(_lock);
    const bool ready = !_stopping;
    if (ready) *out = _snapshot;
    IOLockUnlock(_lock);
    return ready;
}

bool LunarBridgePCI::traceBatch(uint64_t since, LBTraceBatchResult *out) {
    if (!_lock) return false;
    IOLockLock(_lock);
    const bool result = lb_trace_read(&_trace, since, out);
    IOLockUnlock(_lock);
    return result;
}

bool LunarBridgePCI::forcewakeInfo(LBForceWakeInfo *out) {
    if (!out || !_hardwareLock) return false;
    IOLockLock(_hardwareLock);
    *out = _forcewake.info();
    IOLockUnlock(_hardwareLock);
    return true;
}

void LunarBridgePCI::retryForcewake() {
    if (!_hardwareLock) return;
    retain(); // Keep this alive while dropping a transferred adapter reference.
    IOLockLock(_hardwareLock);
    const bool pending = !_forcewake.drained();
    const uint32_t status = pending ? _forcewake.reset() : LBWakeIdle;
    const bool dropHold = _forcewakeRetained && _forcewake.drained();
    if (dropHold) _forcewakeRetained = false;
    const auto wake = _forcewake.info();
    IOLockUnlock(_hardwareLock);
    if (pending) {
        setProperty("LBForceWakeCompleted", wake.completed != 0);
        setProperty("LBForceWakeCleanupStatus", wake.cleanupStatus, 32);
        setProperty("LBForceWakeResourcesRetained", wake.resourcesRetained != 0);
        setProperty("LBLunarLakeReadFlushWrites", wake.flushWrites, 32);
        trace(wake.resourcesRetained ? LBForceWakeCleanupFailed : LBForceWakeCleanup,
              wake.resourcesRetained ? kIOReturnNotReady : kIOReturnSuccess, 0, status);
    }
    if (dropHold) release(); // Never release the last reference under a lock.
    release();
}

bool LunarBridgePCI::admitClient(uint32_t *id, uint32_t *slot) {
    if (!id || !slot) return false;
    IOLockLock(_lock);
    int reserved = -1;
    if (!_stopping && _clients < LB_MAX_CLIENTS && _nextClient != 0)
        reserved = _dmaSlots.reserve(_nextClient);
    const bool available = reserved >= 0;
    if (available) { ++_clients; *id = _nextClient++; *slot = static_cast<uint32_t>(reserved); }
    IOLockUnlock(_lock);
    return available;
}

void LunarBridgePCI::releaseClient(uint32_t id, uint32_t slot) {
    IOLockLock(_lock);
    if (_dmaSlots.releaseClient(slot, id) && _clients) --_clients;
    IOLockUnlock(_lock);
}

bool LunarBridgePCI::quarantineClient(uint32_t id, uint32_t slot, LBDMAContext *context,
                                      IOBufferMemoryDescriptor *buffer, uint64_t bytes) {
    retain(); // A concurrent retry may release the transferred slot reference.
    IOLockLock(_lock);
    const bool transferred = _dmaSlots.hold(slot, id, context, buffer, bytes);
    const uint32_t held = _dmaSlots.retained();
    IOLockUnlock(_lock);
    if (transferred) {
        // Transfer the client's already-held service reference to this slot.
        // Byte/client reservations stay occupied until completion succeeds.
        setProperty("LBDMATeardownQuarantined", true);
        setProperty("LBDMAQuarantineSlots", held, 32);
        setProperty("LBDMAResourcesDrained", false);
    }
    release(); // Outside the service lock, after the last access to this.
    return transferred;
}

void LunarBridgePCI::retryQuarantine() {
    // Called before admission on an administrative client thread, never from
    // the workloop or under either client/service lock. No new device mapping.
    retain();
    for (uint32_t slot = 0; slot < LBDMAQuarantine::Capacity; ++slot) {
        LBDMAQuarantine::Held held{};
        IOLockLock(_lock);
        const bool stopped = _stopping;
        const bool claimed = !stopped && _dmaSlots.beginRetry(slot, &held);
        IOLockUnlock(_lock);
        if (stopped) break;
        if (!claimed) continue;
        const IOReturn status = held.context->reset();
        IOLockLock(_lock);
        const bool committed = _dmaSlots.finishRetry(slot, held.owner, status == kIOReturnSuccess);
        if (committed && status == kIOReturnSuccess) {
            _reservedBytes -= held.bytes;
            --_clients;
        }
        const uint32_t remaining = _dmaSlots.retained();
        IOLockUnlock(_lock);
        setProperty("LBDMATeardownQuarantined", remaining != 0);
        setProperty("LBDMAQuarantineSlots", remaining, 32);
        trace(status == kIOReturnSuccess && committed ? LBDmaReleased : LBDmaReleaseFailed,
              committed ? status : kIOReturnInternalError, held.owner, held.bytes);
        if (committed && status == kIOReturnSuccess) {
            held.buffer->release();
            delete held.context;
            release(); // Exactly one transferred slot/service reference.
        }
    }
    release(); // Last operation: loop-wide temporary service reference.
}

bool LunarBridgePCI::reserveBuffer(uint64_t requested, uint64_t *rounded) {
    IOLockLock(_lock);
    const bool ok = !_stopping && lb_buffer_request(requested, _reservedBytes, rounded);
    if (ok) _reservedBytes += *rounded;
    IOLockUnlock(_lock);
    return ok;
}

void LunarBridgePCI::releaseBuffer(uint64_t bytes) {
    IOLockLock(_lock);
    if (bytes <= _reservedBytes) _reservedBytes -= bytes;
    IOLockUnlock(_lock);
}

IOReturn LunarBridgePCI::prepareDMA(LBDMAContext *context, IOBufferMemoryDescriptor *memory,
                                   uint32_t owner, uint64_t bytes) {
    if (!context || !memory) return kIOReturnBadArgument;
    IOLockLock(_lock);
    if (_stopping) { IOLockUnlock(_lock); return kIOReturnNotReady; }
    if (!_dmaProbe) { IOLockUnlock(_lock); return kIOReturnSuccess; }
    auto pci = OSDynamicCast(IOPCIDevice, getProvider());
    if (pci) pci->retain();
    IOLockUnlock(_lock);
    if (!pci) return kIOReturnNotReady;
    IOReturn status = context->prepare(pci, memory, owner, bytes, _unmappedDma);
    pci->release();
    IOLockLock(_lock);
    const bool stopped = _stopping;
    IOLockUnlock(_lock);
    if (stopped && status == kIOReturnSuccess) {
        status = context->reset();
        if (status == kIOReturnSuccess) status = kIOReturnNotReady;
    }
    trace(status == kIOReturnSuccess ? LBDmaPrepared : LBDmaFailed,
          status, owner, bytes, context->segments());
    return status;
}

bool LunarBridgeUserClient::initWithTask(task_t task, void *token, UInt32 type, OSDictionary *properties) {
    if (type != 0 || clientHasPrivilege(token, kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return false;
    return IOUserClient::initWithTask(task, token, type, properties);
}

bool LunarBridgeUserClient::start(IOService *provider) {
    if (!IOUserClient::start(provider)) return false;
    _owner = OSDynamicCast(LunarBridgePCI, provider);
    if (!_owner) return false;
    _owner->retain();
    _lock = IOLockAlloc();
    _dma = new LBDMAContext();
    _owner->retryQuarantine();
    _owner->retryForcewake();
    if (!_lock || !_dma || !_owner->admitClient(&_context, &_slot)) {
        _owner->trace(LBClientRejected, kIOReturnNoResources);
        return false;
    }
    _admitted = true;
    _closed = false;
    _owner->trace(LBClientOpened, kIOReturnSuccess, _context);
    return true;
}

IOReturn LunarBridgeUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                               IOExternalMethodDispatch *, OSObject *, void *) {
    static IOExternalMethodDispatch methods[LBSelectorCount] = {
        {invoke, 0, 0, 0, sizeof(LBDeviceSnapshot)},
        {invoke, 1, 0, 1, 0},
        {invoke, 0, 0, 0, sizeof(LBBufferInfo)},
        {invoke, 1, 0, 0, sizeof(LBTraceBatchResult)},
        {invoke, 0, 0, 0, 0},
        {invoke, 0, 0, 0, sizeof(LBDMAInfo)},
        {invoke, 0, 0, 0, sizeof(LBForceWakeInfo)},
        {invoke, 0, 0, 0, sizeof(LBArcInterfaceReport)},
        {invoke, 0, sizeof(LBArcRequest), 0, sizeof(LBArcDecision)},
        {invoke, 0, 0, 0, sizeof(LBArcPortReport)},
        {invoke, 1, 0, 0, 0},
        {invoke, 0, 0, 0, 0}
    };
    if (!args || selector >= LBSelectorCount) {
        traceRequest(LBMethodRejected, kIOReturnBadArgument, selector);
        return kIOReturnBadArgument;
    }
    // No indirect input/output descriptors: all supported wire payloads fit in 800 bytes.
    if (args->structureInputDescriptor || args->structureOutputDescriptor || args->asyncWakePort) {
        traceRequest(LBMethodRejected, kIOReturnBadArgument, selector);
        return kIOReturnBadArgument;
    }
    const IOReturn result = IOUserClient::externalMethod(selector, args, &methods[selector], this,
                            reinterpret_cast<void *>(static_cast<uintptr_t>(selector)));
    if (result != kIOReturnSuccess && result != kIOReturnUnsupported)
        traceRequest(LBMethodRejected, result, selector);
    return result;
}

void LunarBridgeUserClient::traceRequest(uint32_t event, IOReturn status, uint64_t selector) {
    if (!_lock) return;
    IOLockLock(_lock);
    auto owner = _owner;
    const uint32_t context = _context;
    if (owner) owner->retain();
    IOLockUnlock(_lock);
    if (owner) {
        owner->trace(event, status, context, selector);
        owner->release(); // A last service reference is never released under _lock.
    }
}

IOReturn LunarBridgeUserClient::invoke(OSObject *target, void *reference, IOExternalMethodArguments *args) {
    auto client = OSDynamicCast(LunarBridgeUserClient, target);
    if (!client || !client->_lock) return kIOReturnNotReady;
    IOLockLock(client->_lock);
    const IOReturn result = client->_closed || !client->_owner ? kIOReturnNotReady :
        client->perform(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(reference)), args);
    IOLockUnlock(client->_lock);
    return result;
}

IOReturn LunarBridgeUserClient::perform(uint32_t selector, IOExternalMethodArguments *args) {
    switch (selector) {
        case LBGetSnapshot:
            return args->structureOutput && _owner->snapshot(static_cast<LBDeviceSnapshot *>(args->structureOutput))
                ? kIOReturnSuccess : kIOReturnNotReady;
        case LBAllocateBuffer: {
            if (!args->scalarInput || !args->scalarOutput) return kIOReturnBadArgument;
            const uint64_t requested = args->scalarInput[0];
            _owner->trace(LBBufferRequested, kIOReturnSuccess, _context, requested);
            if (_buffer) return kIOReturnExclusiveAccess;
            uint64_t bytes = 0;
            if (!_owner->reserveBuffer(requested, &bytes)) {
                _owner->trace(LBBufferFailed, kIOReturnNoResources, _context, requested);
                return kIOReturnNoResources;
            }
            _buffer = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
                       kIOMemoryKernelUserShared | kIODirectionInOut | kIOMapCopybackCache, bytes, 4096);
            if (!_buffer || !_buffer->getBytesNoCopy()) {
                if (_buffer) { _buffer->release(); _buffer = nullptr; }
                _owner->releaseBuffer(bytes);
                _owner->trace(LBBufferFailed, kIOReturnNoMemory, _context, bytes);
                return kIOReturnNoMemory;
            }
            bzero(_buffer->getBytesNoCopy(), static_cast<size_t>(bytes));
            _bytes = bytes;
            const IOReturn dmaStatus = _owner->prepareDMA(_dma, _buffer, _context, bytes);
            if (dmaStatus != kIOReturnSuccess) {
                _owner->trace(LBBufferFailed, dmaStatus, _context, bytes);
                _closed = true;
                releaseResources();
                return dmaStatus;
            }
            args->scalarOutput[0] = bytes;
            _owner->trace(LBBufferAllocated, kIOReturnSuccess, _context, bytes);
            return kIOReturnSuccess;
        }
        case LBGetBufferInfo: {
            if (!_buffer || !args->structureOutput) return kIOReturnNotReady;
            *static_cast<LBBufferInfo *>(args->structureOutput) = {_bytes, LB_ABI_VERSION, 4096, 1, 0};
            return kIOReturnSuccess;
        }
        case LBReadTrace:
            if (!args->scalarInput || !args->structureOutput) return kIOReturnBadArgument;
            return _owner->traceBatch(args->scalarInput[0], static_cast<LBTraceBatchResult *>(args->structureOutput))
                ? kIOReturnSuccess : kIOReturnBadArgument;
        case LBGetDMAInfo:
            if (!_buffer || !args->structureOutput) return kIOReturnNotReady;
            *static_cast<LBDMAInfo *>(args->structureOutput) = {
                _dma->bytes(), LB_ABI_VERSION, _dma->segments(), _dma->ptes(),
                _dma->ready() ? 1u : 0u, _dma->ready() ? 1u : 0u, 0};
            return kIOReturnSuccess;
        case LBLoadGuCFirmware:
            if (!args->scalarInput) return kIOReturnBadArgument;
            if (!_buffer) return kIOReturnNotReady;
            if (!args->scalarInput[0] || args->scalarInput[0] > _bytes) return kIOReturnBadArgument;
            return _owner->loadGucFirmware(_buffer->getBytesNoCopy(), args->scalarInput[0]);
        case LBGetForceWakeInfo:
            return args->structureOutput &&
                _owner->forcewakeInfo(static_cast<LBForceWakeInfo *>(args->structureOutput))
                ? kIOReturnSuccess : kIOReturnNotReady;
        case LBGetArcInterface: {
            if (!args->structureOutput) return kIOReturnBadArgument;
            // Build in aligned local storage: an inline Mach message payload
            // is only 4-byte aligned, and the module requires 8.
            LBArcInterfaceReport report{};
            if (lb_arc_interface_describe(&report, sizeof(report)) != LBArcOK)
                return kIOReturnInternalError;
            *static_cast<LBArcInterfaceReport *>(args->structureOutput) = report;
            _owner->trace(LBArcInterfaceQueried, kIOReturnSuccess, _context, report.opCount);
            return kIOReturnSuccess;
        }
        case LBCheckArcRequest: {
            if (!args->structureInput || !args->structureOutput ||
                args->structureInputSize != sizeof(LBArcRequest)) return kIOReturnBadArgument;
            LBArcRequest request = *static_cast<const LBArcRequest *>(args->structureInput);
            // Ownership comes from this user client, never from the request:
            // Linux derives it from the open render node, so a client-supplied
            // owner id would be the one field that could forge another client.
            if (request.owner) return kIOReturnBadArgument;
            request.owner = _context;
            LBArcDecision decision{};
            // The verdict is the payload: a refused request is answered with
            // its reason, and no selector of this ABI submits GPU work.
            const uint32_t verdict = lb_arc_interface_evaluate(&request, _context, nullptr,
                                                               &decision, sizeof(decision));
            if (decision.structBytes != sizeof(decision)) return kIOReturnInternalError;
            *static_cast<LBArcDecision *>(args->structureOutput) = decision;
            _owner->trace(verdict ? LBArcRequestRejected : LBArcRequestAccepted,
                          kIOReturnSuccess, _context, decision.op,
                          (uint64_t(verdict) << 32) | decision.reason);
            return kIOReturnSuccess;
        }
        case LBGetArcPortPlan: {
            if (!args->structureOutput) return kIOReturnBadArgument;
            LBArcPortReport report{};
            if (lb_arc_interface_port_report(&report, sizeof(report)) != LBArcOK)
                return kIOReturnInternalError;
            *static_cast<LBArcPortReport *>(args->structureOutput) = report;
            // Reading the plan programs nothing: both state fields stay zero.
            _owner->trace(LBArcPortQueried, kIOReturnSuccess, _context,
                          report.patWriteCount, report.lrcRenderTotalBytes);
            return kIOReturnSuccess;
        }
        case LBSubmit:
        case LBSubmitCompute: {
            if (!_buffer) return kIOReturnNotReady;
            bool pinned = false;
            const uint32_t queue = selector == LBSubmit ? LB_QUEUE_RENDER : LB_QUEUE_COMPUTE;
            const IOReturn status = _owner->submitUserBatch(queue, _dma, _buffer->getBytesNoCopy(), _bytes, &pinned);
            _pinned |= pinned;
            if (status == kIOReturnUnsupported) _owner->trace(LBSubmitUnsupported, status, _context);
            return status;
        }
        default: return kIOReturnBadArgument;
    }
}

IOReturn LunarBridgeUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                   IOMemoryDescriptor **memory) {
    if (!_lock || !options || !memory || type != 0) return kIOReturnBadArgument;
    *memory = nullptr;
    IOLockLock(_lock);
    if (_closed || !_buffer) { IOLockUnlock(_lock); return kIOReturnNotReady; }
    _buffer->retain();
    *memory = _buffer;
    *options = kIOMapAnywhere | kIOMapDefaultCache;
    _owner->trace(LBBufferMappingRequested, kIOReturnSuccess, _context, _bytes);
    IOLockUnlock(_lock);
    return kIOReturnSuccess;
}

IOReturn LunarBridgeUserClient::clientClose() {
    if (_lock) {
        IOLockLock(_lock);
        if (!_closed && _owner) _owner->trace(LBClientClosed, kIOReturnSuccess, _context);
        _closed = true;
        IOLockUnlock(_lock);
    }
    terminate();
    return kIOReturnSuccess;
}

IOReturn LunarBridgeUserClient::clientDied() { return clientClose(); }

void LunarBridgeUserClient::releaseResources() {
    // A GPU translation may survive a failed invalidation: keep the pages,
    // their DMA mapping and the admission forever.
    if (_pinned) return;
    if (_buffer) {
        const bool wasPrepared = _dma->ready();
        const IOReturn dmaStatus = _dma->reset();
        if (dmaStatus != kIOReturnSuccess) {
            if (_owner) _owner->trace(LBDmaReleaseFailed, dmaStatus, _context, _bytes);
            if (_owner && _admitted && _owner->quarantineClient(_context, _slot, _dma, _buffer, _bytes)) {
                // The pre-reserved slot now owns all references and accounting.
                _owner = nullptr; _dma = nullptr; _buffer = nullptr;
                _bytes = 0; _admitted = false;
            }
            return;
        }
        if (wasPrepared && _owner) _owner->trace(LBDmaReleased, kIOReturnSuccess, _context, _bytes);
        _buffer->release(); _buffer = nullptr;
        if (_owner) {
            _owner->releaseBuffer(_bytes);
            _owner->trace(LBBufferReleased, kIOReturnSuccess, _context, _bytes);
        }
        _bytes = 0;
    }
    if (_admitted && _owner) { _owner->releaseClient(_context, _slot); _admitted = false; }
}

void LunarBridgeUserClient::stop(IOService *provider) {
    if (_lock) { IOLockLock(_lock); _closed = true; releaseResources(); IOLockUnlock(_lock); }
    IOUserClient::stop(provider);
}

void LunarBridgeUserClient::free() {
    releaseResources();
    // An impossible ownership-table mismatch must not destroy outstanding
    // mappings. Normal failure paths transfer them to a reachable service slot.
    if (_buffer || (_dma && !_dma->drained())) return;
    if (_dma) { delete _dma; _dma = nullptr; }
    if (_owner) { _owner->release(); _owner = nullptr; }
    if (_lock) { IOLockFree(_lock); _lock = nullptr; }
    IOUserClient::free();
}
