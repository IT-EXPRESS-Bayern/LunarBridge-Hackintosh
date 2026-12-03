# SPDX-License-Identifier: GPL-3.0-only
# Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
"""Check the GuC load-sequence port against the pinned Linux sources.

Run tools/fetch_references.py first. Register offsets, fields, the WOPCM
layout, the step order, timeouts and every status code are parsed from the
hash-pinned Intel MIT sources; the expected plan is rebuilt here from those
parsed facts and compared step by step with the compiled module. Firmware
images are synthetic CSS containers, never a real GuC binary. No MMIO, DMA,
upload or firmware start happens anywhere in this file.
"""
from __future__ import annotations

import argparse
import ctypes as c
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import struct
import unittest

ROOT = Path(__file__).resolve().parents[1]
DLL = None
LIBRARY_SHA = None


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


TOOL = load('compare_interfaces_for_guc', 'tools/compare_interfaces.py')
XE = 'linux-v6.17/drivers/gpu/drm/xe/'
CTL_DWORDS = 14
MAX_STEPS = 96
OK, BAD_INPUT, PLATFORM, RANGE, WOPCM, FIRMWARE, READBACK, DMA_TIMEOUT, FAILED, TIMEOUT, \
    NOT_AWAKE, IO, POLICY, CLOCK = range(14)
FW_MAGIC = 0x4C424657
WRITE, RMW, WRITE_VERIFY, POLL_CLEAR, POLL_STATUS = range(1, 6)
PENDING, READY, ERROR = range(3)
GGTT = 0x01000000
BAR = 16 * 1024 * 1024
SZ = {'K': 1024, 'M': 1024 * 1024}


class Input(c.Structure):
    _fields_ = [('firmwareGgtt', c.c_uint64), ('mappedBarBytes', c.c_uint64)] + [
        (n, c.c_uint32) for n in ('abi', 'structBytes', 'graphicsVerX100', 'wopcmSizeRegister',
                                  'wopcmOffsetRegister', 'reserved')] + [
        ('params', c.c_uint32 * CTL_DWORDS)]


class Step(c.Structure):
    _fields_ = [(n, c.c_uint32) for n in ('op', 'offset', 'value', 'mask', 'expected',
                                          'timeoutUs')]


class Plan(c.Structure):
    _fields_ = [(n, c.c_uint32) for n in (
        'abi', 'structBytes', 'graphicsVerX100', 'stepCount', 'rsaInMemory', 'wopcmPreLocked',
        'wopcmBase', 'wopcmSize', 'uploadBytes', 'shimControl', 'observedSteps',
        'requiredQualifications', 'hardwareProgrammed', 'firmwareRunning')] + [
        ('reserved', c.c_uint32 * 2), ('steps', Step * MAX_STEPS)]


class Status(c.Structure):
    _fields_ = [(n, c.c_uint32) for n in ('state', 'bootrom', 'ukernel', 'mia', 'auth',
                                          'inReset')] + [('reserved', c.c_uint32 * 2)]


class Run(c.Structure):
    _fields_ = [(n, c.c_uint32) for n in (
        'abi', 'structBytes', 'result', 'failedStep', 'stepsExecuted', 'observedCount', 'reads',
        'writes', 'polls', 'dmaDisabled', 'gpuExecuted', 'reserved')] + [
        ('observed', c.c_uint32 * 4), ('elapsedUs', c.c_uint32 * 4), ('status', Status)]


class Wake(c.Structure):
    _fields_ = [(n, c.c_uint32) for n in ('magic', 'references', 'owned', 'awake', 'unresolved',
                                          'reads', 'writes', 'polls', 'lastAck')] + [
        ('reserved', c.c_uint32 * 3)]


READ = c.CFUNCTYPE(c.c_bool, c.c_void_p, c.c_uint32, c.POINTER(c.c_uint32))
WRITE32 = c.CFUNCTYPE(c.c_bool, c.c_void_p, c.c_uint32, c.c_uint32)
SLEEP = c.CFUNCTYPE(c.c_bool, c.c_void_p, c.c_uint32)
NOW = c.CFUNCTYPE(c.c_uint64, c.c_void_p)


class RegisterIO(c.Structure):
    _fields_ = [('context', c.c_void_p), ('read32', READ), ('write32', WRITE32),
                ('sleepUs', SLEEP), ('nowUs', NOW)]


