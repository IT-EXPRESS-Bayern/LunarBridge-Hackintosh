# SPDX-License-Identifier: GPL-3.0-only
"""Client-buffer image that runs the own Xe2 kernel through LBSubmit.

The kext binds the whole client buffer at CLIENT_VA in the render context's
PPGTT and starts its first dword as a non-privileged batch. This module lays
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
