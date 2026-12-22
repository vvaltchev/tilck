/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

#include "mocking.h"

extern "C" {
    #include <tilck/common/basic_defs.h>
    #include <tilck/kernel/io_cursor.h>

    /* Fault-injection knob of the arch_user_copy() fake (asm_fake_funcs.c). */
    void set_user_copy_fault(ulong lo, ulong hi, int fault_after);
}

/*
 * What the tests of a file system with a user cursor need.
 *
 * "User" memory: a pointer is user memory when it is below BASE_VA, which in
 * the unit tests is the start of the kernel's test heap, allocated at run
 * time; the test binary's own static data lies below it. The tests keep their
 * user buffers there, and skip if a host lays its memory out otherwise.
 *
 * The upfront walk inspects the page tables of a real process: here, there is
 * none. The walk is checked by its own tests; these ones check what a file
 * system does with a user cursor, so the walk lets everything through.
 */
class NoWalk : public KernelSingleton {
public:

    int user_prepare_range(void *va, size_t len, bool write) override {
        return 0;
    }
};

static inline bool is_test_user_mem(const void *p, size_t len)
{
    return (ulong)p + len <= BASE_VA;
}
