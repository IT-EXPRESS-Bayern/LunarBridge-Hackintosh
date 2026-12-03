// SPDX-License-Identifier: GPL-3.0-only
// Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
// Level count, shifts, directory and leaf encodings are derived from Intel MIT
// source (Linux v6.17 Xe driver); see ../docs/ARC_PORT_SOURCES.json and
// ../LICENSES/MIT-Intel.txt.
#include "lb_ppgtt.h"

namespace {
bool valid_span(const void *pointer, uint64_t bytes) {
    const uintptr_t start = reinterpret_cast<uintptr_t>(pointer);
    return pointer && bytes && bytes <= UINTPTR_MAX - start;
}
bool overlap(const void *a, uint64_t aBytes, const void *b, uint64_t bBytes) {
    const uintptr_t aStart = reinterpret_cast<uintptr_t>(a);
    const uintptr_t bStart = reinterpret_cast<uintptr_t>(b);
    return aStart < bStart + bBytes && bStart < aStart + aBytes;
}
// xe_pt_shift(level) = XE_PTE_SHIFT + XE_PDE_SHIFT * level.
uint32_t shift(uint32_t level) { return 12 + 9 * level; }
uint32_t slot(uint64_t va, uint32_t level) { return uint32_t((va >> shift(level)) & 511); }
uint64_t *table(uint64_t *tables, uint32_t index) { return tables + uint64_t(index) * LB_PPGTT_ENTRIES; }
const uint64_t *table(const uint64_t *tables, uint32_t index) {
    return tables + uint64_t(index) * LB_PPGTT_ENTRIES;
}
// xelp_pde_encode_bo() with xe->pat.idx[XE_CACHE_WB].
uint64_t directory_entry(uint64_t dma) {
    uint64_t entry = 0;
    lb_xe2_page_entry(LBPpgttDirectory, dma, LB_PPGTT_DIRECTORY_PAT, 1, &entry);
    return entry;
}
bool valid_dma(uint64_t dma) {
    return dma && !(dma & (LB_GPU_PAGE - 1)) && dma < LB_GPU_DMA_LIMIT;
}
uint32_t leaf_pat(uint64_t entry) {
    return ((entry >> 3) & 1) | (((entry >> 4) & 1) << 1) | (((entry >> 7) & 1) << 2) |
           (((entry >> 62) & 1) << 3) | (((entry >> 61) & 1) << 4);
}
bool pool_page(const LBPpgttTree *tree, uint64_t dma) {
    for (uint32_t i = 0; i < tree->tableCount; ++i)
        if (tree->tableDma[i] == dma) return true;
    return false;
}
// A 4 KiB leaf as lb_vm_stage_ptes() produces it, never pointing into the
// pool: a leaf that maps a table page would let the GPU rewrite its own tree.
bool valid_leaf(const LBPpgttTree *tree, uint64_t entry) {
    const uint32_t pat = leaf_pat(entry);
    return (entry & 1) && !(entry & ~(LB_PPGTT_ADDRESS_MASK | LB_PPGTT_LEAF_FLAGS)) &&
           (pat < 16 || pat > 19) && !pool_page(tree, entry & LB_PPGTT_ADDRESS_MASK);
}
int find_table(const LBPpgttTree *tree, uint64_t dma, uint32_t level) {
    for (uint32_t i = 0; i < tree->tableCount; ++i)
        if (tree->tableLevel[i] == level && tree->tableDma[i] == dma) return int(i);
    return -1;
}
// Decode one directory entry: it must be exactly the canonical encoding of a
// used table one level down. Returns that table or -1.
int child_of(const LBPpgttTree *tree, uint64_t entry, uint32_t level) {
    const int child = find_table(tree, entry & LB_PPGTT_ADDRESS_MASK, level - 1);
    return child >= 0 && entry == directory_entry(tree->tableDma[child]) ? child : -1;
}
uint32_t check_tree(const LBPpgttTree *tree, const uint64_t *tables, uint64_t tableBytes) {
    if (!valid_span(tree, sizeof(*tree)) || (reinterpret_cast<uintptr_t>(tree) & 7))
        return LBVmInput;
    if (tree->abi != LB_PPGTT_ABI || tree->structBytes != sizeof(LBPpgttTree) ||
        tree->rootLevel != LB_PPGTT_ROOT_LEVEL || tree->directoryPat != LB_PPGTT_DIRECTORY_PAT ||
        tree->requiredQualifications != LB_PPGTT_REQUIRED_QUALIFICATIONS ||
        tree->tableCount < LB_PPGTT_MIN_TABLES || tree->tableCount > LB_PPGTT_MAX_TABLES ||
        tree->hardwareBound || tree->tlbInvalidated || tree->reserved[0] || tree->reserved[1])
        return LBVmCorrupt;
    if (!valid_span(tables, tableBytes) || (reinterpret_cast<uintptr_t>(tables) & 7) ||
        tableBytes != uint64_t(tree->tableCount) * LB_GPU_PAGE ||
        overlap(tree, sizeof(*tree), tables, tableBytes)) return LBVmInput;
    uint32_t used = 0;
    for (uint32_t i = 0; i < LB_PPGTT_MAX_TABLES; ++i) {
        const uint8_t level = tree->tableLevel[i];
        if (i >= tree->tableCount) {
            if (level != LB_PPGTT_FREE || tree->tableDma[i]) return LBVmCorrupt;
            continue;
        }
        if (!valid_dma(tree->tableDma[i])) return LBVmCorrupt;
        for (uint32_t j = 0; j < i; ++j)
            if (tree->tableDma[j] == tree->tableDma[i]) return LBVmCorrupt;
        if (level == LB_PPGTT_FREE) continue;
        if ((i == 0) != (level == LB_PPGTT_ROOT_LEVEL) || level > LB_PPGTT_ROOT_LEVEL)
            return LBVmCorrupt;
        ++used;
    }
    if (used != tree->tablesUsed || tree->tableLevel[0] != LB_PPGTT_ROOT_LEVEL ||
        tree->rootDmaAddress != tree->tableDma[0] ||
        tree->rootEntry != directory_entry(tree->rootDmaAddress) ||
        tree->leafCount > used * LB_PPGTT_ENTRIES) return LBVmCorrupt;
    return LBVmOK;
}
}  // namespace

