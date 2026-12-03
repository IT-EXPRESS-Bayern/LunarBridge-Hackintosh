# SPDX-License-Identifier: GPL-3.0-only
# Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
"""Collect only LunarBridge diagnostic data on native macOS; no system changes."""
import argparse
import ctypes as c
import hashlib
import json
from pathlib import Path
import platform
import plistlib
import struct
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lb_wire import Snapshot, TraceBatch, BufferInfo, DMAInfo, ForceWakeInfo, ArcInterfaceReport, ArcPortReport, decode_snapshot, decode_batch, decode_dma_info, decode_forcewake_info, decode_arc_interface, decode_arc_port_report, parse_kernel_messages
from analyze_trace import markdown

def command(args):
    try: proc = subprocess.run(args, capture_output=True, timeout=30)
    except subprocess.TimeoutExpired: return 124, b''
    return proc.returncode, proc.stdout

CT_EXCHANGE_FIELDS = ('abi', 'structBytes', 'result', 'fence', 'h2gHead', 'h2gTail', 'g2hHead',
                      'g2hTail', 'descStatus', 'messages', 'replyHeader', 'ctResult')
# LBGucAdsFullLayout: masks per GuC class (render, video, videoenhance,
# blitter, compute, gsc_other), then golden and private offsets and sizes.
FULL_ADS_FIELDS = ('abi', 'struct_bytes', 'mask_render', 'mask_video', 'mask_videoenhance',
                   'mask_blitter', 'mask_compute', 'mask_gsc_other', 'golden_offset', 'golden_bytes',
                   'private_offset', 'private_bytes', 'total_bytes', 'engines')


LOG_STATE_FIELDS = ('marker0', 'marker1', 'readPtr', 'writePtr', 'size', 'sampledWritePtr',
                    'wrapOffset', 'flags', 'version')


def decode_log_state(data):
    """Three packed guc_log_buffer_state records; flags bit 0 flush, bits 4:1 full count."""
    result = {}
    for index, name in enumerate(('crash', 'debug', 'capture')):
        chunk = data[36 * index:36 * index + 36]
        if len(chunk) < 36: break
        record = {field: int.from_bytes(chunk[4 * i:4 * i + 4], 'little') for i, field in enumerate(LOG_STATE_FIELDS)}
        record['flushToFile'] = record['flags'] & 1
        record['bufferFullCount'] = (record['flags'] >> 1) & 0xf
        result[name] = record
    return result


ENGINE_SNAPSHOT_FIELDS = ('ring_head', 'ring_tail', 'ring_start', 'ring_ctl', 'acthd', 'acthd_udw',
                          'bbaddr', 'bbaddr_udw', 'dma_fadd', 'ipehr', 'instdone', 'eir', 'emr', 'esr',
                          'execlist_status_lo', 'execlist_status_hi', 'ring_mode', 'hws_pga', 'mi_mode',
                          'ctx_timestamp')
TOPOLOGY_FIELDS = ('fuse4', 'mirrorFuse3', 'euEnable', 'geometryDssRaw', 'computeDssRaw',
                   'geometryDss', 'computeDss', 'euPerDss', 'ccsMask', 'l3NodeMask',
                   'l3BankPattern', 'l3Banks', 'totalEus')


def decode_hwconfig(data):
    """KLV walk of xe_guc_hwconfig_dump(): key, length in dwords, values."""
    words = [int.from_bytes(data[i:i + 4], 'little') for i in range(0, len(data) - len(data) % 4, 4)]
    entries, index = [], 0
    while index + 3 <= len(words):
        key, length = words[index], words[index + 1]
        index += 2
        values = words[index:index + length]
        entries.append({'key': key, 'values': values, 'truncated': len(values) < length})
        index += length
    return {'entries': entries, 'trailing_bytes': max(0, len(words) - index) * 4 + len(data) % 4}


