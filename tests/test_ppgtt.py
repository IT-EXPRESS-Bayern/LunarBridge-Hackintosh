# SPDX-License-Identifier: GPL-3.0-only
# Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
"""Check the Xe2 PPGTT tree builder against the pinned Linux sources.

Run tools/fetch_references.py first. Level count, VA width, entry bits and the
directory PAT index are parsed from the hash-pinned Intel MIT sources. Every
tree is read back twice: by the compiled walker and by an independent Python
walker that decodes the raw table bytes with the parsed bit positions only.
No MMIO, DMA mapping, TLB invalidation or GPU access happens in this file.
"""
from __future__ import annotations

import argparse
import ctypes as c
import hashlib
import importlib.util
import json
from pathlib import Path
import random
import re
import unittest

ROOT = Path(__file__).resolve().parents[1]
DLL = None
LIBRARY_SHA = None


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


PORT = load('arc_port_suite', 'tests/test_arc_port.py')
TOOL = PORT.TOOL
XE = 'linux-v6.17/drivers/gpu/drm/xe/'

PAGE = 4096
ENTRIES = 512
MAX_TABLES = 64
FREE = 0xFF
DMA_LIMIT = 1 << 46
VM_OK, VM_INPUT, VM_ALIGNMENT, VM_RANGE, VM_CAPACITY, VM_OWNER, VM_NOT_FOUND, \
    VM_CORRUPT = range(8)
BUSY, EXHAUSTED, NOT_MAPPED, LEAF_BITS, ALIASING = range(8, 13)
OWNER = 7


class Tree(c.Structure):
    _fields_ = [(n, c.c_uint32) for n in (
        'abi', 'structBytes', 'rootLevel', 'tableCount', 'tablesUsed', 'leafCount',
        'directoryPat', 'requiredQualifications')] + [
        ('rootDmaAddress', c.c_uint64), ('rootEntry', c.c_uint64),
        ('hardwareBound', c.c_uint32), ('tlbInvalidated', c.c_uint32),
        ('reserved', c.c_uint32 * 2), ('tableDma', c.c_uint64 * MAX_TABLES),
        ('tableLevel', c.c_uint8 * MAX_TABLES)]


class Report(c.Structure):
    _fields_ = [(n, c.c_uint32) for n in (
        'tablesReached', 'leaves', 'firstBadTable', 'firstBadSlot')] + [
        ('tablesPerLevel', c.c_uint32 * 5), ('reserved', c.c_uint32 * 3)]


class Mapping(c.Structure):
    _fields_ = [(n, c.c_uint64) for n in ('token', 'gpuAddress', 'bytes')] + [
        (n, c.c_uint32) for n in ('owner', 'patIndex', 'writable', 'reserved')]


class Arena(c.Structure):
    _fields_ = [(n, c.c_uint64) for n in ('begin', 'end', 'nextToken', 'reservedBytes')] + [
        ('owner', c.c_uint32), ('count', c.c_uint32), ('reserved', c.c_uint32 * 2),
        ('mappings', Mapping * 32)]


class Segment(c.Structure):
    _fields_ = [('address', c.c_uint64), ('bytes', c.c_uint64)]


def bind_library(path):
    global DLL, LIBRARY_SHA
    source = Path(path).resolve(strict=True)
    LIBRARY_SHA = hashlib.sha256(source.read_bytes()).hexdigest()
    DLL = c.CDLL(str(source))
    PORT.bind_library(source)
    u64p = c.POINTER(c.c_uint64)
    DLL.lb_ppgtt_init.argtypes = [c.POINTER(Tree), c.c_uint32, u64p, c.c_uint32, u64p, c.c_uint64]
    DLL.lb_ppgtt_bind.argtypes = [c.POINTER(Tree), u64p, c.c_uint64, c.c_uint64, u64p, c.c_uint32]
    DLL.lb_ppgtt_translate.argtypes = [c.POINTER(Tree), u64p, c.c_uint64, c.c_uint64, u64p, u64p]
    DLL.lb_ppgtt_verify.argtypes = [c.POINTER(Tree), u64p, c.c_uint64, c.POINTER(Report),
                                    c.c_uint32]
    DLL.lb_vm_init.argtypes = [c.POINTER(Arena), c.c_uint32, c.c_uint64, c.c_uint64]
    DLL.lb_vm_reserve.argtypes = [c.POINTER(Arena), c.c_uint32, c.c_uint64, c.c_uint32,
                                  c.c_uint32, c.POINTER(Mapping)]
    DLL.lb_vm_stage_ptes.argtypes = [c.POINTER(Arena), c.c_uint32, c.c_uint64,
                                     c.POINTER(Segment), c.c_uint32, u64p, c.c_uint32]
    DLL.lb_xe2_page_indices.argtypes = [c.c_uint64, c.POINTER(c.c_uint32)]
    for name in ('lb_ppgtt_init', 'lb_ppgtt_bind', 'lb_ppgtt_translate', 'lb_ppgtt_verify',
                 'lb_vm_init', 'lb_vm_reserve', 'lb_vm_stage_ptes', 'lb_xe2_page_indices'):
        getattr(DLL, name).restype = c.c_uint32


