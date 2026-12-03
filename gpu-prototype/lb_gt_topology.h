// SPDX-License-Identifier: GPL-3.0-only
// Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
// Graphics-GT fuse topology for graphics 20.04 (xe_gt_topology_init and
// read_compute_fuses_from_reg in MIT-licensed Linux v6.17 xe_gt_topology.c,
// xe_hw_engine.c and regs/xe_gt_regs.h, Intel). Decoding only; reads happen
// in the caller under a held forcewake.
#pragma once
#include "lnl_platform.h"

// Read order of LBGtTopology::raw.
constexpr uint32_t LB_TOPO_FUSE4 = 0x9114, LB_TOPO_MIRROR_FUSE3 = 0x9118, LB_TOPO_EU_ENABLE = 0x9134;
constexpr uint32_t LB_TOPO_GEOMETRY_DSS = 0x913c, LB_TOPO_COMPUTE_DSS = 0x9144;
constexpr uint32_t LB_TOPO_REGISTERS = 5;
constexpr uint32_t LB_TOPO_NOT_READ = 0xFFFFFFFF;

// Graphics 20: one geometry and one compute DSS register, SIMD16 EUs (one bit
// per EU), CCS from FUSE4[19:16], L3 nodes from MIRROR_FUSE3[31:16] with
// banks per node from [7:4].
struct LBGtTopology {
    uint32_t raw[LB_TOPO_REGISTERS];
    uint32_t geometryDss, computeDss, euPerDss, ccsMask;
    uint32_t l3NodeMask, l3BankPattern, l3Banks, totalEus;
};
static_assert(sizeof(LBGtTopology) == 52, "GT topology ABI");

extern "C" {
LNL_API const uint32_t *lb_gt_topology_registers();
LNL_API int lb_gt_topology_register_allowed(uint32_t offset);
// Fills the derived fields from raw[]; 0 on success, 1 for bad input.
LNL_API uint32_t lb_gt_topology_decode(LBGtTopology *topology);
}