def decode_properties(properties):
    """Readable views of the raw bring-up blobs; the raw hex stays in the report."""
    raw = properties.get('LBGuCHwconfig')
    if isinstance(raw, bytes): properties['LBGuCHwconfigDecoded'] = decode_hwconfig(raw)
    raw = properties.get('LBGuCCTExchange')
    if isinstance(raw, bytes) and len(raw) == 4 * len(CT_EXCHANGE_FIELDS):
        properties['LBGuCCTExchangeDecoded'] = {
            name: int.from_bytes(raw[4 * i:4 * i + 4], 'little') for i, name in enumerate(CT_EXCHANGE_FIELDS)}
    for key in ('LBGuCReloadExchange', 'LBFirstRegisterExchange', 'LBFirstEnableExchange',
                'LBFirstSubmitExchange', 'LBTLBInvalExchange', 'LBResubmitExchange',
                'LBJobExchange', 'LBUserSubmitExchange', 'LBUserSubmitTLBExchange',
                'LBLrcWaExchange'):
        raw = properties.get(key)
        if isinstance(raw, bytes) and len(raw) == 4 * len(CT_EXCHANGE_FIELDS):
            properties[key + 'Decoded'] = {
                name: int.from_bytes(raw[4 * i:4 * i + 4], 'little') for i, name in enumerate(CT_EXCHANGE_FIELDS)}
    for key in ('LBUserSubmitHangState', 'LBRCSState', 'LBCCSState'):
        raw = properties.get(key)
        if isinstance(raw, bytes) and len(raw) == 16 + 4 * len(ENGINE_SNAPSHOT_FIELDS):
            base, count, guc_status, _ = struct.unpack_from('<4I', raw)
            values = struct.unpack_from(f'<{len(ENGINE_SNAPSHOT_FIELDS)}I', raw, 16)
            properties[key + 'Decoded'] = {
                'base': f'0x{base:x}', 'guc_status': f'0x{guc_status:08x}',
                **{name: f'0x{value:08x}' for name, value in zip(ENGINE_SNAPSHOT_FIELDS[:count], values)}}
    raw = properties.get('LBUserSubmitRecoveryExchanges')
    size = 4 * len(CT_EXCHANGE_FIELDS)
    if isinstance(raw, bytes) and len(raw) == 5 * size:
        properties['LBUserSubmitRecoveryExchangesDecoded'] = {
            step: {name: int.from_bytes(raw[k * size + 4 * i:k * size + 4 * i + 4], 'little')
                   for i, name in enumerate(CT_EXCHANGE_FIELDS)}
            for k, step in enumerate(('policy', 'disable', 'deregister', 'register', 'enable'))}
    raw = properties.get('LBFirstEnableEvent')
    if isinstance(raw, bytes) and len(raw) == 32:
        properties['LBFirstEnableEventDecoded'] = {
            name: int.from_bytes(raw[4 * i:4 * i + 4], 'little') for i, name in enumerate(
                ('operation', 'action', 'hxg_type', 'context_id', 'runnable_state', 'error', 'hint', 'reserved'))}
    raw = properties.get('LBGuCFullADS')
    if isinstance(raw, bytes) and len(raw) == 4 * len(FULL_ADS_FIELDS):
        properties['LBGuCFullADSDecoded'] = {
            name: int.from_bytes(raw[4 * i:4 * i + 4], 'little') for i, name in enumerate(FULL_ADS_FIELDS)}
    raw = properties.get('LBGuCLogState')
    if isinstance(raw, bytes): properties['LBGuCLogStateDecoded'] = decode_log_state(raw)
    raw = properties.get('LBGTTopology')
    if isinstance(raw, bytes) and len(raw) == 4 * len(TOPOLOGY_FIELDS):
        properties['LBGTTopologyDecoded'] = {
            name: int.from_bytes(raw[4 * i:4 * i + 4], 'little') for i, name in enumerate(TOPOLOGY_FIELDS)}
    return properties


