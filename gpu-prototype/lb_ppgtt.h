// SPDX-License-Identifier: GPL-3.0-only
// Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
// Derived from Intel MIT source: Linux v6.17 drivers/gpu/drm/xe/xe_pt.c,
// xe_vm.c, xe_pci.c and regs/xe_gtt_defs.h, Copyright 2022-2024 Intel
// Corporation. Files, hashes and line citations: ../docs/ARC_PORT_SOURCES.json.
// License text: ../LICENSES/MIT-Intel.txt. Own code remains GPL-3.0-only.
#pragma once
#include "lb_gpu_memory.h"

// Xe2 PPGTT page-table tree for Arc 130V, ported from the Linux Arc driver.
//
// graphics_xe2 declares va_bits = 48 with vm_max_level = 4, so the root is a
// level-4 table whose only reachable slot is 0, followed by levels 3..0 at
// xe_pt_shift(level) = 12 + 9 * level. Linux allocates every level as a 4 KiB
// buffer object, fills new tables with zeros when the VM has no scratch page
// (xe_pt_populate_empty), links them with pde_encode_bo() and publishes the
// root through xe_vm_pdp4_descriptor() with the write-back PAT index.
//
// A macOS kext has no buffer objects: the caller hands in a bounded pool of
// wired, DMA-mapped 4 KiB pages plus their CPU view, and this module builds the
// tree inside them. Leaves come from lb_vm_stage_ptes() unchanged. Every
// directory entry uses PAT 2 (write-back); upstream reuses the low two PAT
// bits of the first VMA for intermediate entries, which this port does not,
// because the table pages are always write-back system memory here.
//
// It performs NO MMIO, no cache flush and no TLB invalidation. A built tree is
// CPU memory: the GPU has not walked it, and nothing here proves it would.
constexpr uint32_t LB_PPGTT_ABI = 1;
constexpr uint32_t LB_PPGTT_VA_BITS = 48;
constexpr uint32_t LB_PPGTT_ROOT_LEVEL = 4;
constexpr uint32_t LB_PPGTT_ENTRIES = LB_GPU_PAGE / 8;
constexpr uint32_t LB_PPGTT_MIN_TABLES = LB_PPGTT_ROOT_LEVEL + 1;
// Own bound: enough for the 8 MiB arena budget scattered over distinct 1 GiB
// regions, small enough to verify without recursion on a kernel stack.
constexpr uint32_t LB_PPGTT_MAX_TABLES = 64;
constexpr uint32_t LB_PPGTT_MAX_BIND_PAGES = LB_VM_MAX_BUFFER / LB_GPU_PAGE;
constexpr uint32_t LB_PPGTT_DIRECTORY_PAT = 2;
constexpr uint8_t LB_PPGTT_FREE = 0xFF;
// Bits a staged 4 KiB leaf may carry: address, PRESENT, RW and the five PAT
// bits (3, 4, 7, 62, 61). DM, PS64, NULL, AE and huge-page bits are refused.
constexpr uint64_t LB_PPGTT_ADDRESS_MASK = (LB_GPU_DMA_LIMIT - 1) & ~(LB_GPU_PAGE - 1);
constexpr uint64_t LB_PPGTT_LEAF_FLAGS = 1ull | 2ull | (1ull << 3) | (1ull << 4) |
                                         (1ull << 7) | (1ull << 62) | (1ull << 61);

enum LBPpgttResult : uint32_t {
    // 0..7 propagate LBVmResult unchanged.
    LBPpgttBusy = 8, LBPpgttExhausted = 9, LBPpgttNotMapped = 10,
    LBPpgttLeafBits = 11, LBPpgttAliasing = 12
};

// Hardware work a built tree still needs before the GPU could walk it.
enum LBPpgttQualification : uint32_t {
    LBPpgttQualDmaMapper = 1 << 0,      // pages wired and mapped below 46 bits
    LBPpgttQualVisibleWrites = 1 << 1,  // table writes flushed for GPU reads
    LBPpgttQualTlbInvalidate = 1 << 2,  // GT TLB invalidated after each bind
    LBPpgttQualRootPublished = 1 << 3,  // root in the LRC and GuC registration
    LBPpgttQualGpuReadback = 1 << 4     // a GPU access through the tree observed
};
constexpr uint32_t LB_PPGTT_REQUIRED_QUALIFICATIONS = (1 << 5) - 1;

struct LBPpgttTree {
    uint32_t abi, structBytes, rootLevel, tableCount;
    uint32_t tablesUsed, leafCount, directoryPat, requiredQualifications;
    uint64_t rootDmaAddress, rootEntry;
    uint32_t hardwareBound, tlbInvalidated, reserved[2];
    uint64_t tableDma[LB_PPGTT_MAX_TABLES];
    uint8_t tableLevel[LB_PPGTT_MAX_TABLES];
};

struct LBPpgttReport {
    uint32_t tablesReached, leaves, firstBadTable, firstBadSlot;
    uint32_t tablesPerLevel[LB_PPGTT_ROOT_LEVEL + 1], reserved[3];
};

static_assert(sizeof(LBPpgttTree) == 640, "PPGTT tree wire ABI");
static_assert(sizeof(LBPpgttReport) == 48, "PPGTT report wire ABI");

// The caller owns and serializes the tree, the DMA address list and the table
// storage: `tables` is the CPU view of `tableCount` pages, 512 entries each,
// in the same order as `tableDma`. Rejected calls leave every byte unchanged.
extern "C" {
// Zero the table pages and make page 0 the level-4 root.
LNL_API uint32_t lb_ppgtt_init(LBPpgttTree *tree, uint32_t treeBytes,
                              const uint64_t *tableDma, uint32_t tableCount,
                              uint64_t *tables, uint64_t tableBytes);
// Map `count` consecutive 4 KiB pages at `gpuAddress` to staged leaf entries,
// allocating missing tables from the pool. All-or-nothing: an occupied leaf,
// a leaf that maps a table page or a pool too small fails before any write.
LNL_API uint32_t lb_ppgtt_bind(LBPpgttTree *tree, uint64_t *tables, uint64_t tableBytes,
                              uint64_t gpuAddress, const uint64_t *leafEntries,
                              uint32_t count);
// Clear `count` present 4 KiB leaves at `gpuAddress` (xe_pt unbind); tables
// stay allocated. All-or-nothing: a missing leaf fails before any write. The
// GPU may still hold the old translation until the GT TLBs are invalidated.
LNL_API uint32_t lb_ppgtt_unbind(LBPpgttTree *tree, uint64_t *tables, uint64_t tableBytes,
                                uint64_t gpuAddress, uint32_t count);
// Walk the encoded entries the way the GPU would and return the leaf and the
// DMA address it resolves to. Directory entries are decoded, not trusted.
LNL_API uint32_t lb_ppgtt_translate(const LBPpgttTree *tree, const uint64_t *tables,
                                   uint64_t tableBytes, uint64_t gpuAddress,
                                   uint64_t *leafEntry, uint64_t *dmaAddress);
// Walk the whole tree from the root: every used table reached exactly once at
// its recorded level, every entry in canonical form, the leaf count exact.
LNL_API uint32_t lb_ppgtt_verify(const LBPpgttTree *tree, const uint64_t *tables,
                                uint64_t tableBytes, LBPpgttReport *out,
                                uint32_t outputBytes);
}