def bind_library(path):
    global DLL, LIBRARY_SHA
    source = Path(path).resolve(strict=True)
    LIBRARY_SHA = hashlib.sha256(source.read_bytes()).hexdigest()
    DLL = c.CDLL(str(source))
    u32p = c.POINTER(c.c_uint32)
    DLL.lb_guc_load_status.argtypes = [c.c_uint32, c.POINTER(Status)]
    DLL.lb_guc_load_plan.argtypes = [c.POINTER(Input), c.c_char_p, c.c_uint64,
                                     c.POINTER(Plan), c.c_uint32]
    DLL.lb_guc_load_evaluate.argtypes = [c.POINTER(Plan), u32p, u32p, c.c_uint32, u32p,
                                         c.POINTER(Status)]
    DLL.lb_guc_load_execute.argtypes = [c.POINTER(Plan), c.POINTER(Wake), c.POINTER(RegisterIO),
                                        c.POINTER(Run), c.c_uint32]
    for name in ('lb_guc_load_status', 'lb_guc_load_plan', 'lb_guc_load_evaluate',
                 'lb_guc_load_execute'):
        getattr(DLL, name).restype = c.c_uint32


def read(relative):
    return re.sub(r'\\\s*\n\s*', ' ', TOOL.read_reference(XE + relative))


def body(source, signature):
    match = re.search(re.escape(signature) + r'[^{]*\{(.*?)\n\}', source, re.S)
    if not match:
        raise AssertionError('function not found: ' + signature)
    return match.group(1)


def size_expression(text):
    return sum(int(n) * SZ[u] for n, u in re.findall(r'SZ_(\d+)([KM])', text))