def bit(source, name):
    match = re.search(r'#define\s+' + name + r'\s+BIT_ULL\((\d+)\)', source)
    if not match:
        raise AssertionError('BIT_ULL not found: ' + name)
    return 1 << int(match.group(1))


class PinnedPageTableSource:
    """Page-table facts parsed from the pinned xe_pci.c, xe_vm.c, xe_pt.c and xe_gtt_defs.h."""

    def __init__(self):
        pci = PORT.joined(TOOL.read_reference(XE + 'xe_pci.c'))
        features = re.search(r'#define XE2_GFX_FEATURES(.*?)\.hw_engine_mask', pci, re.S)
        lnl = re.search(r'\{\s*2004,\s*"Xe2_LPG",\s*&(\w+)\s*\}', pci)
        if not features or not lnl:
            raise AssertionError('Xe2 graphics descriptor not found')
        self.lnl_descriptor = lnl.group(1)
        self.descriptor_uses_features = re.search(
            r'static const struct xe_graphics_desc ' + lnl.group(1) + r'\s*=\s*\{\s*XE2_GFX_FEATURES',
            pci) is not None
        self.va_bits = int(re.search(r'\.va_bits\s*=\s*(\d+)', features.group(1)).group(1))
        self.max_level = int(re.search(r'\.vm_max_level\s*=\s*(\d+)', features.group(1)).group(1))
        defs = TOOL.read_reference(XE + 'regs/xe_gtt_defs.h')
        self.present = bit(defs, 'XE_PAGE_PRESENT')
        self.rw = bit(defs, 'XE_PAGE_RW')
        self.pat = [bit(defs, 'XE_PPGTT_PTE_PAT0'), bit(defs, 'XE_PPGTT_PTE_PAT1'),
                    bit(defs, 'XE_PPGTT_PTE_PAT2'), bit(defs, 'XELPG_PPGTT_PTE_PAT3'),
                    bit(defs, 'XE2_PPGTT_PTE_PAT4')]
        self.refused = {name: bit(defs, name) for name in (
            'XE_PPGTT_PTE_DM', 'XE_PTE_NULL', 'XE_PTE_PS64', 'XE_USM_PPGTT_PTE_AE')}
        # PAT2 of a huge entry sits at bit 12, which is an address bit in a 4K leaf.
        self.pde_pdpe_pat2 = bit(defs, 'XE_PPGTT_PDE_PDPE_PAT2')
        vm = TOOL.read_reference(XE + 'xe_vm.c')
        pde = re.search(r'static u64 pde_encode_pat_index\(u16 pat_index\)\s*\{(.*?)\n\}', vm, re.S)
        self.pde_pat_bits = re.findall(r'pte \|= (\w+);', pde.group(1))
        encode = re.search(r'static u64 xelp_pde_encode_bo\(.*?\{(.*?)\n\}', vm, re.S).group(1)
        flags = re.search(r'pde \|= (XE_PAGE_[^;]+);', encode).group(1)
        self.pde_flags = [name.strip() for name in flags.split('|')]
        pdp4 = re.search(r'u64 xe_vm_pdp4_descriptor\(.*?\{(.*?)\n\}', vm, re.S).group(1)
        self.root_cache = re.search(r'pat\.idx\[XE_CACHE_(\w+)\]', pdp4).group(1)
        pt = TOOL.read_reference(XE + 'xe_pt.c')
        self.shift_formula = re.search(r'unsigned int xe_pt_shift\(unsigned int level\)\s*\{\s*'
                                       r'return (.*?);', pt).group(1)
        empty = re.search(r'void xe_pt_populate_empty\(.*?\{(.*?)\n\}', pt, re.S).group(1)
        self.empty_without_scratch_is_zero = re.search(
            r'if \(!xe_vm_has_scratch\(vm\)\) \{.*?xe_map_memset\(vm->xe, map, 0, 0, SZ_4K\);',
            empty, re.S) is not None
        self.wb_index = PORT.PinnedPatSource().cache_indices[self.root_cache]

    def directory(self, address):
        bits = {'XE_PPGTT_PTE_PAT0': self.pat[0], 'XE_PPGTT_PTE_PAT1': self.pat[1]}
        value = address | self.present | self.rw
        for position, name in enumerate(self.pde_pat_bits):
            if self.wb_index & (1 << position):
                value |= bits[name]
        return value

    def leaf_pat(self, entry):
        return sum(1 << i for i, mask in enumerate(self.pat) if entry & mask)


