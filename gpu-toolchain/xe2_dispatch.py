# SPDX-License-Identifier: GPL-3.0-only
"""Client-buffer image that runs the own Xe2 kernel through LBSubmit (render)
or LBSubmitCompute (first CCS).

The kext binds the whole client buffer at CLIENT_VA in the shared PPGTT and
starts its first dword as a non-privileged batch. This module lays
out batch, ISA, indirect data, input and output inside that one buffer and
patches the two pointer arguments. Command encoding: see encode_batch().
"""
from __future__ import annotations

import struct

import own_kernel_payload as payload

CLIENT_VA = 0x100100000
PAGE = 4096
# Offsets inside the client buffer; every region is page aligned.
BATCH, ISA, INDIRECT, INPUT, OUTPUT, MARKER = (i * PAGE for i in range(6))
BUFFER_BYTES = 6 * PAGE
ELEMENTS = 64
LOCAL_SIZE = 32


def inputs(count: int = ELEMENTS) -> list[int]:
    return [((index * 0x01020304) ^ 0x12345678) & 0xffffffff for index in range(count)]


def expected(values: list[int]) -> list[int]:
    return [(((value * 1664525 + 1013904223) & 0xffffffff) ^ ((0xA5A55A5A + index) & 0xffffffff))
            for index, value in enumerate(values)]


def cross_thread(prepared: payload.PreparedOwnKernel) -> tuple[bytes, bytes]:
    """Inline (32 bytes) and indirect (32 bytes) data with both pointers set."""
    data = bytearray(prepared.cross_thread)
    struct.pack_into('<Q', data, 24, CLIENT_VA + INPUT)
    struct.pack_into('<Q', data, 32, CLIENT_VA + OUTPUT)
    return bytes(data[:payload.INLINE_BYTES]), bytes(data[payload.INLINE_BYTES:])


# Encodings from compute-runtime 7323fcafa8979708e73f1865c61cb9790b367948
# (MIT), shared/source/generated/xe2_hpg_core/hw_cmds_generated_xe2_hpg_core.inl
# field layouts, values as EncodeDispatchKernel / the OpenCL path set them for
# this kernel (see XE2_DISPATCH.md). Base addresses point at CLIENT_VA, so
# KernelStartPointer and IndirectDataStartAddress are buffer offsets.
MARKER_VALUE = 0x4c420008
MAX_THREADS = 56 * 8  # CFE_STATE: EU count x NumThreadsPerEu (8 on LNL)
SKIP_PER_THREAD_DATA_LOAD = 128  # ZEInfo offset_to_skip_per_thread_data_load
INDIRECT_LENGTH = 64  # alignUp(32 indirect cross-thread bytes, 64)


def _pipe_control(dw0_flags: int, dw1_flags: int, address: int = 0, data: int = 0) -> list[int]:
    return [0x7A000004 | dw0_flags, dw1_flags, address & 0xffffffff, address >> 32,
            data & 0xffffffff, data >> 32]


def _split(value: int) -> tuple[int, int]:
    return value & 0xffffffff, value >> 32