def filtered_registry(nodes):
    result = []
    if isinstance(nodes, list):
        for node in nodes: result.extend(filtered_registry(node))
    elif isinstance(nodes, dict):
        allowed = {'LBDriverVersion', 'LBDriverABI', 'LBPCIIdentifier', 'LBSubsystemIdentifier',
                   'LBRevision', 'LBBarBytes', 'LBMMIOPolicy', 'LBGmdSamplesValid', 'LBActualMMIOPerformed',
                   'LBGraphicsIP', 'LBMediaIP', 'LBTraceCapacity', 'LBCpuBufferMaxBytes',
                   'LBGPUExecutionSupported', 'LBMetalSupported', 'LBStage', 'LBEnableMMIORead', 'LBDebugLogging',
                   'LBEnableDMAPreparation', 'LBAllowUnmappedDMA', 'LBDMAMappingVerifiedOnTarget', 'LBDMATeardownQuarantined',
                   'LBDMAQuarantineSlots', 'LBDMAResourcesDrained', 'LBEnableForceWakeProbe', 'LBEnablePATProgramming', 'LBPATStatus',
                   'LBPATProgrammedAndVerified', 'LBPATSemaphoreAcquires', 'LBPATFirstMismatch',
                   'LBEnableGuCLoad', 'LBGuCBringupStage', 'LBGuCBringupStatus', 'LBGuCLoaded',
                   'LBGuCState', 'LBGuCBootrom', 'LBGuCUkernel', 'LBGuCAuth', 'LBGuCFailedStep',
                   'LBGuCWopcmSize', 'LBGGTTPtesWritten', 'LBGGTTOccupiedPTE',
                   'LBGuCResourcesQuarantined', 'LBGuCADSAddress', 'LBGuCDoorbellsPopulated',
                   'LBGuCLogAddress', 'LBGuCLogState', 'LBGuCCTAddress', 'LBGuCCTEnabled',
                   'LBGuCCTStep', 'LBGuCCTReply', 'LBGuCCTError', 'LBGuCCTHint', 'LBGuCScratch15',
                   'LBGuCHwconfig', 'LBGuCHwconfigBytes', 'LBGuCHwconfigStep', 'LBGuCHwconfigReply',
                   'LBGuCCTRoundtrip', 'LBGuCCTExchange', 'LBGTTopology', 'LBGTEUCount',
                   'LBGTComputeEngines', 'LBGTL3Banks', 'LBGuCResetGDRST', 'LBGuCResetStatus',
                   'LBGuCCCSMask', 'LBGuCFullADS', 'LBGuCReloadState', 'LBGuCReloadFailedStep',
                   'LBGuCReloadCTStep', 'LBGuCReloadCTReply', 'LBGuCReloadExchange', 'LBGuCReloaded',
                   'LBMOCSStatus', 'LBMOCSProgrammedAndVerified', 'LBEngineMIMode', 'LBFirstContextDescriptor', 'LBFirstSchedulerStatus',
                   'LBFirstRegisterExchange', 'LBFirstEnableExchange', 'LBFirstEnableEvent',
                   'LBFirstSubmitExchange', 'LBFirstTargetValue', 'LBFirstSubmitElapsedUs',
                   'LBGPUCommandExecuted', 'LBFirstCopiedWords', 'LBPPGTTStatus', 'LBPPGTTTables',
                   'LBPPGTTRootEntry', 'LBPPGTTValue', 'LBPPGTTResult', 'LBPPGTTWriteObserved',
                   'LBRemapStep', 'LBRemapStatus', 'LBRemapValue', 'LBRemapStaleValue', 'LBRemapMarker',
                   'LBRemapElapsedUs', 'LBTLBInvalSeqno', 'LBTLBInvalExchange', 'LBResubmitExchange',
                   'LBTLBInvalidationVerified',
                   'LBGraphicsRevid', 'LBJobStep', 'LBJobStatus', 'LBJobSeqno', 'LBJobStartSeqno', 'LBJobValue',
                   'LBJobDwords', 'LBJobElapsedUs', 'LBJobExchange', 'LBBatchJobCompleted',
                   'LBCCSInstance', 'LBCCSMIMode', 'LBCCSStep', 'LBCCSStatus', 'LBCCSSeqno', 'LBCCSValue',
                   'LBCCSElapsedUs', 'LBCCSContextDescriptor', 'LBCCSExchanges', 'LBComputeJobCompleted',
                   'LBCCSWorkaroundStep', 'LBCCSWorkaroundStatus', 'LBCCSWorkaroundOffsets',
                   'LBCCSWorkaroundReadback', 'LBCCSWorkaroundsVerified',
                   'LBDSSPerGroup', 'LBDSSSteering', 'LBEUWorkarounds', 'LBEUWorkaroundsVerified',
                   'LBFuse4', 'LBLrcWaStep', 'LBLrcWaStatus', 'LBLrcWaDwords', 'LBLrcWaOffsets',
                   'LBLrcWaReadback', 'LBLrcWaExchange', 'LBContextWorkaroundsVerified',
                   'LBUserSubmitCount', 'LBUserSubmitQueue', 'LBUserSubmitStep', 'LBUserSubmitStatus', 'LBUserSubmitPages',
                   'LBUserSubmitSeqno', 'LBUserSubmitObservedSeqno', 'LBUserSubmitStartSeqno',
                   'LBUserSubmitElapsedUs', 'LBUserSubmitRingTail', 'LBUserSubmitTLBSeqno',
                   'LBUserSubmitPinned', 'LBUserSubmitExchange', 'LBUserSubmitTLBExchange',
                   'LBUserSubmitCompleted', 'LBQueueRecoveryCount', 'LBUserSubmitRecoveryStep',
                   'LBUserSubmitRecoveryStatus', 'LBUserSubmitRecoveryScheduler',
                   'LBUserSubmitRecoveryExchanges', 'LBQueueRecovered',
                   'LBUserSubmitHangState', 'LBRCSState', 'LBCCSState',
                   'LBForceWakeCompleted', 'LBForceWakeStatus', 'LBForceWakeCleanupStatus',
                   'LBForceWakeResourcesRetained', 'LBLunarLakeReadFlushWrites'}
        properties = decode_properties({key: value for key, value in nodes.items() if key in allowed and
                                        isinstance(value, (bool, int, str, bytes))})
        properties = {key: value.hex() if isinstance(value, bytes) else value
                      for key, value in properties.items()}
        if properties: result.append(properties)
        result.extend(filtered_registry(nodes.get('IORegistryEntryChildren', [])))
    return result

