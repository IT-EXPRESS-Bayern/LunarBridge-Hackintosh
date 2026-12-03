#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
"""Compare a Linux xe capture (tools/linux/collect_xe_reference.sh) with the port.

The PAT dump (xe_pat.c xe2_dump) is checked entry by entry against
lb_xe2_pat_entry_value(). Each default LRC dump (xe_lrc.c xe_lrc_dump_default)
is re-assembled into dword positions and its MI_LOAD_REGISTER_IMM register
order is checked against lb_lrc_skeleton() over the skeleton's range; golden
values the hardware saved there are listed, since the port starts every
context from a zeroed image plus the WA job instead of the recorded image.
"""
from __future__ import annotations

import argparse
import ctypes as c
import importlib.util
import json
from pathlib import Path
import re
import shutil
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PAT_LINE = re.compile(r'^PAT\[\s*(\d+)\] = \[[^\]]*\]\s+\(\s*(0x[0-9a-fA-F]+|0)\)')
HEADER = re.compile(r'^\[\s*(0x[0-9a-fA-F]+|0)\] (\S+)(.*)$')
LRI_REG = re.compile(r'^ - +(0x[0-9a-fA-F]+|0) = (0x[0-9a-fA-F]+|0)$')
COUNT = re.compile(r'\((\d+) dwords\)|likely (\d+) dwords')
ENGINES = {'rcs': (0, 0x2000), 'ccs': (4, 0x1a000)}
SKELETON_MAX = 0x50
PAT_ENTRIES = 32


def library(path: str | None) -> c.CDLL:
    if path:
        return c.CDLL(str(Path(path).resolve(strict=True)))
    spec = importlib.util.spec_from_file_location('lb_recon', ROOT / 'tools/recon.py')
    recon = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(recon)
    compiler = shutil.which('clang++') or shutil.which('g++')
    if not compiler:
        sys.exit('kein C++-Compiler; --library angeben')
    out = Path(tempfile.mkdtemp(prefix='lb-xe-ref-'))
    built = recon.build_library(out, 'arcinterface', compiler, recon.LIBRARY_SOURCES, ())
    if not built['built']:
        sys.exit('Bibliothek nicht gebaut:\n' + built['stderr'])
    return c.CDLL(built['path'])


def find(capture: Path, name: str) -> Path | None:
    hits = sorted(p for p in capture.rglob(name) if p.is_file())
    gt0 = [p for p in hits if 'gt0' in p.parts]
    return (gt0 or hits or [None])[0]


def compare_pat(dll: c.CDLL, text: str) -> dict:
    dll.lb_xe2_pat_entry_value.argtypes = [c.c_uint32, c.POINTER(c.c_uint32)]
    seen, mismatches = {}, []
    for line in text.splitlines():
        m = PAT_LINE.match(line.strip())
        if m:
            seen[int(m.group(1))] = int(m.group(2), 16)
    for index, value in sorted(seen.items()):
        ours = c.c_uint32()
        if index >= PAT_ENTRIES or dll.lb_xe2_pat_entry_value(index, c.byref(ours)) != 0:
            mismatches.append({'index': index, 'linux': hex(value), 'port': None})
        elif ours.value != value:
            mismatches.append({'index': index, 'linux': hex(value), 'port': hex(ours.value)})
    return {'entries': len(seen), 'mismatches': mismatches,
            'match': bool(seen) and not mismatches and len(seen) == PAT_ENTRIES}


