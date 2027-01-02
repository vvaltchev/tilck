/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck/common/basic_defs.h>

/*
 * For the copies that we make at boot, when nothing is broken yet: before we
 * look at them, the kernel may have written anywhere. `size` has to be a
 * multiple of 4.
 */
static inline u32 dbg_checksum(const void *data, size_t size)
{
    const u32 *const words = data;
    u32 sum = 0;

    /* With the rotation, the order of the words matters too */
    for (size_t i = 0; i < size / sizeof(u32); i++)
        sum = ((sum << 5) | (sum >> 27)) ^ words[i];

    return sum;
}
