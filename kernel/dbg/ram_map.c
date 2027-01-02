/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>

#include <tilck/kernel/dbg.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/system_mmap.h>
#include <tilck/kernel/kernel_image.h>
#include <tilck/kernel/test/dbg.h>

#include "dbg_int.h"

/*
 * Our own copy of the map of the memory, with just the RAM. It's made at boot:
 * see dbg_checksum().
 */
struct dbg_ram_map dbg_ram_map;
static u32 ram_map_checksum;

static void add_ram_range(ulong begin, ulong end)
{
    struct dbg_ram_map *const map = &dbg_ram_map;

    if (map->count > 0 && map->ranges[map->count - 1].end == begin) {
        map->ranges[map->count - 1].end = end;
        return;
    }

    /* A range that has no room is RAM that we'll refuse to read: that's safe */
    if (map->count < (u32)ARRAY_SIZE(map->ranges))
        map->ranges[map->count++] = (struct dbg_ram_range) { begin, end };
}

void dbg_save_ram_map(void)
{
    /* We read through the linear mapping of the kernel: no RAM but that one */
    const u64 linear_begin = LIN_VA_TO_PA(BASE_VA);
    const u64 linear_end = linear_begin + LINEAR_MAPPING_SIZE;
    struct mem_region m;

    dbg_ram_map.count = 0;

    for (int i = 0; i < get_mem_regions_count(); i++) {

        get_mem_region(i, &m);

        const u64 begin = MAX(m.addr, linear_begin);
        const u64 end = MIN(m.addr + m.len, linear_end);

        if (begin < end && is_mem_region_ram(&m))
            add_ram_range((ulong)begin, (ulong)end);
    }

    ram_map_checksum = dbg_checksum(&dbg_ram_map, sizeof(dbg_ram_map));
}

bool dbg_check_ram_map(void)
{
    struct dbg_ram_map *const map = &dbg_ram_map;

    if (map->count > 0 && dbg_checksum(map, sizeof(*map)) == ram_map_checksum)
        return true;

    /* What is always there, and we know where it is from the linker */
    map->count = 1;
    map->ranges[0] = (struct dbg_ram_range) {
        .begin = KERNEL_VA_TO_PA(KERNEL_VADDR),
        .end = KERNEL_VA_TO_PA(kimg_end),
    };
    return false;
}

/* It can be garbage, if nobody has called dbg_check_ram_map() yet */
static u32 get_ranges_count(void)
{
    return MIN(dbg_ram_map.count, (u32)ARRAY_SIZE(dbg_ram_map.ranges));
}

bool dbg_is_ram(ulong paddr, size_t len)
{
    for (u32 i = 0; i < get_ranges_count(); i++) {

        const struct dbg_ram_range *const r = &dbg_ram_map.ranges[i];

        if (IN_RANGE(paddr, r->begin, r->end))
            return len <= r->end - paddr;
    }

    return false;
}

bool dbg_has_ram(ulong paddr, size_t len)
{
    for (u32 i = 0; i < get_ranges_count(); i++) {

        const struct dbg_ram_range *const r = &dbg_ram_map.ranges[i];

        if (r->begin < paddr + len && paddr < r->end)
            return true;
    }

    return false;
}