SOURCE = None


def source():
    global SOURCE
    if SOURCE is None:
        SOURCE = PinnedPageTableSource()
    return SOURCE


class Pool:
    """Caller-owned table pages: DMA addresses plus their CPU view."""

    def __init__(self, count, base=0x40000000, stride=PAGE):
        self.count = count
        self.dma = (c.c_uint64 * max(count, 1))(*[base + i * stride for i in range(count)])
        self.tables = (c.c_uint64 * (max(count, 1) * ENTRIES))()
        self.tree = Tree()

    @property
    def bytes(self):
        return self.count * PAGE

    def init(self):
        return DLL.lb_ppgtt_init(c.byref(self.tree), c.sizeof(Tree), self.dma, self.count,
                                 self.tables, self.bytes)

    def bind(self, address, leaves):
        array = (c.c_uint64 * max(len(leaves), 1))(*leaves)
        return DLL.lb_ppgtt_bind(c.byref(self.tree), self.tables, self.bytes, address, array,
                                 len(leaves))

    def translate(self, address):
        leaf, dma = c.c_uint64(), c.c_uint64()
        status = DLL.lb_ppgtt_translate(c.byref(self.tree), self.tables, self.bytes, address,
                                        c.byref(leaf), c.byref(dma))
        return status, leaf.value, dma.value

    def verify(self):
        report = Report()
        status = DLL.lb_ppgtt_verify(c.byref(self.tree), self.tables, self.bytes,
                                     c.byref(report), c.sizeof(Report))
        return status, report

    def snapshot(self):
        return bytes(self.tree), bytes(self.tables)

    def walk(self, address):
        """Independent walk: raw table bytes, pinned bit positions, no compiled code."""
        pinned = source()
        by_dma = {self.dma[i]: i for i in range(self.count)}
        mask = (DMA_LIMIT - 1) & ~(PAGE - 1)
        current = 0
        for level in range(pinned.max_level, 0, -1):
            index = (address >> (12 + 9 * level)) & 511
            entry = self.tables[current * ENTRIES + index]
            if not entry & pinned.present:
                return None
            current = by_dma[entry & mask]
        entry = self.tables[current * ENTRIES + ((address >> 12) & 511)]
        if not entry & pinned.present:
            return None
        return entry, (entry & mask) | (address & (PAGE - 1))


def leaf(address, pat=2, writable=True):
    pinned = source()
    value = address | pinned.present | (pinned.rw if writable else 0)
    for i, mask in enumerate(pinned.pat):
        if pat & (1 << i):
            value |= mask
    return value


