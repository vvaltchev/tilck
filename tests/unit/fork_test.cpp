/* SPDX-License-Identifier: BSD-2-Clause */

#include <gtest/gtest.h>

extern "C" {
    #include <tilck/kernel/process.h>
    #include <tilck/kernel/test/fork.h>
}

/* One more reference for each descriptor, also when two have the same file */
TEST(fork_retain_all_handles, one_for_each_descriptor)
{
    process pi = {};
    fs_handle_base handles[2] = {};

    for (auto &hb : handles)
        atomic_store(&hb.ref_count, 1);

    retain_obj(&handles[1]);
    pi.handles[0] = &handles[0];
    pi.handles[3] = &handles[1];
    pi.handles[KRN_MAX_HANDLES - 1] = &handles[1];

    fork_retain_all_handles(&pi);
    EXPECT_EQ(get_ref_count(&handles[0]), 2);
    EXPECT_EQ(get_ref_count(&handles[1]), 4);
    EXPECT_EQ(pi.handles[0], &handles[0]);
    EXPECT_EQ(pi.handles[1], nullptr);
    EXPECT_EQ(pi.handles[3], &handles[1]);
}
