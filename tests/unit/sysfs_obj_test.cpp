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

TEST_F(sysfs_obj, failed_register_obj_leaks_nothing)
{
    struct sysobj *const obj = sysfs_create_obj(&type, nullptr, &val, &val);
    struct k_stat64 st;
    int failures;

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    ASSERT_TRUE(obj != nullptr);

    failures = fail_each_alloc([&] {

        if (!sysfs_register_obj(fs, root, "obj", obj))
            return true;

        EXPECT_EQ(vfs_stat64("/obj", &st, true), -ENOENT);
        return false;
    });

    /* The inode and the entry of the directory, "a" and "b"; "." and ".." */
    EXPECT_EQ(failures, 8);
    EXPECT_EQ(vfs_stat64("/obj/a", &st, true), 0);
    EXPECT_EQ(vfs_stat64("/obj/b", &st, true), 0);
}

/*
 * An object is not registered if its name is in use, or if two properties of it
 * have the same one. After that, it can be registered with good names.
 */
TEST_F(sysfs_obj, register_obj_with_a_name_in_use)
{
    struct sysobj *const obj = sysfs_create_obj(&type, nullptr, &val, &val);
    struct sysobj *const obj2 = sysfs_create_obj(&type, nullptr, &val, &val);
    struct k_stat64 st;
    size_t used_mem;

    ASSERT_TRUE(obj != nullptr);
    ASSERT_TRUE(obj2 != nullptr);
    ASSERT_EQ(sysfs_register_obj(fs, root, "obj", obj), 0);

    used_mem = debug_kmalloc_get_used_mem();
    EXPECT_EQ(sysfs_register_obj(fs, root, "obj", obj2), -EEXIST);
    EXPECT_EQ(debug_kmalloc_get_used_mem(), used_mem);

    prop_b.name = prop_a.name;
    EXPECT_EQ(sysfs_register_obj(fs, root, "obj2", obj2), -EEXIST);
    EXPECT_EQ(debug_kmalloc_get_used_mem(), used_mem);
    EXPECT_EQ(vfs_stat64("/obj2", &st, true), -ENOENT);

    prop_b.name = "b";
    EXPECT_EQ(sysfs_register_obj(fs, root, "obj2", obj2), 0);
    EXPECT_EQ(vfs_stat64("/obj2/b", &st, true), 0);
}

/* The same for the root object, whose directory is there from the start */
TEST_F(sysfs_obj, register_root_obj_with_a_name_in_use)
{
    struct sysobj *const obj = sysfs_create_obj(&type, nullptr, &val, &val);
    struct mnt_fs *const fs2 = create_sysfs();
    size_t used_mem;

    ASSERT_TRUE(obj != nullptr);
    ASSERT_TRUE(fs2 != nullptr);

    used_mem = debug_kmalloc_get_used_mem();
    prop_b.name = prop_a.name;
    EXPECT_EQ(sysfs_register_obj(fs2, nullptr, nullptr, obj), -EEXIST);
    EXPECT_EQ(debug_kmalloc_get_used_mem(), used_mem);

    prop_b.name = "b";
    EXPECT_EQ(sysfs_register_obj(fs2, nullptr, nullptr, obj), 0);
}

/* An object can have no properties: it's a directory with no files */
TEST_F(sysfs_obj, obj_with_no_properties)
{
    struct sysobj_prop *no_props[] = { nullptr };
    struct sysobj_type empty_type = { "empty", no_props };
    struct sysobj *obj, *custom;
    struct k_stat64 st;
    size_t used_mem;

    obj = sysfs_create_obj(&empty_type, nullptr);
    custom = sysfs_create_custom_obj("custom", nullptr, nullptr);
    ASSERT_TRUE(obj != nullptr);
    ASSERT_TRUE(custom != nullptr);

    EXPECT_EQ(sysfs_register_obj(fs, root, "obj", obj), 0);
    EXPECT_EQ(sysfs_register_obj(fs, root, "custom", custom), 0);
    EXPECT_EQ(vfs_stat64("/obj", &st, true), 0);
    EXPECT_EQ(vfs_stat64("/custom", &st, true), 0);

    /* The two that are destroyed leave nothing allocated */
    used_mem = debug_kmalloc_get_used_mem();
    obj = sysfs_create_obj(&empty_type, nullptr);
    custom = sysfs_create_custom_obj("custom", nullptr, nullptr);
    ASSERT_TRUE(obj != nullptr);
    ASSERT_TRUE(custom != nullptr);
    sysfs_destroy_unregistered_obj(obj);
    sysfs_destroy_unregistered_obj(custom);
    EXPECT_EQ(debug_kmalloc_get_used_mem(), used_mem);
}