def cpu_memory_roundtrip(kit, connection, task, call, dma_required=False):
    input_size, output_size = (c.c_uint64 * 1)(4096), (c.c_uint64 * 1)()
    output_count = c.c_uint32(1)
    status = kit.IOConnectCallMethod(connection, 1, input_size, 1, None, 0,
        output_size, c.byref(output_count), None, None)
    if status: raise RuntimeError(f'CPU allocation: 0x{status:08x}')
    if output_count.value != 1 or output_size[0] != 4096:
        raise ValueError('CPU allocation output mismatch')
    info = BufferInfo.from_buffer_copy(call(2, BufferInfo()))
    if info.abi != 1 or info.bytes != 4096 or info.alignment != 4096 or info.gpuBound != 0 or info.cpuShared != 1:
        raise ValueError('CPU buffer contract mismatch')
    dma_info = None
    if dma_required:
        dma_info = decode_dma_info(call(5, DMAInfo()))
        if not dma_info['dma_prepared'] or dma_info['bytes'] != 4096:
            raise ValueError('DMA preparation was not observed')
    kit.IOConnectMapMemory64.argtypes = [c.c_uint32, c.c_uint32, c.c_uint32,
        c.POINTER(c.c_uint64), c.POINTER(c.c_uint64), c.c_uint32]
    kit.IOConnectMapMemory64.restype = c.c_uint32
    kit.IOConnectUnmapMemory64.argtypes = [c.c_uint32, c.c_uint32, c.c_uint32, c.c_uint64]
    kit.IOConnectUnmapMemory64.restype = c.c_uint32
    address, size = c.c_uint64(), c.c_uint64()
    status = kit.IOConnectMapMemory64(connection, 0, task, c.byref(address), c.byref(size), 1)
    if status: raise RuntimeError(f'CPU mapping: 0x{status:08x}')
    try:
        if not address.value or size.value != 4096: raise ValueError('CPU mapping size mismatch')
        if c.string_at(address.value, 4096) != bytes(4096): raise ValueError('CPU buffer was not zeroed')
        block = (c.c_uint8 * 4096).from_address(address.value)
        block[0], block[4095] = 0x4c, 0x42
        if (block[0], block[4095]) != (0x4c, 0x42): raise ValueError('CPU roundtrip mismatch')
    finally:
        unmap_status = kit.IOConnectUnmapMemory64(connection, 0, task, address.value)
        if unmap_status: raise RuntimeError(f'CPU unmapping: 0x{unmap_status:08x}')
    result = {'state': 'passed', 'bytes': 4096, 'gpu_bound': False, 'gpu_execution_tested': False,
              'cpu_unmap_status': '0x00000000'}
    if dma_info is not None: result['dma_preparation'] = dma_info
    return result