class Pinned:
    """Every value the port depends on, parsed from the pinned sources."""

    def __init__(self):
        regs = read('regs/xe_guc_regs.h')
        gt = read('regs/xe_gt_regs.h')

        def reg(name, source=regs):
            m = re.search(r'#define\s+' + name + r'\s+XE_REG\((0x[0-9a-fA-F]+)', source)
            if not m:
                raise AssertionError('register not found: ' + name)
            return int(m.group(1), 16)

        def indexed(name):
            m = re.search(r'#define\s+' + name + r'\((\w)\)\s+XE_REG\((0x[0-9a-fA-F]+) \+ \(\1\) \* 4\)',
                          regs)
            return int(m.group(2), 16)

        def bit(name, source=regs):
            m = re.search(r'#define\s+' + name + r'\s+REG_BIT\((\d+)\)', source)
            if not m:
                raise AssertionError('bit not found: ' + name)
            return 1 << int(m.group(1))

        def mask(name):
            m = re.search(r'#define\s+' + name + r'\s+REG_GENMASK\((\w+),\s*(\w+)\)', regs)
            hi = int(m.group(1))
            lo = int(m.group(2)) if m.group(2).isdigit() else int(
                re.search(r'#define\s+' + m.group(2) + r'\s+(\d+)', regs).group(1))
            return ((1 << (hi + 1)) - 1) ^ ((1 << lo) - 1), lo

        def field(name, mask_name):
            m = re.search(r'#define\s+' + name + r'\s+REG_FIELD_PREP\(' + mask_name +
                          r',\s*(\w+)\)', regs)
            return int(m.group(1), 0) << mask(mask_name)[1]

        self.reg = {n: reg(n) for n in (
            'GUC_STATUS', 'GUC_WOPCM_SIZE', 'GUC_SHIM_CONTROL', 'DMA_ADDR_0_LOW', 'DMA_ADDR_0_HIGH',
            'DMA_ADDR_1_LOW', 'DMA_ADDR_1_HIGH', 'DMA_COPY_SIZE', 'DMA_CTRL', 'DMA_GUC_WOPCM_OFFSET',
            'GT_PM_CONFIG')}
        self.reg['PMINTRMSK'] = reg('PMINTRMSK', gt)
        self.arat = bit('ARAT_EXPIRED_INTRMSK', gt)
        self.soft_scratch = indexed('SOFT_SCRATCH')
        self.rsa_scratch = indexed('UOS_RSA_SCRATCH')
        self.rsa_count = int(re.search(r'#define\s+UOS_RSA_SCRATCH_COUNT\s+(\d+)', regs).group(1))
        self.bits = {n: bit(n) for n in (
            'GUC_WOPCM_SIZE_LOCKED', 'GUC_WOPCM_OFFSET_VALID', 'START_DMA', 'UOS_MOVE',
            'GT_DOORBELL_ENABLE', 'GS_MIA_IN_RESET')}
        self.wopcm_size_mask = mask('GUC_WOPCM_SIZE_MASK')[0]
        self.wopcm_offset_mask, self.wopcm_offset_shift = mask('GUC_WOPCM_OFFSET_MASK')
        self.mocs_mask, self.mocs_shift = mask('GUC_MOCS_INDEX_MASK')
        self.space_wopcm = field('DMA_ADDRESS_SPACE_WOPCM', 'DMA_ADDR_SPACE_MASK')
        self.space_ggtt = field('DMA_ADDRESS_SPACE_GGTT', 'DMA_ADDR_SPACE_MASK')
        self.uk_mask, self.uk_shift = mask('GS_UKERNEL_MASK')
        self.br_mask, self.br_shift = mask('GS_BOOTROM_MASK')
        self.mia_mask, self.mia_shift = mask('GS_MIA_MASK')
        self.auth_mask, self.auth_shift = mask('GS_AUTH_STATUS_MASK')

        guc = read('xe_guc.c')
        prepare = body(guc, 'static void guc_prepare_xfer(struct xe_guc *guc)')
        base_flags = re.search(r'u32 shim_flags = ([^;]+);', prepare).group(1)
        self.shim_names = [n.strip() for n in base_flags.split('|')]
        self.shim = 0
        for name in self.shim_names:
            self.shim |= bit(name)
        self.shim_xe2_mocs = 'GRAPHICS_VER(xe) >= 20' in prepare and \
            'REG_FIELD_PREP(GUC_MOCS_INDEX_MASK, gt->mocs.uc_index)' in prepare
        self.prepare_order = re.findall(r'xe_mmio_(write32|rmw32)\(mmio, (\w+)', prepare)
        params = body(guc, 'static void guc_write_params(struct xe_guc *guc)')
        self.params_first_zero = 'SOFT_SCRATCH(0), 0)' in params and \
            'SOFT_SCRATCH(1 + i), guc->params[i]' in params
        upload = body(guc, 'static int __xe_guc_upload(struct xe_guc *guc)')
        self.upload_order = re.findall(r'(guc_write_params|guc_prepare_xfer|guc_xfer_rsa|'
                                       r'xe_uc_fw_upload|guc_wait_ucode)\(', upload)
        self.ucode_offset = int(re.search(r'xe_uc_fw_upload\(&guc->fw, (0x[0-9a-f]+), UOS_MOVE\)',
                                          upload).group(1), 16)
        rsa = body(guc, 'static int guc_xfer_rsa(struct xe_guc *guc)')
        self.rsa_mmio_max = int(re.search(r'rsa_size > (\d+)', rsa).group(1))
        self.retry_limit_s = int(re.search(r'#else\s+#define GUC_LOAD_RETRY_LIMIT\s+(\d+)',
                                           guc).group(1))
        done = body(guc, 'static int guc_load_done(u32 status)')
        errors = read('abi/guc_errors_abi.h')
        values = {n: int(v, 16) for n, v in re.findall(r'(XE_(?:GUC_LOAD|BOOTROM)_STATUS_\w+)\s*=\s*'
                                                        r'(0x[0-9A-Fa-f]+)', errors)}
        uk_switch, br_switch = done.split('switch (br_val)')
        self.ready = values[re.search(r'case (\w+):\s*return 1;', uk_switch).group(1)]
        self.uk_errors = {values[n] for n in re.findall(r'case (XE_GUC_LOAD_STATUS_\w+):', uk_switch)
                          } - {self.ready}
        self.br_errors = {values[n] for n in re.findall(r'case (XE_BOOTROM_STATUS_\w+):', br_switch)}

        fw = read('xe_uc_fw.c')
        xfer = body(fw, 'static int uc_fw_xfer(struct xe_uc_fw *uc_fw, u32 offset, u32 dma_flags)')
        self.xfer_order = re.findall(r'xe_mmio_(write32|wait32)\(mmio, (\w+)', xfer)
        self.dma_timeout_us = int(re.search(r'xe_mmio_wait32\(mmio, DMA_CTRL, START_DMA, 0, (\d+)',
                                            xfer).group(1))
        self.css_bytes = 128

        fwif = read('xe_guc_fwif.h')
        self.ctl_dwords = int(re.search(r'#define GUC_CTL_MAX_DWORDS\s+(\d+)', fwif).group(1))
        mocs = read('xe_mocs.c')
        lnl = re.search(r'case XE_LUNARLAKE:.*?info->uc_index = (\d+);', mocs, re.S)
        self.uc_index = int(lnl.group(1))

        wop = read('xe_wopcm.c')

        def define(name):
            return size_expression(re.search(r'#define\s+' + name + r'\s+\(?([^\n]+)', wop).group(1))
        self.wopcm_size = define('WOPCM_SIZE')
        self.wopcm_max = define('MAX_WOPCM_SIZE')
        self.wopcm_reserved = define('WOPCM_RESERVED_SIZE')
        self.guc_reserved = define('GUC_WOPCM_RESERVED')
        self.guc_stack = define('GUC_WOPCM_STACK_RESERVED')
        self.ctx_reserved = define('WOPCM_HW_CTX_RESERVED')
        size_fn = body(wop, 'u32 xe_wopcm_size(struct xe_device *xe)')
        self.lnl_uses_default_wopcm = 'IS_DGFX(xe) ? DGFX_WOPCM_SIZE' in size_fn and \
            'XE_METEORLAKE ? MTL_WOPCM_SIZE' in size_fn

    def wopcm(self):
        align = 1 << self.wopcm_offset_shift
        base = (self.wopcm_reserved + align - 1) // align * align
        size = (self.wopcm_size - self.ctx_reserved - base) & self.wopcm_size_mask
        return base, size

    def classify(self, status):
        uk = (status & self.uk_mask) >> self.uk_shift
        br = (status & self.br_mask) >> self.br_shift
        if uk == self.ready:
            return READY
        return ERROR if uk in self.uk_errors or br in self.br_errors else PENDING


