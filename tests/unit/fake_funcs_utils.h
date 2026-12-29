/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

extern "C" {

    #include <tilck/common/basic_defs.h>

    void initialize_test_kernel_heap();
    extern bool mock_kmalloc;
    extern bool suppress_printk;
    extern int printk_end_drawing_calls;   /* the draw units ended */
}