def guc_firmware_upload(kit, connection, task, image):
    """Hand the GuC image to a driver built with --guc-load (selector 10).
    The kernel copies it before use; the result details are LBGuC* properties."""
    if not image or len(image) > 1024 * 1024:
        raise ValueError('GuC image must be 1..1048576 bytes')
    rounded = (len(image) + 4095) & ~4095
    requested, granted = (c.c_uint64 * 1)(rounded), (c.c_uint64 * 1)()
    count = c.c_uint32(1)
    status = kit.IOConnectCallMethod(connection, 1, requested, 1, None, 0, granted, c.byref(count), None, None)
    if status: raise RuntimeError(f'Buffer allocation: 0x{status:08x}')
    if count.value != 1 or granted[0] < len(image): raise ValueError('Buffer smaller than the image')
    kit.IOConnectMapMemory64.argtypes = [c.c_uint32, c.c_uint32, c.c_uint32,
        c.POINTER(c.c_uint64), c.POINTER(c.c_uint64), c.c_uint32]
    kit.IOConnectMapMemory64.restype = c.c_uint32
    kit.IOConnectUnmapMemory64.argtypes = [c.c_uint32, c.c_uint32, c.c_uint32, c.c_uint64]
    kit.IOConnectUnmapMemory64.restype = c.c_uint32
    address, size = c.c_uint64(), c.c_uint64()
    status = kit.IOConnectMapMemory64(connection, 0, task, c.byref(address), c.byref(size), 1)
    if status: raise RuntimeError(f'Buffer mapping: 0x{status:08x}')
    try:
        if size.value < len(image): raise ValueError('Mapped buffer smaller than the image')
        c.memmove(address.value, image, len(image))
    finally:
        kit.IOConnectUnmapMemory64(connection, 0, task, address.value)
    scalars = (c.c_uint64 * 1)(len(image))
    status = kit.IOConnectCallMethod(connection, 10, scalars, 1, None, 0, None, None, None, None)
    return {'bytes': len(image), 'sha256': hashlib.sha256(image).hexdigest(),
            'status': f'0x{status:08x}', 'loaded': status == 0}

# LBSubmit probe: a non-privileged batch at byte 0 of the client buffer stores
# SUBMIT_VALUE through the PPGTT at LB_USER_VA + SUBMIT_OFFSET, i.e. into the
# same buffer, which the CPU then reads back.
USER_VA, SUBMIT_OFFSET, SUBMIT_VALUE = 0x100100000, 0x800, 0x4c420007