PINNED = None


def pinned():
    global PINNED
    if PINNED is None:
        PINNED = Pinned()
    return PINNED


def firmware(key_dw=96, ucode_bytes=64 * 1024, release=0x462D02):
    header_dw = 32 + key_dw + key_dw + 1
    size_dw = header_dw + ucode_bytes // 4
    css = [0] * 32
    css[0], css[1], css[4], css[6] = 0x4, header_dw, 0x8086, size_dw
    css[7], css[8], css[9], css[16], css[17] = key_dw, key_dw, 1, release, 0x010802
    ucode = bytes((i * 7) & 0xFF for i in range(ucode_bytes))
    rsa = bytes((i * 13 + 5) & 0xFF for i in range(key_dw * 4))
    return struct.pack('<32I', *css) + ucode + rsa


def plan_input(**overrides):
    value = Input()
    value.abi, value.structBytes, value.graphicsVerX100 = 1, c.sizeof(Input), 2004
    value.firmwareGgtt, value.mappedBarBytes = GGTT, BAR
    for i in range(CTL_DWORDS):
        value.params[i] = 0x1000 + i
    for key, item in overrides.items():
        setattr(value, key, item)
    return value


def build(image=None, **overrides):
    image = firmware() if image is None else image
    plan = Plan()
    status = DLL.lb_guc_load_plan(c.byref(plan_input(**overrides)), image, len(image),
                                  c.byref(plan), c.sizeof(Plan))
    return status, plan


def masked_enable(bits):
    return (bits << 16) | bits


def expected_steps(image, wopcm_locked=False, base=None, size=None):
    p = pinned()
    r, b = p.reg, p.bits
    if base is None:
        base, size = p.wopcm()
    steps = []
    if not wopcm_locked:
        steps += [(WRITE_VERIFY, r['GUC_WOPCM_SIZE'], size,
                   p.wopcm_size_mask | b['GUC_WOPCM_SIZE_LOCKED'], size | b['GUC_WOPCM_SIZE_LOCKED']),
                  (WRITE_VERIFY, r['DMA_GUC_WOPCM_OFFSET'], base,
                   p.wopcm_offset_mask | b['GUC_WOPCM_OFFSET_VALID'],
                   base | b['GUC_WOPCM_OFFSET_VALID'])]
    steps.append((WRITE, p.soft_scratch, 0, 0, 0))
    steps += [(WRITE, p.soft_scratch + 4 * (1 + i), 0x1000 + i, 0, 0) for i in range(p.ctl_dwords)]
    steps += [(WRITE, r['GUC_SHIM_CONTROL'], p.shim | (p.uc_index << p.mocs_shift), 0, 0),
              (WRITE, r['GT_PM_CONFIG'], b['GT_DOORBELL_ENABLE'], 0, 0),
              (RMW, r['PMINTRMSK'], 0, p.arat, 0)]
    css = struct.unpack_from('<32I', image)
    ucode = (css[6] - css[1]) * 4
    rsa_offset, rsa_bytes = p.css_bytes + ucode, css[7] * 4
    if rsa_bytes > p.rsa_mmio_max:
        steps.append((WRITE, p.rsa_scratch, GGTT + rsa_offset, 0, 0))
    else:
        words = struct.unpack_from('<%dI' % p.rsa_count, image, rsa_offset)
        steps += [(WRITE, p.rsa_scratch + 4 * i, w, 0, 0) for i, w in enumerate(words)]
    steps += [(WRITE, r['DMA_ADDR_0_LOW'], GGTT, 0, 0),
              (WRITE, r['DMA_ADDR_0_HIGH'], p.space_ggtt, 0, 0),
              (WRITE, r['DMA_ADDR_1_LOW'], p.ucode_offset, 0, 0),
              (WRITE, r['DMA_ADDR_1_HIGH'], p.space_wopcm, 0, 0),
              (WRITE, r['DMA_COPY_SIZE'], p.css_bytes + ucode, 0, 0),
              (WRITE, r['DMA_CTRL'], masked_enable(b['UOS_MOVE'] | b['START_DMA']), 0, 0),
              (POLL_CLEAR, r['DMA_CTRL'], 0, b['START_DMA'], 0),
              (WRITE, r['DMA_CTRL'], b['UOS_MOVE'] << 16, 0, 0),
              (POLL_STATUS, r['GUC_STATUS'], 0, p.uk_mask | p.br_mask, 0)]
    return steps