extern "C" uint32_t lb_ppgtt_init(LBPpgttTree *tree, uint32_t treeBytes,
                                  const uint64_t *tableDma, uint32_t tableCount,
                                  uint64_t *tables, uint64_t tableBytes) {
    if (!valid_span(tree, sizeof(*tree)) || treeBytes != sizeof(LBPpgttTree) ||
        (reinterpret_cast<uintptr_t>(tree) & 7)) return LBVmInput;
    if (tableCount < LB_PPGTT_MIN_TABLES || tableCount > LB_PPGTT_MAX_TABLES) return LBVmCapacity;
    const uint64_t dmaBytes = uint64_t(tableCount) * 8;
    if (!valid_span(tableDma, dmaBytes) || !valid_span(tables, tableBytes) ||
        (reinterpret_cast<uintptr_t>(tables) & 7)) return LBVmInput;
    if (tableBytes != uint64_t(tableCount) * LB_GPU_PAGE) return LBVmCapacity;
    if (overlap(tree, sizeof(*tree), tables, tableBytes) ||
        overlap(tree, sizeof(*tree), tableDma, dmaBytes) ||
        overlap(tableDma, dmaBytes, tables, tableBytes)) return LBVmInput;
    for (uint32_t i = 0; i < tableCount; ++i) {
        if (tableDma[i] & (LB_GPU_PAGE - 1)) return LBVmAlignment;
        if (!valid_dma(tableDma[i])) return LBVmRange;
        for (uint32_t j = 0; j < i; ++j)
            if (tableDma[j] == tableDma[i]) return LBVmRange;
    }
    // xe_pt_populate_empty() without scratch: every new table is all zeros.
    for (uint64_t i = 0; i < tableBytes / 8; ++i) tables[i] = 0;
    LBPpgttTree result{};
    result.abi = LB_PPGTT_ABI;
    result.structBytes = uint32_t(sizeof(LBPpgttTree));
    result.rootLevel = LB_PPGTT_ROOT_LEVEL;
    result.tableCount = tableCount;
    result.tablesUsed = 1;
    result.directoryPat = LB_PPGTT_DIRECTORY_PAT;
    result.requiredQualifications = LB_PPGTT_REQUIRED_QUALIFICATIONS;
    for (uint32_t i = 0; i < LB_PPGTT_MAX_TABLES; ++i) {
        result.tableDma[i] = i < tableCount ? tableDma[i] : 0;
        result.tableLevel[i] = LB_PPGTT_FREE;
    }
    result.tableLevel[0] = LB_PPGTT_ROOT_LEVEL;
    result.rootDmaAddress = tableDma[0];
    result.rootEntry = directory_entry(tableDma[0]);
    *tree = result;
    return LBVmOK;
}

