// SPDX-License-Identifier: GPL-3.0-only
// Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
// Values from Intel MIT source (Linux v6.17 Xe); see lb_gt_topology.h.
#include "lb_gt_topology.h"

namespace {
const uint32_t kRegisters[LB_TOPO_REGISTERS] = {LB_TOPO_FUSE4, LB_TOPO_MIRROR_FUSE3, LB_TOPO_EU_ENABLE,
                                                LB_TOPO_GEOMETRY_DSS, LB_TOPO_COMPUTE_DSS};
uint32_t bits(uint32_t value) {
    uint32_t count = 0;
    for (; value; value &= value - 1) count++;
    return count;
}
}

extern "C" const uint32_t *lb_gt_topology_registers() { return kRegisters; }

extern "C" int lb_gt_topology_register_allowed(uint32_t offset) {
    for (uint32_t reg : kRegisters) if (reg == offset) return 1;
    return 0;
}

extern "C" uint32_t lb_gt_topology_decode(LBGtTopology *t) {
    if (!t) return 1;
    for (uint32_t value : t->raw) if (value == LB_TOPO_NOT_READ) return 1;
    t->ccsMask = (t->raw[0] >> 16) & 0xf;
    t->l3NodeMask = t->raw[1] >> 16;
    t->l3BankPattern = (t->raw[1] >> 4) & 0xf;
    // gen_l3_mask_from_pattern(): the 4-bit bank pattern repeats per enabled node.
    t->l3Banks = bits(t->l3NodeMask) * bits(t->l3BankPattern);
    t->euPerDss = bits(t->raw[2]);
    t->geometryDss = t->raw[3];
    t->computeDss = t->raw[4];
    t->totalEus = bits(t->geometryDss | t->computeDss) * t->euPerDss;
    return 0;
}