def actual_steps(plan):
    return [(s.op, s.offset, s.value, s.mask, s.expected) for s in plan.steps[:plan.stepCount]]


def evaluate(plan, observed, elapsed=None):
    count = len(observed)
    values = (c.c_uint32 * max(count, 1))(*observed)
    times = (c.c_uint32 * max(count, 1))(*(elapsed or [10] * count))
    failed, status = c.c_uint32(), Status()
    result = DLL.lb_guc_load_evaluate(c.byref(plan), values, times, count, c.byref(failed),
                                      c.byref(status))
    return result, failed.value, status


def good_observations(plan):
    p = pinned()
    out = [plan.steps[i].expected for i in range(plan.stepCount)
           if plan.steps[i].op == WRITE_VERIFY]
    return out + [0, p.ready << p.uk_shift]


class PinnedFacts(unittest.TestCase):
    def test_load_order_matches_the_upstream_functions(self):
        p = pinned()
        self.assertEqual(p.upload_order, ['guc_write_params', 'guc_prepare_xfer', 'guc_xfer_rsa',
                                          'xe_uc_fw_upload', 'guc_wait_ucode'])
        self.assertTrue(p.params_first_zero)
        self.assertEqual(p.prepare_order, [('write32', 'GUC_SHIM_CONTROL'),
                                           ('write32', 'GT_PM_CONFIG'), ('rmw32', 'PMINTRMSK')])
        self.assertEqual([r for _, r in p.xfer_order],
                         ['DMA_ADDR_0_LOW', 'DMA_ADDR_0_HIGH', 'DMA_ADDR_1_LOW', 'DMA_ADDR_1_HIGH',
                          'DMA_COPY_SIZE', 'DMA_CTRL', 'DMA_CTRL', 'DMA_CTRL'])
        self.assertEqual((p.ucode_offset, p.dma_timeout_us, p.retry_limit_s), (0x2000, 100000, 3))
        self.assertEqual((p.ctl_dwords, p.rsa_count, p.rsa_mmio_max, p.uc_index), (14, 64, 256, 3))

    def test_wopcm_partition_for_an_integrated_lunar_lake(self):
        p = pinned()
        self.assertTrue(p.lnl_uses_default_wopcm)
        self.assertEqual((p.wopcm_size, p.wopcm_max), (2 << 20, 8 << 20))
        status, plan = build()
        self.assertEqual(status, OK)
        self.assertEqual((plan.wopcmBase, plan.wopcmSize), p.wopcm())
        self.assertEqual(plan.wopcmBase, 16 * 1024)
        self.assertEqual(plan.wopcmPreLocked, 0)

    def test_shim_control_for_xe2(self):
        p = pinned()
        self.assertTrue(p.shim_xe2_mocs)
        self.assertEqual(p.shim_names, ['GUC_ENABLE_READ_CACHE_LOGIC',
                                        'GUC_ENABLE_READ_CACHE_FOR_SRAM_DATA',
                                        'GUC_ENABLE_READ_CACHE_FOR_WOPCM_DATA',
                                        'GUC_ENABLE_MIA_CLOCK_GATING'])
        status, plan = build()
        self.assertEqual(status, OK)
        self.assertEqual(plan.shimControl, p.shim | (p.uc_index << p.mocs_shift))
        self.assertEqual(plan.shimControl & p.mocs_mask, 3 << p.mocs_shift)