def submit_probe(kit, connection, task):
    address, size = c.c_uint64(), c.c_uint64()
    status = kit.IOConnectMapMemory64(connection, 0, task, c.byref(address), c.byref(size), 1)
    if status: raise RuntimeError(f'Buffer mapping: 0x{status:08x}')
    try:
        if size.value < SUBMIT_OFFSET + 4: raise ValueError('Mapped buffer too small')
        target = USER_VA + SUBMIT_OFFSET
        batch = (c.c_uint32 * 6)((0x20 << 23) | 2, target & 0xffffffff, target >> 32, SUBMIT_VALUE,
                                  0xA << 23, 0)
        c.memmove(address.value, batch, c.sizeof(batch))
        c.c_uint32.from_address(address.value + SUBMIT_OFFSET).value = 0
        status = kit.IOConnectCallMethod(connection, 4, None, 0, None, 0, None, None, None, None)
        value = c.c_uint32.from_address(address.value + SUBMIT_OFFSET).value
    finally:
        kit.IOConnectUnmapMemory64(connection, 0, task, address.value)
    return {'status': f'0x{status:08x}', 'value': f'0x{value:08x}',
            'gpu_store_observed': status == 0 and value == SUBMIT_VALUE}

def compute_probe(kit, connection, task, engine='ccs'):
    """Run the own Xe2 kernel (gpu-toolchain/xe2_dispatch.py) through
    LBSubmitCompute (ccs, selector 11) or LBSubmit (rcs, selector 4) and
    compare its 64 results with the CPU reference."""
    sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'gpu-toolchain'))
    import xe2_dispatch
    image, want = xe2_dispatch.build_image(render=engine == 'rcs')
    address, size = c.c_uint64(), c.c_uint64()
    status = kit.IOConnectMapMemory64(connection, 0, task, c.byref(address), c.byref(size), 1)
    if status: raise RuntimeError(f'Buffer mapping: 0x{status:08x}')
    try:
        if size.value < len(image): raise ValueError('Mapped buffer smaller than the dispatch image')
        c.memmove(address.value, image, len(image))
        selector = 4 if engine == 'rcs' else 11
        status = kit.IOConnectCallMethod(connection, selector, None, 0, None, 0, None, None, None, None)
        result = c.string_at(address.value, len(image))
    finally:
        kit.IOConnectUnmapMemory64(connection, 0, task, address.value)
    report = xe2_dispatch.check(result, want)
    report['status'] = f'0x{status:08x}'
    report['engine'] = engine
    report['gpu_kernel_executed'] = status == 0 and report['kernel_results_match']
    return report

