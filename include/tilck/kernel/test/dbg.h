/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck/common/basic_defs.h>
#include <tilck/kernel/dbg.h>

struct dbg_ram_range {
    ulong begin;        /* physical addresses */
    ulong end;
};

struct dbg_ram_map {
    u32 count;
    struct dbg_ram_range ranges[32];
};

extern struct dbg_ram_map dbg_ram_map;