class PlanShape(unittest.TestCase):
    def test_rsa_in_memory_plan_is_the_pinned_sequence(self):
        image = firmware(key_dw=96)
        status, plan = build(image)
        self.assertEqual(status, OK)
        self.assertEqual(plan.rsaInMemory, 1)
        self.assertEqual(actual_steps(plan), expected_steps(image))
        self.assertEqual(plan.observedSteps, 4)
        self.assertEqual((plan.hardwareProgrammed, plan.firmwareRunning), (0, 0))
        self.assertEqual(plan.requiredQualifications, 0x3F)
        p = pinned()
        polls = [s for s in plan.steps[:plan.stepCount] if s.op in (POLL_CLEAR, POLL_STATUS)]
        self.assertEqual([s.timeoutUs for s in polls], [p.dma_timeout_us, p.retry_limit_s * 10 ** 6])

    def test_rsa_in_scratch_registers_copies_all_64_dwords(self):
        image = firmware(key_dw=64)
        status, plan = build(image)
        self.assertEqual(status, OK)
        self.assertEqual(plan.rsaInMemory, 0)
        self.assertEqual(actual_steps(plan), expected_steps(image))
        self.assertLessEqual(plan.stepCount, MAX_STEPS)

    def test_locked_wopcm_is_kept_and_checked_against_the_maximum(self):
        p = pinned()
        base, size = 0x40000, 0x100000
        image = firmware()
        status, plan = build(image, wopcmSizeRegister=size | 1, wopcmOffsetRegister=base | 1)
        self.assertEqual(status, OK)
        self.assertEqual((plan.wopcmPreLocked, plan.wopcmBase, plan.wopcmSize), (1, base, size))
        self.assertEqual(actual_steps(plan), expected_steps(image, True, base, size))
        self.assertEqual(plan.observedSteps, 2)
        # Locked but too small for the upload plus reserved stack.
        tiny = (p.css_bytes + 64 * 1024 + p.guc_reserved + p.guc_stack - 4096) & p.wopcm_size_mask
        self.assertEqual(build(image, wopcmSizeRegister=tiny | 1,
                               wopcmOffsetRegister=base | 1)[0], WOPCM)

    def test_refusals_leave_the_output_untouched(self):
        cases = [
            ({'graphicsVerX100': 2001}, PLATFORM), ({'mappedBarBytes': 0x138000}, RANGE),
            ({'firmwareGgtt': GGTT + 0x800}, RANGE), ({'firmwareGgtt': 0x400000}, RANGE),
            ({'firmwareGgtt': 0xFEDFF000}, RANGE), ({'wopcmSizeRegister': 0x100001}, WOPCM),
            ({'wopcmOffsetRegister': 0x40001}, WOPCM), ({'abi': 2}, BAD_INPUT),
            ({'reserved': 1}, BAD_INPUT)]
        for overrides, expected in cases:
            with self.subTest(overrides):
                plan = Plan()
                plan.stepCount = 0xABCD
                image = firmware()
                status = DLL.lb_guc_load_plan(c.byref(plan_input(**overrides)), image, len(image),
                                              c.byref(plan), c.sizeof(Plan))
                self.assertEqual(status, expected)
                self.assertEqual(plan.stepCount, 0xABCD)
        for image in (firmware(key_dw=32), firmware(release=0x450000), b'\0' * 64):
            self.assertEqual(build(image)[0], FIRMWARE)
        # An upload too large for the 2 MiB partition.
        self.assertEqual(build(firmware(ucode_bytes=2 * 1024 * 1024))[0], WOPCM)


class StatusAndEvaluation(unittest.TestCase):
    def test_every_status_code_classifies_like_guc_load_done(self):
        p = pinned()
        self.assertEqual(p.ready, 0xF0)
        self.assertIn(0x50, p.br_errors)
        for uk in range(256):
            for br in range(128):
                value = (uk << p.uk_shift) | (br << p.br_shift)
                out = Status()
                self.assertEqual(DLL.lb_guc_load_status(value, c.byref(out)), OK)
                self.assertEqual(out.state, p.classify(value), hex(value))
                self.assertEqual((out.ukernel, out.bootrom), (uk, br))

    def test_status_fields_decode(self):
        p = pinned()
        value = (2 << p.auth_shift) | (4 << p.mia_shift) | (0x76 << p.br_shift) | p.bits['GS_MIA_IN_RESET']
        out = Status()
        DLL.lb_guc_load_status(value, c.byref(out))
        self.assertEqual((out.auth, out.mia, out.bootrom, out.inReset, out.state),
                         (2, 4, 0x76, 1, PENDING))

    def test_a_clean_run_is_accepted(self):
        _, plan = build()
        result, failed, status = evaluate(plan, good_observations(plan))
        self.assertEqual((result, failed, status.state), (OK, 0xFFFFFFFF, READY))

    def test_each_failure_names_its_step(self):
        p = pinned()
        _, plan = build()
        good = good_observations(plan)
        index = [i for i in range(plan.stepCount) if plan.steps[i].op >= WRITE_VERIFY]
        cases = [
            (0, good[0] & ~1, None, READBACK),
            (1, good[1] & ~p.bits['GUC_WOPCM_OFFSET_VALID'], None, READBACK),
            (2, p.bits['START_DMA'], None, DMA_TIMEOUT),
            (2, 0, p.dma_timeout_us + 1, DMA_TIMEOUT),
            (3, 0x50 << p.br_shift, None, FAILED),
            (3, 0x70 << p.uk_shift, None, FAILED),
            (3, 0x40 << p.uk_shift, None, TIMEOUT)]
        for position, value, elapsed, expected in cases:
            with self.subTest(position=position, value=hex(value)):
                observed = list(good)
                observed[position] = value
                times = [10] * len(good)
                if elapsed is not None:
                    times[position] = elapsed
                result, failed, _ = evaluate(plan, observed, times)
                self.assertEqual((result, failed), (expected, index[position]))

    def test_evaluation_refuses_a_wrong_count_or_a_tampered_plan(self):
        _, plan = build()
        self.assertEqual(evaluate(plan, good_observations(plan)[:-1])[0], BAD_INPUT)
        plan.hardwareProgrammed = 1
        self.assertEqual(evaluate(plan, good_observations(plan))[0], BAD_INPUT)
        _, plan = build()
        plan.steps[plan.stepCount - 1].op = WRITE
        self.assertEqual(evaluate(plan, good_observations(plan))[0], BAD_INPUT)