def collect_iokit(memory_test=False, dma_test=False, guc_image=None, submit_test=False, compute_test=None):
    kit = c.CDLL('/System/Library/Frameworks/IOKit.framework/IOKit')
    system = c.CDLL('/usr/lib/libSystem.B.dylib')
    task = c.c_uint32.in_dll(system, 'mach_task_self_').value
    kit.IOServiceMatching.argtypes = [c.c_char_p]; kit.IOServiceMatching.restype = c.c_void_p
    kit.IOServiceGetMatchingServices.argtypes = [c.c_uint32, c.c_void_p, c.POINTER(c.c_uint32)]
    kit.IOServiceGetMatchingServices.restype = c.c_uint32
    kit.IOIteratorNext.argtypes = [c.c_uint32]; kit.IOIteratorNext.restype = c.c_uint32
    kit.IOObjectRelease.argtypes = [c.c_uint32]
    kit.IOServiceOpen.argtypes = [c.c_uint32, c.c_uint32, c.c_uint32, c.POINTER(c.c_uint32)]
    kit.IOServiceOpen.restype = c.c_uint32
    kit.IOServiceClose.argtypes = [c.c_uint32]
    kit.IOConnectCallMethod.argtypes = [c.c_uint32, c.c_uint32, c.POINTER(c.c_uint64), c.c_uint32,
        c.c_void_p, c.c_size_t, c.POINTER(c.c_uint64), c.POINTER(c.c_uint32), c.c_void_p, c.POINTER(c.c_size_t)]
    kit.IOConnectCallMethod.restype = c.c_uint32
    iterator = c.c_uint32()
    status = kit.IOServiceGetMatchingServices(0, kit.IOServiceMatching(b'LunarBridgePCI'), c.byref(iterator))
    if status: return {'iokit_status': f'0x{status:08x}'}
    service = 0
    connection = c.c_uint32()
    try:
        service = kit.IOIteratorNext(iterator.value)
        if not service: return {'iokit_status': 'service_not_found'}
        status = kit.IOServiceOpen(service, task, 0, c.byref(connection))
        if status: return {'iokit_status': f'0x{status:08x}', 'administrator_required': True}
        def call(selector, structure, scalars=()):
            size = c.c_size_t(c.sizeof(structure))
            inputs = (c.c_uint64 * len(scalars))(*scalars) if scalars else None
            result = kit.IOConnectCallMethod(connection.value, selector, inputs, len(scalars), None, 0,
                None, None, c.byref(structure), c.byref(size))
            if result: raise RuntimeError(f'IOKit selector {selector}: 0x{result:08x}')
            if size.value != c.sizeof(structure): raise ValueError('Native output size mismatch')
            return bytes(structure)
        report = {'iokit_status': 'success', 'snapshot': decode_snapshot(call(0, Snapshot())),
                  'trace': [], 'trace_overwritten': 0, 'cpu_memory_test': 'not_requested',
                  'dma_preparation_test': 'not_requested'}
        dma_enabled = report['snapshot']['dma_preparation_enabled']
        if report['snapshot']['forcewake_probe_enabled']:
            try: report['forcewake'] = decode_forcewake_info(call(6, ForceWakeInfo()))
            except (OSError, RuntimeError, ValueError) as exc: report['forcewake_error'] = str(exc)
        # Interface table of the loaded driver; reading it submits no GPU work.
        try: report['arc_interface'] = decode_arc_interface(call(7, ArcInterfaceReport()))
        except (OSError, RuntimeError, ValueError) as exc: report['arc_interface_error'] = str(exc)
        # What the ported Xe2 modules would program; reading it programs nothing.
        try: report['arc_port_plan'] = decode_arc_port_report(call(9, ArcPortReport()))
        except (OSError, RuntimeError, ValueError) as exc: report['arc_port_plan_error'] = str(exc)
        if dma_test and not dma_enabled:
            report['dma_preparation_test'] = {'state': 'blocked', 'reason': 'driver_dma_opt_in_disabled'}
        elif memory_test and dma_enabled and not dma_test:
            report['cpu_memory_test'] = {'state': 'blocked', 'reason': 'explicit_dma_test_required'}
        elif memory_test or dma_test:
            try:
                result = cpu_memory_roundtrip(kit, connection.value, task, call, dma_required=dma_test)
                report['cpu_memory_test'] = result
                if dma_test: report['dma_preparation_test'] = result
            except (OSError, RuntimeError, ValueError) as exc:
                report['cpu_memory_test'] = {'state': 'failed', 'error': str(exc), 'gpu_execution_tested': False}
                if dma_test: report['dma_preparation_test'] = report['cpu_memory_test']
        if guc_image is not None:
            try: report['guc_bringup'] = guc_firmware_upload(kit, connection.value, task, guc_image)
            except (OSError, RuntimeError, ValueError) as exc: report['guc_bringup'] = {'error': str(exc)}
        # The bring-up may also have run from the kext's own firmware resource;
        # either way the probe needs this connection's buffer.
        if (submit_test or compute_test) and 'error' not in report.get('guc_bringup', {}):
            try:
                if guc_image is None:
                    requested, granted, count = (c.c_uint64 * 1)(6 * 4096), (c.c_uint64 * 1)(), c.c_uint32(1)
                    status = kit.IOConnectCallMethod(connection.value, 1, requested, 1, None, 0,
                                                     granted, c.byref(count), None, None)
                    if status: raise RuntimeError(f'Buffer allocation: 0x{status:08x}')
                kit.IOConnectMapMemory64.argtypes = [c.c_uint32, c.c_uint32, c.c_uint32,
                    c.POINTER(c.c_uint64), c.POINTER(c.c_uint64), c.c_uint32]
                kit.IOConnectMapMemory64.restype = c.c_uint32
                kit.IOConnectUnmapMemory64.argtypes = [c.c_uint32, c.c_uint32, c.c_uint32, c.c_uint64]
                kit.IOConnectUnmapMemory64.restype = c.c_uint32
                if submit_test: report['submit_test'] = submit_probe(kit, connection.value, task)
                if compute_test: report['compute_test'] = compute_probe(kit, connection.value, task, compute_test)
            except (OSError, RuntimeError, ValueError, ImportError) as exc:
                report['submit_test' if submit_test else 'compute_test'] = {'error': str(exc)}
        cursor = 0
        for _ in range(8):
            try: batch = decode_batch(call(3, TraceBatch(), (cursor,)))
            except (OSError, RuntimeError, ValueError) as exc:
                report['trace_error'] = str(exc)
                break
            report['trace'].extend(batch['records'])
            report['trace_overwritten'] = max(report['trace_overwritten'], batch['overwritten'])
            if not batch['records']: break
            cursor = batch['next_sequence'] - 1
        return report
    finally:
        if connection.value: kit.IOServiceClose(connection.value)
        if service: kit.IOObjectRelease(service)
        kit.IOObjectRelease(iterator.value)

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', required=True, type=Path)
    parser.add_argument('--memory-test', action='store_true', help='Test the private 4 KiB CPU buffer; never submit GPU work')
    parser.add_argument('--dma-test', action='store_true', help='Explicit 4 KiB IOKit DMA preparation probe; requires driver opt-in; never bind GPU memory')
    parser.add_argument('--guc-firmware', type=Path, help='lnl_guc_70.bin to hand to a --guc-load driver; runs the GuC bring-up once')
    parser.add_argument('--submit-test', action='store_true', help='After the GuC bring-up: run one store batch from the client buffer through LBSubmit (selector 4)')
    parser.add_argument('--compute-test', nargs='?', const='ccs', choices=('ccs', 'rcs'), help='After the GuC bring-up: run the own Xe2 kernel on the compute engine (ccs, LBSubmitCompute, default) or render engine (rcs, LBSubmit) and check its 64 results')
    parser.add_argument('--minutes', type=int, default=10, choices=range(1, 61))
    args = parser.parse_args()
    if sys.platform != 'darwin': raise SystemExit('Dieser Sammler benötigt natives macOS; hier wurde keine Geräteprobe ausgeführt.')
    report = {'schema': 1, 'synthetic': False, 'collector_platform': platform.machine(),
              'metal_execution_verified': False, 'firmware_secure_boot_verified': False}
    for name, option in [('macos_version', '-productVersion'), ('macos_build', '-buildVersion')]:
        status, data = command(['/usr/bin/sw_vers', option])
        if status == 0: report[name] = data.decode('utf-8', 'replace').strip()
    guc_image = args.guc_firmware.read_bytes() if args.guc_firmware else None
    try: report.update(collect_iokit(args.memory_test, args.dma_test, guc_image,
                                     args.submit_test, args.compute_test))
    except (OSError, RuntimeError, ValueError) as exc: report['iokit_error'] = str(exc)
    status, data = command(['/usr/sbin/ioreg', '-r', '-c', 'LunarBridgePCI', '-a'])
    if status == 0:
        try: report['registry'] = filtered_registry(plistlib.loads(data))
        except plistlib.InvalidFileException: report['registry'] = []
    status, data = command(['/usr/bin/log', 'show', '--last', f'{args.minutes}m', '--style', 'json',
                            '--predicate', 'eventMessage CONTAINS "[LunarBridge]"'])
    report['kernel_events'] = []
    if status == 0:
        try:
            entries = json.loads(data)
            report['kernel_events'] = parse_kernel_messages([r.get('eventMessage', '') for r in entries if isinstance(r, dict)])
        except (ValueError, TypeError): report['kernel_log_parse_failed'] = True
    else: report['kernel_log_status'] = status
    args.out.mkdir(parents=True, exist_ok=True)
    (args.out / 'diagnostics.json').write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8', newline='\n')
    (args.out / 'FEHLERBERICHT.md').write_text(markdown(report), encoding='utf-8', newline='\n')
    print('LunarBridge-Bericht gespeichert: ' + str(args.out))
    if not report.get('snapshot'): raise SystemExit(2)

if __name__ == '__main__': main()