class PinnedFacts(unittest.TestCase):
    def test_lunar_lake_uses_a_five_level_tree_for_a_48_bit_space(self):
        pinned = source()
        self.assertEqual(pinned.lnl_descriptor, 'graphics_xe2')
        self.assertTrue(pinned.descriptor_uses_features)
        self.assertEqual((pinned.va_bits, pinned.max_level), (48, 4))
        self.assertEqual(pinned.shift_formula, 'XE_PTE_SHIFT + XE_PDE_SHIFT * level')
        # The root slot reachable from 48 bits: shift(4) = 48 leaves only slot 0.
        self.assertEqual(12 + 9 * pinned.max_level, pinned.va_bits)

    def test_directory_entries_and_root_follow_the_pinned_encoding(self):
        pinned = source()
        self.assertEqual(pinned.pde_pat_bits, ['XE_PPGTT_PTE_PAT0', 'XE_PPGTT_PTE_PAT1'])
        self.assertEqual(pinned.pde_flags, ['XE_PAGE_PRESENT', 'XE_PAGE_RW'])
        self.assertEqual((pinned.root_cache, pinned.wb_index), ('WB', 2))
        self.assertTrue(pinned.empty_without_scratch_is_zero)
        self.assertEqual(pinned.pde_pdpe_pat2, PAGE)
        pool = Pool(5)
        self.assertEqual(pool.init(), VM_OK)
        self.assertEqual(pool.tree.rootEntry, pinned.directory(pool.dma[0]))
        self.assertEqual((pool.tree.rootLevel, pool.tree.directoryPat), (pinned.max_level, 2))
        self.assertEqual((pool.tree.hardwareBound, pool.tree.tlbInvalidated), (0, 0))
        self.assertEqual(pool.tree.requiredQualifications, 0x1F)

    def test_the_root_is_what_the_context_image_publishes(self):
        pool = Pool(5)
        self.assertEqual(pool.init(), VM_OK)
        layout, image = PORT.LrcLayout(), PORT.LrcImage()
        self.assertEqual(PORT.DLL.lb_lrc_layout(PORT.RENDER_CLASS, PORT.RING_BYTES, 0,
                                                c.byref(layout), c.sizeof(layout)), 0)
        self.assertEqual(PORT.DLL.lb_lrc_build(c.byref(layout), 0x01000000,
                                               pool.tree.rootDmaAddress, 1, 0,
                                               c.byref(image), c.sizeof(image)), 0)
        self.assertEqual(image.pageDirectoryEntry, pool.tree.rootEntry)