class FakeGt:
    """A synthetic GT: latching WOPCM registers, a masked DMA_CTRL that finishes
    after a few polls, and a scripted GUC_STATUS. Every access is logged."""

    def __init__(self, dma_polls=3, statuses=None, ignore_wopcm=False):
        p = pinned()
        self.p, self.regs, self.log, self.clock = p, {p.reg['PMINTRMSK']: 0x3FF}, [], 0
        self.dma_polls, self.dma_left = dma_polls, None
        self.statuses = list(statuses if statuses is not None else
                             [0x10 << p.uk_shift, p.ready << p.uk_shift])
        self.ignore_wopcm = ignore_wopcm
        self.fail_read = self.fail_write = None
        self.backwards = False
        self.io = RegisterIO(1, READ(self.read), WRITE32(self.write), SLEEP(self.sleep),
                             NOW(self.now))

    def read(self, _, offset, value):
        p = self.p
        self.log.append(('r', offset))
        self.clock += 1
        if offset == self.fail_read:
            return False
        if offset == p.reg['DMA_CTRL'] and self.dma_left is not None:
            if self.dma_left == 0:
                self.regs[offset] &= ~p.bits['START_DMA']
            else:
                self.dma_left -= 1
        if offset == p.reg['GUC_STATUS']:
            value[0] = self.statuses.pop(0) if len(self.statuses) > 1 else self.statuses[0]
            return True
        value[0] = self.regs.get(offset, 0)
        return True

    def write(self, _, offset, value):
        p = self.p
        self.log.append(('w', offset, value))
        if offset == self.fail_write:
            return False
        if offset == p.reg['GUC_WOPCM_SIZE']:
            if not self.ignore_wopcm:
                self.regs[offset] = value | p.bits['GUC_WOPCM_SIZE_LOCKED']
        elif offset == p.reg['DMA_GUC_WOPCM_OFFSET']:
            self.regs[offset] = value | p.bits['GUC_WOPCM_OFFSET_VALID']
        elif offset == p.reg['DMA_CTRL']:
            mask = value >> 16
            current = self.regs.get(offset, 0)
            self.regs[offset] = (current & ~mask) | (value & mask & 0xFFFF)
            if value & mask & p.bits['START_DMA'] and self.dma_polls is not None:
                self.dma_left = self.dma_polls
        else:
            self.regs[offset] = value
        return True

    def sleep(self, _, us):
        self.clock += us
        return True

    def now(self, _):
        if self.backwards:
            self.clock -= 5
        return self.clock

    def writes(self):
        return [(entry[1], entry[2]) for entry in self.log if entry[0] == 'w']


def held():
    return Wake(FW_MAGIC, 1, 1, 1, 0)


def execute(plan, gt, wake=None):
    run = Run()
    result = DLL.lb_guc_load_execute(c.byref(plan), c.byref(wake or held()), c.byref(gt.io),
                                     c.byref(run), c.sizeof(Run))
    return result, run