def encode_batch(inline: bytes, render: bool = False) -> list[int]:
    if len(inline) != payload.INLINE_BYTES: raise ValueError('inline_size')
    base_lo, base_hi = _split(CLIENT_VA)
    groups = ELEMENTS // LOCAL_SIZE
    dw = []
    # Flush and stall before the non-pipelined state: CS stall (DW1 bit 20),
    # texture invalidate (10), DC flush (5); DW0 bit 9 dataport flush.
    flush = _pipe_control(1 << 9, (1 << 20) | (1 << 10) | (1 << 5))
    dw += flush
    # PIPELINE_SELECT GPGPU, mask bits 15:8 = 3: RCS starts in the 3D pipeline.
    # A CCS only has the GPGPU pipeline; compute-runtime emits none there.
    if render: dw += [0x69040000 | (3 << 8) | 2]
    # STATE_COMPUTE_MODE: EU scheduling stall-based round robin (DW1 14:13 = 3),
    # 128 GRF (no large GRF), UAV coherency flush dataport L1 (DW2 bit 6); masks.
    dw += [0x61050001, (0xE000 << 16) | (3 << 13), (0x0040 << 16) | (1 << 6)]
    # CFE_STATE: maximum threads, over-dispatch control 2, over-dispatch disabled.
    dw += [0x72000004, 0, 0, (MAX_THREADS << 16) | (2 << 14) | (1 << 11), 0, 0]
    dw += flush
    # STATE_BASE_ADDRESS: general state (indirect data) and instruction base at
    # CLIENT_VA with 0xFFFFF pages bound; MOCS 0 (PAT decides), L1 WBP.
    sba = [0] * 22
    sba[0] = 0x61010014
    sba[1], sba[2] = base_lo | 1, base_hi
    sba[10], sba[11] = base_lo | 1, base_hi
    sba[12] = (0xFFFFF << 12) | 1
    sba[15] = (0xFFFFF << 12) | 1
    dw += sba
    # COMPUTE_WALKER, 40 dwords.
    walker = [0] * 40
    walker[0] = 0x72080026
    walker[2] = INDIRECT_LENGTH
    walker[3] = INDIRECT
    # SIMT32 (31:30 = 2), hardware local IDs (29), emit X (28:26 = 1), inline
    # parameter (25), message SIMD32 (18:17 = 2), linear walk.
    walker[4] = (2 << 30) | (1 << 29) | (1 << 26) | (1 << 25) | (2 << 17)
    walker[5] = 0xFFFFFFFF
    walker[6] = LOCAL_SIZE - 1
    walker[7], walker[8], walker[9] = groups, 1, 1
    # INTERFACE_DESCRIPTOR_DATA at 19: kernel start past the per-thread load,
    # thread preemption off, one thread per group, dispatch size TG_SIZE_1.
    walker[19] = ISA + SKIP_PER_THREAD_DATA_LOAD
    walker[24] = (3 << 26) | 1
    # POSTSYNC_DATA at 27: immediate write to MARKER + 0x40 with dataport flushes.
    post_lo, post_hi = _split(CLIENT_VA + MARKER + 0x40)
    walker[27:32] = [(1 << 12) | (1 << 2) | 1, post_lo, post_hi, MARKER_VALUE, 0]
    walker[32:40] = struct.unpack('<8I', inline)
    dw += walker
    # Completion: CS stall, DC flush, dataport and untyped flushes, immediate
    # write of MARKER_VALUE to MARKER.
    dw += _pipe_control((1 << 11) | (1 << 9), (1 << 20) | (1 << 14) | (1 << 5),
                        CLIENT_VA + MARKER, MARKER_VALUE)
    dw += [0x05000000]
    if len(dw) & 1: dw.append(0)
    return dw


def build_image(render: bool = False) -> tuple[bytes, list[int]]:
    """The whole client buffer and the expected output; render=True for RCS."""
    prepared = payload.prepare(payload.read_own_fixture(), count=ELEMENTS, local_size=LOCAL_SIZE)
    inline, indirect = cross_thread(prepared)
    image = bytearray(BUFFER_BYTES)
    batch = encode_batch(inline, render)
    if len(batch) * 4 > PAGE: raise ValueError('batch_size')
    struct.pack_into(f'<{len(batch)}I', image, BATCH, *batch)
    image[ISA:ISA + len(prepared.isa)] = prepared.isa
    image[INDIRECT:INDIRECT + len(indirect)] = indirect
    values = inputs()
    struct.pack_into(f'<{ELEMENTS}I', image, INPUT, *values)
    return bytes(image), expected(values)


def check(image: bytes, want: list[int]) -> dict:
    got = list(struct.unpack_from(f'<{ELEMENTS}I', image, OUTPUT))
    mismatches = [i for i, (a, b) in enumerate(zip(got, want)) if a != b]
    return {'marker': f'0x{struct.unpack_from("<I", image, MARKER)[0]:08x}',
            'walker_postsync': f'0x{struct.unpack_from("<I", image, MARKER + 0x40)[0]:08x}',
            'mismatches': len(mismatches), 'first_mismatch': mismatches[0] if mismatches else None,
            'kernel_results_match': not mismatches}


def main() -> int:
    import argparse
    from pathlib import Path
    parser = argparse.ArgumentParser(description='Write the dispatch image for lbrun, or check its output.')
    parser.add_argument('--image', type=Path, help='write the client-buffer image here')
    parser.add_argument('--check', type=Path, help='compare an lbrun output file with the CPU reference')
    parser.add_argument('--rcs', action='store_true', help='image for the render engine (LBSubmit)')
    args = parser.parse_args()
    image, want = build_image(render=args.rcs)
    if args.image: args.image.write_bytes(image)
    if args.check:
        report = check(args.check.read_bytes(), want)
        print(report)
        return 0 if report['kernel_results_match'] else 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
