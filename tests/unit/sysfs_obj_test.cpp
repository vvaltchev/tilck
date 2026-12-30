/* SPDX-License-Identifier: BSD-2-Clause */

#include <functional>
#include <string>

#include "vfs_test.h"

extern "C" {
    #include <tilck/kernel/kmalloc.h>
    #include <tilck/kernel/kmalloc_debug.h>
    #include <tilck/mods/sysfs.h>
    #include <tilck/mods/sysfs_utils.h>
}

using namespace std;

/*
 * The functions that create the objects of sysfs, when they fail: they leave
 * nothing allocated, and free each block with the size that it has. A free with
 * another size is a panic: without DEBUG_CHECKS, a wrong amount in use.
 */
class sysfs_obj : public vfs_test_base {

protected:

    struct mnt_fs *fs;
    struct sysobj *root;
    struct sysobj_prop prop_a, prop_b;
    struct sysobj_prop *props[3];
    struct sysobj_type type;
    ulong val;

    void SetUp() override {

        vfs_test_base::SetUp();

        val = 0;
        prop_a = { "a", &sysobj_ptype_rw_ulong };
        prop_b = { "b", &sysobj_ptype_rw_ulong };
        props[0] = &prop_a;
        props[1] = &prop_b;
        props[2] = nullptr;
        type = { "test", props };

        fs = create_sysfs();
        ASSERT_TRUE(fs != nullptr);
        mp_init(fs);

        root = sysfs_create_empty_obj();
        ASSERT_TRUE(root != nullptr);
        ASSERT_EQ(sysfs_register_obj(fs, nullptr, nullptr, root), 0);
    }

    /*
     * Makes each allocation of `func` fail in turn, until it returns true.
     * Returns the number of times it failed.
     */
    int fail_each_alloc(const function<bool()> &func) {

        const size_t used_mem = debug_kmalloc_get_used_mem();
        int failures = 0;

        while (true) {

            debug_kmalloc_inject_fail(failures, 0 /* min_size */);

            if (func())
                break;

            EXPECT_EQ(debug_kmalloc_get_used_mem(), used_mem);
            failures++;
        }

        /* The failure is still armed, for the first allocation from now on */
        EXPECT_TRUE(kmalloc(1) == nullptr);
        return failures;
    }
};

TEST_F(sysfs_obj, failed_create_obj_leaks_nothing)
{
    const size_t used_mem = debug_kmalloc_get_used_mem();
    struct sysobj *obj;
    int failures;

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    failures = fail_each_alloc([&] {
        obj = sysfs_create_obj(&type, nullptr, &val, &val);
        return obj != nullptr;
    });

    /* The array with the data of the properties, and the object */
    EXPECT_EQ(failures, 2);
    sysfs_destroy_unregistered_obj(obj);
    EXPECT_EQ(debug_kmalloc_get_used_mem(), used_mem);
}

TEST_F(sysfs_obj, failed_create_custom_obj_leaks_nothing)
{
    const size_t used_mem = debug_kmalloc_get_used_mem();
    struct sysobj *obj;
    int failures;

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    failures = fail_each_alloc([&] {

        obj = sysfs_create_custom_obj("custom",
                                      nullptr,           /* hooks */
                                      &prop_a, &val,
                                      &prop_b, &val,
                                      nullptr);

        return obj != nullptr;
    });

    /* The object, its type, and the two arrays: the properties, their data */
    EXPECT_EQ(failures, 4);
    sysfs_destroy_unregistered_obj(obj);
    EXPECT_EQ(debug_kmalloc_get_used_mem(), used_mem);
}

/*
 * A symlink with the name of something else is not created. Its path can have
 * any length: also one that, without the final 0, needs a smaller block.
 */
TEST_F(sysfs_obj, failed_symlink_leaks_nothing)
{
    struct sysobj *const dir = sysfs_create_empty_obj();

    ASSERT_TRUE(dir != nullptr);
    ASSERT_EQ(sysfs_register_obj(fs, root, "dir", dir), 0);

    for (size_t len = 1; len <= 64; len++) {

        struct sysobj *const obj = sysfs_create_empty_obj();
        const string name(len, 'x');
        size_t used_mem;

        ASSERT_TRUE(obj != nullptr);
        ASSERT_EQ(sysfs_register_obj(fs, root, name.c_str(), obj), 0);

        used_mem = debug_kmalloc_get_used_mem();
        EXPECT_EQ(sysfs_symlink_obj(fs, dir, "..", obj), -EEXIST);
        EXPECT_EQ(debug_kmalloc_get_used_mem(), used_mem);
    }
}