class Executor(unittest.TestCase):
    def expected_writes(self, plan, gt_initial):
        out = []
        for s in plan.steps[:plan.stepCount]:
            if s.op in (WRITE, WRITE_VERIFY):
                out.append((s.offset, s.value))
            elif s.op == RMW:
                out.append((s.offset, (gt_initial[s.offset] & ~s.mask) | s.value))
        return out

    def test_a_full_run_writes_the_plan_and_agrees_with_the_evaluator(self):
        for key_dw in (96, 64):
            with self.subTest(key_dw=key_dw):
                _, plan = build(firmware(key_dw=key_dw))
                gt = FakeGt()
                initial = dict(gt.regs)
                result, run = execute(plan, gt)
                self.assertEqual((result, run.result, run.failedStep), (OK, OK, 0xFFFFFFFF))
                self.assertEqual(gt.writes(), self.expected_writes(plan, initial))
                self.assertEqual((run.stepsExecuted, run.observedCount), (plan.stepCount, 4))
                self.assertEqual((run.dmaDisabled, run.gpuExecuted, run.status.state), (1, 0, READY))
                self.assertEqual(run.writes, len(gt.writes()))
                self.assertEqual(evaluate(plan, list(run.observed), list(run.elapsedUs))[0], OK)
                self.assertEqual(gt.regs[pinned().reg['DMA_CTRL']], 0)

    def test_without_a_held_wake_nothing_is_touched(self):
        _, plan = build()
        for wake in (Wake(), Wake(FW_MAGIC, 0, 0, 0, 0), Wake(FW_MAGIC, 1, 1, 1, 1),
                     Wake(FW_MAGIC, 1, 1, 0, 0), Wake(0x1234, 1, 1, 1, 0)):
            gt = FakeGt()
            run = Run()
            run.reads = 77
            self.assertEqual(DLL.lb_guc_load_execute(c.byref(plan), c.byref(wake), c.byref(gt.io),
                                                     c.byref(run), c.sizeof(Run)), NOT_AWAKE)
            self.assertEqual((gt.log, run.reads), ([], 77))

    def test_an_offset_outside_the_guc_load_set_is_refused_before_any_access(self):
        for index, offset in ((5, 0xA188), (5, 0x4800), (0, 0xC051)):
            _, plan = build()
            plan.steps[index].offset = offset
            gt = FakeGt()
            self.assertEqual(execute(plan, gt)[0], POLICY)
            self.assertEqual(gt.log, [])
        _, plan = build()
        plan.steps[plan.stepCount - 1].offset = pinned().reg['DMA_CTRL']
        self.assertEqual(execute(plan, FakeGt())[0], POLICY)

    def test_a_wopcm_that_does_not_latch_stops_the_run(self):
        _, plan = build()
        gt = FakeGt(ignore_wopcm=True)
        result, run = execute(plan, gt)
        self.assertEqual((result, run.failedStep, run.stepsExecuted), (READBACK, 0, 1))
        self.assertEqual(len(gt.writes()), 1)

    def test_a_dma_that_never_finishes_still_clears_uos_move(self):
        p = pinned()
        _, plan = build()
        gt = FakeGt(dma_polls=None)
        result, run = execute(plan, gt)
        poll = next(i for i in range(plan.stepCount) if plan.steps[i].op == POLL_CLEAR)
        self.assertEqual((result, run.failedStep, run.dmaDisabled), (DMA_TIMEOUT, poll, 1))
        self.assertGreaterEqual(run.elapsedUs[run.observedCount - 1], p.dma_timeout_us)
        self.assertEqual(gt.writes()[-1], (p.reg['DMA_CTRL'], p.bits['UOS_MOVE'] << 16))
        self.assertNotIn(('r', p.reg['GUC_STATUS']), gt.log)
        self.assertLessEqual(run.polls, p.dma_timeout_us // 1000 + 2)

    def test_status_failure_and_timeout(self):
        p = pinned()
        _, plan = build()
        result, run = execute(plan, FakeGt(statuses=[0x20 << p.uk_shift, 0x50 << p.br_shift]))
        self.assertEqual((result, run.status.state, run.status.bootrom), (FAILED, ERROR, 0x50))
        result, run = execute(plan, FakeGt(statuses=[0x40 << p.uk_shift]))
        self.assertEqual((result, run.status.state), (TIMEOUT, PENDING))
        self.assertGreaterEqual(run.elapsedUs[3], p.retry_limit_s * 10 ** 6)
        self.assertLessEqual(run.polls, p.retry_limit_s * 1000 + 2 + 10)

    def test_io_failures_and_a_bad_clock_stop_at_their_step(self):
        p = pinned()
        _, plan = build()
        gt = FakeGt()
        gt.fail_write = p.reg['GUC_SHIM_CONTROL']
        result, run = execute(plan, gt)
        shim = next(i for i in range(plan.stepCount) if plan.steps[i].offset == p.reg['GUC_SHIM_CONTROL'])
        self.assertEqual((result, run.failedStep), (IO, shim))
        gt = FakeGt()
        gt.fail_read = p.reg['PMINTRMSK']
        self.assertEqual(execute(plan, gt)[0], IO)
        gt = FakeGt()
        gt.regs[p.reg['PMINTRMSK']] = 0xFFFFFFFF
        self.assertEqual(execute(plan, gt)[0], IO)
        gt = FakeGt(statuses=[0xFFFFFFFF])
        self.assertEqual(execute(plan, gt)[0], IO)
        gt = FakeGt()
        gt.backwards = True
        self.assertEqual(execute(plan, gt)[0], CLOCK)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('library', type=Path, help='Compiled library with the ported modules')
    parser.add_argument('--report', type=Path, help='Write a JSON evidence record')
    arguments = parser.parse_args()
    bind_library(arguments.library)
    suite = unittest.defaultTestLoader.loadTestsFromModule(__import__('__main__'))
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    if arguments.report:
        arguments.report.write_text(json.dumps({
            'library_sha256': LIBRARY_SHA, 'tests_run': result.testsRun,
            'failures': len(result.failures), 'errors': len(result.errors),
            'scope': 'GuC load sequence as an ordered CPU plan, checked against the pinned '
                     'Intel MIT sources; synthetic CSS images, no MMIO, DMA or firmware start',
            'guc_loaded': False, 'firmware_authenticated': False,
            'gpu_execution_implemented': False,
        }, indent=2) + '\n', encoding='utf-8')
    raise SystemExit(0 if result.wasSuccessful() else 1)


if __name__ == '__main__':
    main()