class BuildAndReadBack(unittest.TestCase):
    def test_init_zeroes_every_page_and_reserves_only_the_root(self):
        pool = Pool(8)
        for i in range(len(pool.tables)):
            pool.tables[i] = 0xDEADBEEF
        self.assertEqual(pool.init(), VM_OK)
        self.assertFalse(any(pool.tables))
        self.assertEqual((pool.tree.tablesUsed, pool.tree.leafCount), (1, 0))
        self.assertEqual(list(pool.tree.tableLevel[:8]), [4] + [FREE] * 7)
        self.assertEqual(list(pool.tree.tableLevel[8:]), [FREE] * 56)
        status, report = pool.verify()
        self.assertEqual(status, VM_OK)
        self.assertEqual((report.tablesReached, report.leaves), (1, 0))

    def test_staged_ptes_from_the_vm_arena_bind_and_read_back(self):
        arena, mapping = Arena(), Mapping()
        self.assertEqual(DLL.lb_vm_init(c.byref(arena), OWNER, 0x100000, 0x40000000), VM_OK)
        self.assertEqual(DLL.lb_vm_reserve(c.byref(arena), OWNER, 64 * PAGE, 2, 1,
                                           c.byref(mapping)), VM_OK)
        segments = (Segment * 3)(Segment(0x7000000, 16 * PAGE), Segment(0x9000000, 32 * PAGE),
                                 Segment(0x2000000, 16 * PAGE))
        staged = (c.c_uint64 * 64)()
        self.assertEqual(DLL.lb_vm_stage_ptes(c.byref(arena), OWNER, mapping.token, segments, 3,
                                              staged, 64), VM_OK)
        pool = Pool(8)
        self.assertEqual(pool.init(), VM_OK)
        self.assertEqual(pool.bind(mapping.gpuAddress, list(staged)), VM_OK)
        expected = [s.address + o for s in segments for o in range(0, s.bytes, PAGE)]
        for page, dma in enumerate(expected):
            address = mapping.gpuAddress + page * PAGE + 0x18
            status, entry, resolved = pool.translate(address)
            self.assertEqual(status, VM_OK)
            self.assertEqual((entry, resolved), (staged[page], dma + 0x18))
            self.assertEqual(pool.walk(address), (entry, resolved))
            self.assertEqual(source().leaf_pat(entry), 2)
        status, report = pool.verify()
        self.assertEqual(status, VM_OK)
        self.assertEqual(list(report.tablesPerLevel), [1, 1, 1, 1, 1])
        self.assertEqual(report.leaves, 64)

    def test_tables_are_shared_inside_a_region_and_split_across_boundaries(self):
        pool = Pool(16)
        self.assertEqual(pool.init(), VM_OK)
        self.assertEqual(pool.bind(0x200000, [leaf(0x10000000)]), VM_OK)
        self.assertEqual(pool.tree.tablesUsed, 5)
        self.assertEqual(pool.bind(0x201000, [leaf(0x10001000)]), VM_OK)
        self.assertEqual(pool.tree.tablesUsed, 5)
        # 256 pages ending past a 2 MiB boundary need a second leaf table.
        base = 0x400000 - 128 * PAGE
        self.assertEqual(pool.bind(base, [leaf(0x20000000 + i * PAGE) for i in range(256)]),
                         VM_OK)
        self.assertEqual(pool.tree.tablesUsed, 6)
        # A different 1 GiB region needs a new level-1 and level-0 table; a
        # different 512 GiB region also a new level-2 table.
        self.assertEqual(pool.bind(1 << 30, [leaf(0x30000000)]), VM_OK)
        self.assertEqual(pool.tree.tablesUsed, 8)
        self.assertEqual(pool.bind(1 << 39, [leaf(0x30001000)]), VM_OK)
        self.assertEqual(pool.tree.tablesUsed, 11)
        status, report = pool.verify()
        self.assertEqual(status, VM_OK)
        self.assertEqual(list(report.tablesPerLevel), [4, 3, 2, 1, 1])
        self.assertEqual(report.leaves, pool.tree.leafCount)
        self.assertEqual(report.leaves, 260)

    def test_the_top_of_the_48_bit_space_is_reachable_and_one_page_past_it_is_not(self):
        pool = Pool(8)
        self.assertEqual(pool.init(), VM_OK)
        top = (1 << 48) - PAGE
        self.assertEqual(pool.bind(top, [leaf(0x5000)]), VM_OK)
        self.assertEqual(pool.translate(top + 0xFFF)[2], 0x5FFF)
        self.assertEqual(pool.bind(top, [leaf(0x6000), leaf(0x7000)]), VM_RANGE)
        self.assertEqual(pool.translate(1 << 48)[0], VM_RANGE)
        # Root slot stays 0 for every address below 2^48.
        self.assertEqual([i for i in range(ENTRIES) if pool.tables[i]], [0])

    def test_unmapped_addresses_report_not_mapped(self):
        pool = Pool(8)
        self.assertEqual(pool.init(), VM_OK)
        self.assertEqual(pool.translate(0x200000)[0], NOT_MAPPED)
        self.assertEqual(pool.bind(0x200000, [leaf(0x5000)]), VM_OK)
        self.assertEqual(pool.translate(0x201000)[0], NOT_MAPPED)
        self.assertEqual(pool.translate(0x40000000)[0], NOT_MAPPED)
        self.assertIsNone(pool.walk(0x201000))

    def test_random_binds_match_an_independent_model(self):
        rng = random.Random(20261203)
        pool = Pool(MAX_TABLES)
        self.assertEqual(pool.init(), VM_OK)
        model = {}
        next_dma = 0x100000000
        for _ in range(120):
            region = rng.choice([0, 1, 2, 3, 511]) << 30
            address = region + rng.randrange(0, 1024) * PAGE
            count = rng.randint(1, 40)
            pages = [address + i * PAGE for i in range(count)]
            leaves = [leaf(next_dma + i * PAGE, rng.choice([0, 1, 2, 3, 12, 15, 31]),
                           rng.random() < 0.8) for i in range(count)]
            before = pool.snapshot()
            status = pool.bind(address, leaves)
            if any(p in model for p in pages):
                self.assertEqual(status, BUSY)
                self.assertEqual(pool.snapshot(), before)
                continue
            self.assertEqual(status, VM_OK)
            next_dma += count * PAGE
            model.update(zip(pages, leaves))
        self.assertEqual(pool.tree.leafCount, len(model))
        for address, entry in model.items():
            self.assertEqual(pool.translate(address)[:2], (VM_OK, entry))
            self.assertEqual(pool.walk(address)[0], entry)
        status, report = pool.verify()
        self.assertEqual((status, report.leaves), (VM_OK, len(model)))