extern "C" uint32_t lb_ppgtt_bind(LBPpgttTree *tree, uint64_t *tables, uint64_t tableBytes,
                                  uint64_t gpuAddress, const uint64_t *leafEntries,
                                  uint32_t count) {
    const uint32_t status = check_tree(tree, tables, tableBytes);
    if (status) return status;
    if (!count || count > LB_PPGTT_MAX_BIND_PAGES || !valid_span(leafEntries, uint64_t(count) * 8))
        return LBVmInput;
    if (overlap(leafEntries, uint64_t(count) * 8, tables, tableBytes) ||
        overlap(leafEntries, uint64_t(count) * 8, tree, sizeof(*tree))) return LBVmInput;
    if (gpuAddress & (LB_GPU_PAGE - 1)) return LBVmAlignment;
    const uint64_t bytes = uint64_t(count) * LB_GPU_PAGE;
    if (gpuAddress >= LB_GPU_VA_LIMIT || bytes > LB_GPU_VA_LIMIT - gpuAddress) return LBVmRange;
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t address = leafEntries[i] & LB_PPGTT_ADDRESS_MASK;
        if (leafEntries[i] & 1 && pool_page(tree, address)) return LBPpgttAliasing;
        if (!valid_leaf(tree, leafEntries[i])) return LBPpgttLeafBits;
    }
    // Dry run: prove every leaf is free and count the distinct tables the bind
    // would allocate, keyed by (level, address prefix the table covers).
    struct Pending { uint64_t key; uint32_t level; } pending[LB_PPGTT_MAX_TABLES];
    const uint32_t available = tree->tableCount - tree->tablesUsed;
    uint32_t needed = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t va = gpuAddress + uint64_t(i) * LB_GPU_PAGE;
        uint32_t current = 0, level = LB_PPGTT_ROOT_LEVEL;
        for (; level > 0; --level) {
            const uint64_t entry = table(tables, current)[slot(va, level)];
            if (!entry) break;
            const int child = child_of(tree, entry, level);
            if (child < 0) return LBVmCorrupt;
            current = uint32_t(child);
        }
        if (!level) {
            if (table(tables, current)[slot(va, 0)]) return LBPpgttBusy;
            continue;
        }
        for (; level > 0; --level) {
            const uint64_t key = va >> shift(level);
            bool known = false;
            for (uint32_t p = 0; p < needed && !known; ++p)
                known = pending[p].level == level - 1 && pending[p].key == key;
            if (known) continue;
            if (needed == available) return LBPpgttExhausted;
            pending[needed++] = {key, level - 1};
        }
    }
    // Commit: cannot fail after the dry run. Each new table is zeroed before
    // its parent entry points at it.
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t va = gpuAddress + uint64_t(i) * LB_GPU_PAGE;
        uint32_t current = 0;
        for (uint32_t level = LB_PPGTT_ROOT_LEVEL; level > 0; --level) {
            uint64_t &entry = table(tables, current)[slot(va, level)];
            if (!entry) {
                uint32_t next = 1;
                while (tree->tableLevel[next] != LB_PPGTT_FREE) ++next;
                uint64_t *fresh = table(tables, next);
                for (uint32_t e = 0; e < LB_PPGTT_ENTRIES; ++e) fresh[e] = 0;
                tree->tableLevel[next] = uint8_t(level - 1);
                ++tree->tablesUsed;
                entry = directory_entry(tree->tableDma[next]);
                current = next;
            } else {
                current = uint32_t(child_of(tree, entry, level));
            }
        }
        table(tables, current)[slot(va, 0)] = leafEntries[i];
    }
    tree->leafCount += count;
    return LBVmOK;
}

