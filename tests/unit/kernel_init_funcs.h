/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

extern "C" {

    #include <tilck/common/basic_defs.h>

    void init_pageframe_allocator();
    void init_kmalloc();
    void init_worker_threads();
    void init_kmalloc_for_tests();

    /*
     * Fault-injection knob of the map_page() fake (mm_fakes.cpp): it maps
     * `pages` more pages, then it is out of memory, and so is the fake of
     * make_ptables_private(). No limit if negative.
     */
    void set_map_page_limit(int pages);
}