class Refusals(unittest.TestCase):
    def fresh(self, count=8):
        pool = Pool(count)
        self.assertEqual(pool.init(), VM_OK)
        return pool

    def test_init_refuses_bad_pools(self):
        self.assertEqual(Pool(4).init(), VM_CAPACITY)
        self.assertEqual(Pool(MAX_TABLES + 1).init(), VM_CAPACITY)
        for index, value, expected in ((2, 0x1000_0800, VM_ALIGNMENT), (3, DMA_LIMIT, VM_RANGE),
                                       (4, 0, VM_RANGE), (5, 0x40000000, VM_RANGE)):
            pool = Pool(8)
            pool.dma[index] = value
            self.assertEqual(pool.init(), expected)
            self.assertEqual(bytes(pool.tree), bytes(Tree()))
        pool = Pool(8)
        self.assertEqual(DLL.lb_ppgtt_init(c.byref(pool.tree), c.sizeof(Tree), pool.dma, 8,
                                           pool.tables, pool.bytes - PAGE), VM_CAPACITY)
        self.assertEqual(DLL.lb_ppgtt_init(c.byref(pool.tree), c.sizeof(Tree) - 8, pool.dma, 8,
                                           pool.tables, pool.bytes), VM_INPUT)
        overlapping = c.cast(c.byref(pool.tree), c.POINTER(c.c_uint64))
        self.assertEqual(DLL.lb_ppgtt_init(c.byref(pool.tree), c.sizeof(Tree), pool.dma, 5,
                                           overlapping, 5 * PAGE), VM_INPUT)

    def test_leaves_with_bits_outside_a_plain_4k_mapping_are_refused(self):
        pool = self.fresh()
        before = pool.snapshot()
        for name, mask in source().refused.items():
            with self.subTest(name):
                self.assertEqual(pool.bind(0x200000, [leaf(0x5000) | mask]), LEAF_BITS)
        for pat in (16, 17, 18, 19):
            self.assertEqual(pool.bind(0x200000, [leaf(0x5000, pat)]), LEAF_BITS)
        self.assertEqual(pool.bind(0x200000, [leaf(0x5000) & ~source().present]), LEAF_BITS)
        self.assertEqual(pool.bind(0x200000, [leaf(0x5000) | DMA_LIMIT]), LEAF_BITS)
        self.assertEqual(pool.bind(0x200000, [leaf(0x5000), 0]), LEAF_BITS)
        self.assertEqual(pool.snapshot(), before)

    def test_a_leaf_may_not_map_a_table_page(self):
        pool = self.fresh()
        before = pool.snapshot()
        # Page 7 is still free, but a later bind could make it a table.
        for index in (0, 7):
            self.assertEqual(pool.bind(0x200000, [leaf(0x5000), leaf(pool.dma[index])]), ALIASING)
        self.assertEqual(pool.snapshot(), before)

    def test_occupied_leaves_and_exhausted_pools_change_nothing(self):
        pool = self.fresh(6)
        self.assertEqual(pool.bind(0x200000, [leaf(0x5000)]), VM_OK)
        before = pool.snapshot()
        self.assertEqual(pool.bind(0x1FF000, [leaf(0x6000), leaf(0x7000)]), BUSY)
        # One table left; a second 2 MiB region in another 1 GiB region needs two.
        self.assertEqual(pool.bind(1 << 30, [leaf(0x8000)]), EXHAUSTED)
        self.assertEqual(pool.snapshot(), before)
        self.assertEqual(pool.bind(0x400000, [leaf(0x8000)]), VM_OK)
        self.assertEqual(pool.bind(0x600000, [leaf(0x9000)]), EXHAUSTED)

    def test_bind_bounds_and_alignment(self):
        pool = self.fresh()
        self.assertEqual(pool.bind(0x200800, [leaf(0x5000)]), VM_ALIGNMENT)
        self.assertEqual(pool.bind(0x200000, []), VM_INPUT)
        self.assertEqual(pool.bind(0x200000, [leaf(0x5000 + i * PAGE) for i in range(257)]),
                         VM_INPUT)
        array = (c.c_uint64 * 1)(leaf(0x5000))
        self.assertEqual(DLL.lb_ppgtt_bind(c.byref(pool.tree), pool.tables, pool.bytes - PAGE,
                                           0x200000, array, 1), VM_INPUT)
        self.assertEqual(DLL.lb_ppgtt_bind(c.byref(pool.tree), pool.tables, pool.bytes, 0x200000,
                                           pool.tables, 1), VM_INPUT)