extern "C" uint32_t lb_ppgtt_unbind(LBPpgttTree *tree, uint64_t *tables, uint64_t tableBytes,
                                    uint64_t gpuAddress, uint32_t count) {
    const uint32_t status = check_tree(tree, tables, tableBytes);
    if (status) return status;
    if (!count || count > LB_PPGTT_MAX_BIND_PAGES) return LBVmInput;
    if (gpuAddress & (LB_GPU_PAGE - 1)) return LBVmAlignment;
    const uint64_t bytes = uint64_t(count) * LB_GPU_PAGE;
    if (gpuAddress >= LB_GPU_VA_LIMIT || bytes > LB_GPU_VA_LIMIT - gpuAddress) return LBVmRange;
    if (count > tree->leafCount) return LBPpgttNotMapped;
    // Two passes: find every leaf first, clear only when all are present.
    for (uint32_t pass = 0; pass < 2; ++pass) {
        for (uint32_t i = 0; i < count; ++i) {
            const uint64_t va = gpuAddress + uint64_t(i) * LB_GPU_PAGE;
            uint32_t current = 0;
            for (uint32_t level = LB_PPGTT_ROOT_LEVEL; level > 0; --level) {
                const uint64_t entry = table(tables, current)[slot(va, level)];
                const int child = entry ? child_of(tree, entry, level) : -1;
                if (child < 0) return entry ? uint32_t(LBVmCorrupt) : uint32_t(LBPpgttNotMapped);
                current = uint32_t(child);
            }
            uint64_t &leaf = table(tables, current)[slot(va, 0)];
            if (!(leaf & 1)) return LBPpgttNotMapped;
            if (pass) leaf = 0;
        }
    }
    tree->leafCount -= count;
    return LBVmOK;
}

extern "C" uint32_t lb_ppgtt_translate(const LBPpgttTree *tree, const uint64_t *tables,
                                       uint64_t tableBytes, uint64_t gpuAddress,
                                       uint64_t *leafEntry, uint64_t *dmaAddress) {
    const uint32_t status = check_tree(tree, tables, tableBytes);
    if (status) return status;
    if (!leafEntry || !dmaAddress) return LBVmInput;
    if (gpuAddress >= LB_GPU_VA_LIMIT) return LBVmRange;
    uint32_t current = 0;
    for (uint32_t level = LB_PPGTT_ROOT_LEVEL; level > 0; --level) {
        const uint64_t entry = table(tables, current)[slot(gpuAddress, level)];
        if (!entry) return LBPpgttNotMapped;
        const int child = child_of(tree, entry, level);
        if (child < 0) return LBVmCorrupt;
        current = uint32_t(child);
    }
    const uint64_t leaf = table(tables, current)[slot(gpuAddress, 0)];
    if (!leaf) return LBPpgttNotMapped;
    if (!valid_leaf(tree, leaf)) return LBVmCorrupt;
    *leafEntry = leaf;
    *dmaAddress = (leaf & LB_PPGTT_ADDRESS_MASK) | (gpuAddress & (LB_GPU_PAGE - 1));
    return LBVmOK;
}

extern "C" uint32_t lb_ppgtt_verify(const LBPpgttTree *tree, const uint64_t *tables,
                                    uint64_t tableBytes, LBPpgttReport *out,
                                    uint32_t outputBytes) {
    if (!valid_span(out, sizeof(*out)) || outputBytes != sizeof(LBPpgttReport)) return LBVmInput;
    const uint32_t status = check_tree(tree, tables, tableBytes);
    if (status) return status;
    if (overlap(out, sizeof(*out), tree, sizeof(*tree)) ||
        overlap(out, sizeof(*out), tables, tableBytes)) return LBVmInput;
    LBPpgttReport report{};
    report.firstBadTable = report.firstBadSlot = UINT32_MAX;
    // Iterative walk: a bounded stack instead of recursion on a kernel stack.
    uint8_t stack[LB_PPGTT_MAX_TABLES];
    uint64_t visited = 1;
    uint32_t depth = 0;
    stack[depth++] = 0;
    uint32_t result = LBVmOK;
    while (depth && result == LBVmOK) {
        const uint32_t current = stack[--depth];
        const uint32_t level = tree->tableLevel[current];
        ++report.tablesReached;
        ++report.tablesPerLevel[level];
        const uint64_t *entries = table(tables, current);
        for (uint32_t s = 0; s < LB_PPGTT_ENTRIES; ++s) {
            const uint64_t entry = entries[s];
            if (!entry) continue;
            bool good;
            if (!level) {
                good = valid_leaf(tree, entry);
                report.leaves += good;
            } else {
                // Root slots above 0 address bits 48 and up, beyond va_bits.
                const int child = level == LB_PPGTT_ROOT_LEVEL && s ? -1 : child_of(tree, entry, level);
                good = child >= 0 && !(visited & (1ull << child));
                if (good) {
                    visited |= 1ull << child;
                    stack[depth++] = uint8_t(child);
                }
            }
            if (!good) {
                report.firstBadTable = current;
                report.firstBadSlot = s;
                result = LBVmCorrupt;
                break;
            }
        }
    }
    if (result == LBVmOK &&
        (report.tablesReached != tree->tablesUsed || report.leaves != tree->leafCount))
        result = LBVmCorrupt;
    *out = report;
    return result;
}