def parse_lrc(text: str) -> list[dict]:
    """Instructions with their dword position in the context image."""
    out, at = [], 0
    for line in text.splitlines():
        reg = LRI_REG.match(line.rstrip())
        if reg and out and out[-1]['name'] == 'MI_LOAD_REGISTER_IMM:':
            out[-1]['regs'].append((int(reg.group(1), 16), int(reg.group(2), 16)))
            continue
        head = HEADER.match(line.strip())
        if not head:
            continue
        header, name, rest = int(head.group(1), 16), head.group(2), head.group(3)
        if name == 'MI_LOAD_REGISTER_IMM:':
            size = 2 * int(re.search(r'(\d+) regs', rest).group(1)) + 1
        elif name in ('MI_BATCH_BUFFER_END', 'MI_TOPOLOGY_FILTER'):
            size = 1
        elif (n := COUNT.search(rest)):
            size = int(n.group(1) or n.group(2))
        else:
            size = (header & 0xff) + 2
        out.append({'at': at, 'header': header, 'name': name, 'dwords': size, 'regs': []})
        at += size
        if name == 'MI_BATCH_BUFFER_END':
            break
    return out


def relative(offset: int, base: int) -> int:
    return offset - base if base <= offset < base + 0x1000 else offset


def compare_lrc(dll: c.CDLL, engine: str, text: str) -> dict:
    klass, base = ENGINES[engine]
    dll.lb_lrc_skeleton.argtypes = [c.c_uint32, c.c_uint32, c.POINTER(c.c_uint32),
                                    c.c_uint32, c.POINTER(c.c_uint32)]
    image, used = (c.c_uint32 * SKELETON_MAX)(), c.c_uint32()
    if dll.lb_lrc_skeleton(klass, base, image, SKELETON_MAX, c.byref(used)) != 0:
        return {'error': 'lb_lrc_skeleton refused ' + engine}
    port, at = [], 0
    while at < used.value:
        word = image[at]
        if word >> 23 == 0x22:  # MI_LOAD_REGISTER_IMM
            count = ((word & 0xff) + 1) // 2
            port += [(at + 1 + 2 * i, relative(image[at + 1 + 2 * i], base)) for i in range(count)]
            at += 2 * count + 1
        else:
            at += 1
    instructions = parse_lrc(text)
    linux = [(i['at'] + 1 + 2 * k, relative(off, base), val)
             for i in instructions for k, (off, val) in enumerate(i['regs'])
             if i['at'] < used.value]
    linux_pos = {pos: (off, val) for pos, off, val in linux}
    order = [{'dword': hex(pos), 'port': hex(off),
              'linux': hex(linux_pos[pos][0]) if pos in linux_pos else None}
             for pos, off in port if pos not in linux_pos or linux_pos[pos][0] != off]
    golden = [{'dword': hex(pos), 'register': hex(off), 'value': hex(val)}
              for pos, off, val in linux if val]
    tail = sorted({i['name'] for i in instructions if i['at'] >= used.value})
    return {'skeleton_dwords': used.value, 'port_registers': len(port),
            'linux_registers_in_range': len(linux), 'offset_mismatches': order,
            'golden_nonzero': golden, 'linux_image_dwords': sum(i['dwords'] for i in instructions),
            'linux_instructions_after_skeleton': tail, 'match': bool(linux) and not order}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('capture', type=Path, help='Verzeichnis von collect_xe_reference.sh')
    parser.add_argument('--library', help='gebaute libarcinterface (sonst wird sie gebaut)')
    parser.add_argument('--json', type=Path, help='Ergebnis zusätzlich als JSON')
    args = parser.parse_args()
    dll = library(args.library)
    report = {}
    pat = find(args.capture, 'pat')
    report['pat'] = compare_pat(dll, pat.read_text()) if pat else {'error': 'pat fehlt'}
    for engine in ENGINES:
        dump = find(args.capture, engine + '_default_lrc')
        report[engine + '_lrc'] = (compare_lrc(dll, engine, dump.read_text()) if dump
                                   else {'error': engine + '_default_lrc fehlt'})
    text = json.dumps(report, indent=2)
    print(text)
    if args.json:
        args.json.write_text(text + '\n')
    return 0 if all(r.get('match') for r in report.values()) else 1


if __name__ == '__main__':
    sys.exit(main())