class Corruption(unittest.TestCase):
    def built(self):
        pool = Pool(8)
        self.assertEqual(pool.init(), VM_OK)
        self.assertEqual(pool.bind(0x200000, [leaf(0x5000), leaf(0x6000)]), VM_OK)
        return pool

    def assert_detected(self, pool, table=None, slot=None, address=0x200000):
        status, report = pool.verify()
        self.assertEqual(status, VM_CORRUPT)
        if table is not None:
            self.assertEqual((report.firstBadTable, report.firstBadSlot), (table, slot))
        if address is not None:
            self.assertIn(pool.translate(address)[0], (VM_CORRUPT, NOT_MAPPED))

    def test_a_directory_entry_with_extra_bits_is_not_trusted(self):
        pool = self.built()
        pool.tables[0] |= source().pat[0]
        self.assert_detected(pool, 0, 0)
        self.assertEqual(pool.translate(0x200000)[0], VM_CORRUPT)

    def test_a_directory_entry_pointing_at_the_wrong_level_or_outside_the_pool(self):
        pool = self.built()
        # Root slot 0 now points back at the root itself: a cycle.
        pool.tables[0] = pool.tree.rootEntry
        self.assert_detected(pool, 0, 0)
        pool = self.built()
        pool.tables[0] = source().directory(0x7777000)
        self.assert_detected(pool, 0, 0)

    def test_root_slots_beyond_48_bits_and_lost_leaves(self):
        pool = self.built()
        pool.tables[1] = pool.tables[0]
        # The GPU never indexes root slot 1 below 2^48, so only the full walk sees it.
        self.assert_detected(pool, 0, 1, address=None)
        self.assertEqual(pool.translate(0x200000)[0], VM_OK)
        pool = self.built()
        leaf_table = next(i for i in range(8) if pool.tree.tableLevel[i] == 0)
        pool.tables[leaf_table * ENTRIES + 0] = 0
        status, report = pool.verify()
        self.assertEqual((status, report.leaves), (VM_CORRUPT, 1))

    def test_a_leaf_rewritten_to_a_table_page(self):
        pool = self.built()
        leaf_table = next(i for i in range(8) if pool.tree.tableLevel[i] == 0)
        pool.tables[leaf_table * ENTRIES] = leaf(pool.dma[1])
        self.assert_detected(pool, leaf_table, 0)

    def test_tampered_tree_headers(self):
        for field, value in (('tablesUsed', 4), ('hardwareBound', 1), ('rootEntry', 0),
                             ('directoryPat', 3), ('leafCount', 9999)):
            pool = self.built()
            setattr(pool.tree, field, value)
            self.assertEqual(pool.verify()[0], VM_CORRUPT, field)
            self.assertEqual(pool.bind(0x400000, [leaf(0x9000)]), VM_CORRUPT, field)
        pool = self.built()
        pool.tree.tableDma[3] = pool.tree.tableDma[2]
        self.assertEqual(pool.verify()[0], VM_CORRUPT)
        pool = self.built()
        pool.tree.tableLevel[0] = 3
        self.assertEqual(pool.verify()[0], VM_CORRUPT)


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
            'scope': 'Xe2 PPGTT tree built in CPU memory and read back by two independent '
                     'walkers; no MMIO, DMA mapping, TLB invalidation or GPU access',
            'hardware_bound': False, 'gpu_walked_tree': False,
            'gpu_execution_implemented': False,
        }, indent=2) + '\n', encoding='utf-8')
    raise SystemExit(0 if result.wasSuccessful() else 1)


if __name__ == '__main__':
    main()
