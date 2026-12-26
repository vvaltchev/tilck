/* SPDX-License-Identifier: BSD-2-Clause */

#include <functional>
#include <string>
#include <vector>

#include <fcntl.h>

#include "vfs_test.h"
#include "user_io_test.h"

extern "C" {
    #include <tilck/common/page_size.h>
}

using namespace std;

/*
 * FAT volumes that no tool writes: each test takes a copy of an image made by
 * mtools (see scripts/templates/build_test_fatpart), damages it in memory and
 * mounts it.
 */

#define TEST_FATPART16_FILE   PROJ_BUILD_DIR "/test_fatpart16"

/* In both the images: a file with one cluster, and what it contains */
#define F1_PATH               "/testdir/dir1/f1"
#define F1_CONTENT            "hello world!\n"

/* In both the images: a directory with more than one cluster */
#define MANYFILES_PATH        "/testdir/manyfiles"

/* "User" memory for getdents64(): see user_io_test.h */
alignas(PAGE_SIZE) static char dents_buf[PAGE_SIZE];

static bool user_mem_available()
{
    return is_test_user_mem(dents_buf, sizeof(dents_buf));
}

class fat_image : public vfs_test_base {

protected:

    vector<char> image;
    struct fat_volume volume;
    struct mnt_fs *fs = nullptr;

    void TearDown() override {
        umount();
        vfs_test_base::TearDown();
    }

    void load_image(const char *file) {

        size_t size;
        const char *buf = load_once_file(file, &size);

        umount();
        image.assign(buf, buf + size);
    }

    struct fat_hdr *hdr() {
        return (struct fat_hdr *)image.data();
    }

    struct fat32_header2 *hdr32() {
        return (struct fat32_header2 *)(hdr() + 1);
    }

    /* Mounts the first `size` bytes of the image, by default all of them */
    bool mount(size_t size = 0) {

        umount();
        fs = fat_mount_ramdisk(image.data(), size ? size : image.size(), 0);

        if (fs)
            mp_init(fs);

        return !!fs;
    }

    /* Gives back to the image the free clusters that it does not have */
    void untruncate_image() {

        const u32 end = fat_get_TotSec(hdr()) * fat_get_sector_size(hdr());

        umount();
        image.resize(end + PAGE_SIZE);
    }

    const struct fat_volume *vol() {
        EXPECT_STREQ(fat_open_volume(&volume, hdr(), image.size()), nullptr);
        return &volume;
    }

    struct fat_entry *find(const char *path, int *err = nullptr) {
        return fat_search_entry(vol(), path, err);
    }

    u32 end_of_chain() {
        return fat_get_type(hdr()) == fat16_type ? 0xffff : 0x0fffffff;
    }

    /* The number after the one of the last cluster of the volume */
    u32 end_cluster() {
        return fat_get_cluster_count(hdr()) + 2;
    }

    /* What the FAT must not have for a cluster that is in a chain */
    vector<u32> bad_next_clusters() {
        return {
            0,                       /* a free cluster */
            1,                       /* a reserved number */
            end_cluster() - 1,       /* not in the image */
            end_cluster(),           /* out of range */
            end_of_chain() == 0xffff ? 0xfff7u : 0x0ffffff7u, /* a bad one */
        };
    }

    u32 get_fat(u32 clu) {
        return fat_read_fat_entry(hdr(), fat_get_type(hdr()), 0, clu);
    }

    void set_fat(u32 clu, u32 val) {
        fat_write_fat_entry(hdr(), fat_get_type(hdr()), 0, clu, val);
    }

    void *cluster_data(u32 clu) {
        return fat_get_pointer_to_cluster_data(hdr(), clu);
    }

    /* Moves the only cluster of a file to the cluster `clu` */
    void move_file(const char *path, u32 clu) {

        struct fat_entry *e = find(path);
        const u32 old_clu = fat_get_first_cluster(e);

        ASSERT_EQ(get_fat(old_clu), end_of_chain());
        memcpy(cluster_data(clu),
               cluster_data(old_clu),
               fat_get_cluster_size(hdr()));

        set_fat(old_clu, 0);
        set_fat(clu, end_of_chain());
        fat_set_first_cluster(e, clu);
    }

    /*
     * Lists a directory of the mounted volume with calls of getdents64(), until
     * one returns 0 (the end) or an error, which is returned.
     */
    int list_dir(const char *path, vector<string> &names) {

        fs_handle h;
        int rc;

        names.clear();

        if ((rc = vfs_open(path, &h, O_RDONLY, 0)))
            return rc;

        while (true) {

            rc = vfs_getdents64(h,
                                (struct linux_dirent64 *)dents_buf,
                                sizeof(dents_buf));

            if (rc <= 0)
                break;

            for (int off = 0; off < rc; ) {
                auto *de = (struct linux_dirent64 *)(dents_buf + off);
                names.push_back(de->d_name);
                off += de->d_reclen;
            }
        }

        vfs_close(h);
        return rc;
    }

    string read_file(const char *path) {

        string res(100, 0);
        struct fat_entry *e = find(path);

        if (!e)
            return "<not found>";

        res.resize(fat_read_whole_file(vol(), e, &res[0], res.size()));
        return res;
    }

    void umount() {

        if (fs)
            fat_umount_ramdisk(fs);

        fs = nullptr;
    }
};

TEST_F(fat_image, bad_header_is_refused)
{
    struct bad_header {
        const char *what;
        function<void(struct fat_hdr *, struct fat32_header2 *)> damage;
    };

    typedef struct fat_hdr hdr_t;
    typedef struct fat32_header2 hdr32_t;

    static const vector<bad_header> any_type = {
        { "sector size 0",
          [](hdr_t *h, hdr32_t *h2) { h->BPB_BytsPerSec = 0; } },
        { "sector size 520",
          [](hdr_t *h, hdr32_t *h2) { h->BPB_BytsPerSec = 520; } },
        { "cluster size 0",
          [](hdr_t *h, hdr32_t *h2) { h->BPB_SecPerClus = 0; } },
        { "cluster size 3",
          [](hdr_t *h, hdr32_t *h2) { h->BPB_SecPerClus = 3; } },
        { "no reserved sectors",
          [](hdr_t *h, hdr32_t *h2) { h->BPB_RsvdSecCnt = 0; } },
        { "no FAT",
          [](hdr_t *h, hdr32_t *h2) { h->BPB_NumFATs = 0; } },
        { "no sectors at all",
          [](hdr_t *h, hdr32_t *h2) {
              h->BPB_TotSec16 = 0;
              h->BPB_TotSec32 = 0;
          } },
        { "only the metadata",
          [](hdr_t *h, hdr32_t *h2) {
              h->BPB_TotSec16 = (u16)fat_get_first_data_sector(h);
          } },
        { "less than the metadata",
          [](hdr_t *h, hdr32_t *h2) { h->BPB_TotSec16 = 10; } },
        { "a FAT12",
          [](hdr_t *h, hdr32_t *h2) {
              h->BPB_TotSec16 = (u16)(fat_get_first_data_sector(h) + 4084);
          } },
    };

    static const vector<bad_header> fat16_only = {
        { "FAT of 0 sectors",
          [](hdr_t *h, hdr32_t *h2) {
              h->BPB_FATSz16 = 0;
              h2->BPB_FATSz32 = 0;
          } },
        { "no root directory",
          [](hdr_t *h, hdr32_t *h2) { h->BPB_RootEntCnt = 0; } },
        { "more clusters than a FAT16 can have",
          [](hdr_t *h, hdr32_t *h2) {
              h->BPB_TotSec16 = 0;
              h->BPB_TotSec32 = 100 * 1000;
          } },
    };

    static const vector<bad_header> fat32_only = {
        { "FAT of 0 sectors",
          [](hdr_t *h, hdr32_t *h2) { h2->BPB_FATSz32 = 0; } },
        { "fewer clusters than a FAT32 can have",
          [](hdr_t *h, hdr32_t *h2) {
              h->BPB_TotSec16 = 0;
              h->BPB_TotSec32 = fat_get_first_data_sector(h) + 65524;
          } },
        { "the size of the FATs is over 32 bits",
          [](hdr_t *h, hdr32_t *h2) {
              h->BPB_NumFATs = 2;
              h2->BPB_FATSz32 = 1u << 31;
          } },
    };

    auto check = [&](const char *file, const vector<bad_header> &cases) {

        load_image(file);
        EXPECT_TRUE(mount()) << file;

        for (const bad_header &c : cases) {
            load_image(file);
            c.damage(hdr(), hdr32());
            EXPECT_FALSE(mount()) << file << ": " << c.what;
        }
    };

    check(TEST_FATPART16_FILE, any_type);
    check(TEST_FATPART16_FILE, fat16_only);
    check(TEST_FATPART_FILE, any_type);
    check(TEST_FATPART_FILE, fat32_only);
}

/* The free clusters at the end can be left out of the image, nothing else */
TEST_F(fat_image, image_without_all_the_metadata_is_refused)
{
    for (const char *file : { TEST_FATPART16_FILE, TEST_FATPART_FILE }) {

        load_image(file);

        const size_t data_off =
            fat_get_first_data_sector(hdr()) * fat_get_sector_size(hdr());

        EXPECT_FALSE(mount(data_off / 2)) << file;
        EXPECT_FALSE(mount(data_off)) << file;
        EXPECT_TRUE(mount(data_off + fat_get_sector_size(hdr()))) << file;
    }
}

/* The clusters go from 2 to the count of them plus 1 */
TEST_F(fat_image, last_clusters_count_as_the_others)
{
    for (const char *file : { TEST_FATPART16_FILE, TEST_FATPART_FILE }) {

        load_image(file);
        untruncate_image();

        const u32 bps = fat_get_sector_size(hdr());
        const u32 end = fat_get_cluster_count(hdr()) + 2;
        const u32 end_off = fat_get_sector_for_cluster(hdr(), end) * bps;

        for (u32 clu : { end - 1, end - 2, end - 3 }) {

            move_file(F1_PATH, clu);
            EXPECT_EQ(fat_calculate_used_bytes(hdr()),
                      end_off - (end - clu - 1) * bps + bps)
                << file << ": the last cluster in use is " << clu
                << ", the end is " << end;
        }

        /* No free cluster but the last one */
        for (u32 clu = 2; clu < end - 1; clu++) {
            if (!get_fat(clu))
                set_fat(clu, end_of_chain());
        }

        EXPECT_EQ(fat_get_first_free_cluster_off(hdr()), end_off) << file;

        /* No free cluster at all: there is nothing to do for the compaction */
        move_file(F1_PATH, end - 1);
        set_fat(end - 3, end_of_chain());
        EXPECT_EQ(fat_get_first_free_cluster_off(hdr()), end_off + bps);

        const vector<char> before = image;
        EXPECT_TRUE(fat_compact_clusters(vol()));
        EXPECT_EQ(image, before) << file;
        EXPECT_EQ(read_file(F1_PATH), F1_CONTENT);
    }
}

/* Moving the data area, to align it, must not lose the clusters at its end */
TEST_F(fat_image, alignment_keeps_all_the_clusters)
{
    for (const char *file : { TEST_FATPART16_FILE, TEST_FATPART_FILE }) {

        load_image(file);
        untruncate_image();

        const u32 count = fat_get_cluster_count(hdr());
        const enum fat_type ft = fat_get_type(hdr());

        move_file(F1_PATH, count + 1);
        ASSERT_FALSE(fat_is_first_data_sector_aligned(hdr(), PAGE_SIZE));
        fat_align_first_data_sector(hdr(), PAGE_SIZE);
        EXPECT_TRUE(fat_is_first_data_sector_aligned(hdr(), PAGE_SIZE));

        EXPECT_EQ(fat_get_cluster_count(hdr()), count) << file;
        EXPECT_EQ(fat_get_type(hdr()), ft) << file;
        EXPECT_EQ(read_file(F1_PATH), F1_CONTENT) << file;
    }
}

TEST_F(fat_image, bad_root_cluster_is_refused)
{
    load_image(TEST_FATPART_FILE);

    const u32 end = fat_get_cluster_count(hdr()) + 2;
    const u32 in_use = fat_calculate_used_bytes(hdr());
    const u32 first_out_of_image =
        2 + (in_use - fat_get_first_data_sector(hdr()) * 512) / 512;

    for (u32 clu : { 0u, 1u, first_out_of_image, end, 0x0ffffff7u, ~0u }) {
        hdr32()->BPB_RootClus = clu;
        EXPECT_FALSE(mount()) << "root cluster " << clu;
    }
}

TEST_F(fat_image, damaged_chain_of_a_directory)
{
    vector<string> names, all_names;

    if (!user_mem_available())
        GTEST_SKIP() << "static data above BASE_VA on this host";

    for (const char *file : { TEST_FATPART16_FILE, TEST_FATPART_FILE }) {

        load_image(file);
        ASSERT_TRUE(mount());
        ASSERT_EQ(list_dir(MANYFILES_PATH, all_names), 0);
        ASSERT_EQ(all_names.size(), 22u); /* with "." and ".." */

        const string last = string(MANYFILES_PATH "/") + all_names.back();
        const u32 clu = fat_get_first_cluster(find(MANYFILES_PATH));

        vector<u32> bad_next = bad_next_clusters();
        bad_next.push_back(clu); /* a loop */

        for (u32 next : bad_next) {

            SCOPED_TRACE(string(file) + ": next cluster " + to_string(next));
            struct k_stat64 st;
            int err = 0;

            set_fat(clu, next);

            /* The first cluster is there, and the first call gives it */
            EXPECT_EQ(list_dir(MANYFILES_PATH, names), -EIO);
            EXPECT_GE(names.size(), 2u);
            EXPECT_EQ(names[0], ".");

            /* The VFS gets no errors from the lookup of a name */
            EXPECT_EQ(vfs_stat64(last.c_str(), &st, true), -ENOENT);
            EXPECT_EQ(vfs_stat64(MANYFILES_PATH "/..", &st, true), 0);

            EXPECT_TRUE(find(last.c_str(), &err) == nullptr);
            EXPECT_EQ(err, -EIO);
        }
    }
}

TEST_F(fat_image, bad_first_cluster_of_a_directory)
{
    vector<string> names;

    if (!user_mem_available())
        GTEST_SKIP() << "static data above BASE_VA on this host";

    for (const char *file : { TEST_FATPART16_FILE, TEST_FATPART_FILE }) {

        load_image(file);
        ASSERT_TRUE(mount());

        for (u32 clu : { 1u, end_cluster() - 1, end_cluster(), 0x0ffffff7u }) {

            SCOPED_TRACE(string(file) + ": cluster " + to_string(clu));
            struct k_stat64 st;
            int err = 0;

            fat_set_first_cluster(find("/testdir/dir1"), clu);
            EXPECT_EQ(list_dir("/testdir/dir1", names), -EIO);
            EXPECT_EQ(names.size(), 0u);
            EXPECT_EQ(vfs_stat64(F1_PATH, &st, true), -ENOENT);
            EXPECT_TRUE(find(F1_PATH, &err) == nullptr);
            EXPECT_EQ(err, -EIO);
        }
    }
}

/* fat_read_whole_file() is the read of the bootloaders */
TEST_F(fat_image, read_whole_file_with_a_damaged_chain)
{
    vector<char> buf(MB);

    for (const char *file : { TEST_FATPART16_FILE, TEST_FATPART_FILE }) {

        load_image(file);

        struct fat_entry *e = find("/bigfile");
        const u32 clu = fat_get_first_cluster(e);
        const u32 next = get_fat(clu);
        const size_t clu_size = fat_get_cluster_size(hdr());

        ASSERT_EQ(fat_read_whole_file(vol(), e, buf.data(), MB), (size_t)MB);

        for (u32 bad : bad_next_clusters()) {
            set_fat(clu, bad);
            EXPECT_EQ(fat_read_whole_file(vol(), e, buf.data(), MB), clu_size)
                << file << ": next cluster " << bad;
        }

        set_fat(clu, next);
        fat_set_first_cluster(e, 0);
        EXPECT_EQ(fat_read_whole_file(vol(), e, buf.data(), MB), 0u);
    }
}

/* A loop ends when it has more clusters than the volume */
TEST_F(fat_image, read_whole_file_with_a_loop)
{
    for (const char *file : { TEST_FATPART16_FILE, TEST_FATPART_FILE }) {

        load_image(file);

        struct fat_entry *e = find("/bigfile");
        const u32 clu = fat_get_first_cluster(e);
        const size_t in_memory =
            (vol()->end_cluster - 2) * fat_get_cluster_size(hdr());

        vector<char> buf(8 * MB);
        e->DIR_FileSize = buf.size();
        set_fat(clu, clu);

        ASSERT_LT(in_memory, buf.size());
        EXPECT_EQ(fat_read_whole_file(vol(), e, buf.data(), buf.size()),
                  in_memory) << file;
    }
}

/* A read gives what comes before the damage, and the next one fails */
TEST_F(fat_image, read_of_a_file_with_a_damaged_chain)
{
    vector<char> buf(16 * KB), good(16 * KB);
    fs_handle h;

    for (const char *file : { TEST_FATPART16_FILE, TEST_FATPART_FILE }) {

        load_image(file);
        ASSERT_TRUE(mount());

        struct fat_entry *e = find("/bigfile");
        const u32 clu = fat_get_first_cluster(e);
        const u32 next = get_fat(clu);
        const ssize_t clu_size = fat_get_cluster_size(hdr());
        vector<u32> bad_next = bad_next_clusters();

        bad_next.push_back(end_of_chain()); /* the size is not the right one */
        ASSERT_EQ(vfs_open("/bigfile", &h, 0, O_RDONLY), 0);
        ASSERT_EQ(vfs_read(h, good.data(), good.size()), (ssize_t)good.size());

        for (u32 bad : bad_next) {

            SCOPED_TRACE(string(file) + ": next cluster " + to_string(bad));
            set_fat(clu, bad);

            ASSERT_EQ(vfs_seek(h, 10, SEEK_SET), 10);
            EXPECT_EQ(vfs_read(h, buf.data(), buf.size()), clu_size - 10);
            EXPECT_EQ(memcmp(buf.data(), &good[10], clu_size - 10), 0);
            EXPECT_EQ(vfs_read(h, buf.data(), buf.size()), -EIO);
            EXPECT_EQ(vfs_read(h, buf.data(), buf.size()), -EIO);
            EXPECT_EQ(vfs_seek(h, 0, SEEK_CUR), clu_size);

            /* As on Linux, a seek does not look for the cluster */
            EXPECT_EQ(vfs_seek(h, 5 * clu_size, SEEK_SET), 5 * clu_size);
            EXPECT_EQ(vfs_read(h, buf.data(), buf.size()), -EIO);

            /* The first cluster is still good */
            ASSERT_EQ(vfs_seek(h, 0, SEEK_SET), 0);
            EXPECT_EQ(vfs_read(h, buf.data(), 100), 100);
            EXPECT_EQ(memcmp(buf.data(), good.data(), 100), 0);

            /* With the right cluster, everything works again */
            set_fat(clu, next);
            ASSERT_EQ(vfs_seek(h, clu_size, SEEK_SET), clu_size);
            EXPECT_EQ(vfs_read(h, buf.data(), 100), 100);
            EXPECT_EQ(memcmp(buf.data(), &good[clu_size], 100), 0);
        }

        vfs_close(h);

        for (u32 bad : { 0u, 1u, end_cluster() - 1, end_cluster() }) {
            fat_set_first_cluster(e, bad);
            ASSERT_EQ(vfs_open("/bigfile", &h, 0, O_RDONLY), 0);
            EXPECT_EQ(vfs_read(h, buf.data(), 100), -EIO) << bad;
            vfs_close(h);
        }
    }
}

TEST_F(fat_image, read_of_a_file_with_a_loop)
{
    vector<char> buf(16 * KB);
    fs_handle h;
    ssize_t rc;

    for (const char *file : { TEST_FATPART16_FILE, TEST_FATPART_FILE }) {

        load_image(file);
        ASSERT_TRUE(mount());

        struct fat_entry *e = find("/bigfile");
        const u32 clu = fat_get_first_cluster(e);
        const ssize_t in_memory =
            (vol()->end_cluster - 2) * fat_get_cluster_size(hdr());
        ssize_t tot = 0;

        e->DIR_FileSize = 1024 * MB;
        set_fat(clu, clu);
        ASSERT_EQ(vfs_open("/bigfile", &h, 0, O_RDONLY), 0);

        while ((rc = vfs_read(h, buf.data(), buf.size())) > 0)
            tot += rc;

        EXPECT_EQ(rc, -EIO) << file;
        EXPECT_EQ(tot, in_memory) << file;

        EXPECT_EQ(vfs_seek(h, -1, SEEK_END), (offt)(1024 * MB - 1));
        EXPECT_EQ(vfs_read(h, buf.data(), 1), -EIO);
        vfs_close(h);
    }
}

/* The bootloaders move the clusters of the ramdisk, to leave no free ones */
TEST_F(fat_image, compaction)
{
    for (const char *file : { TEST_FATPART16_FILE, TEST_FATPART_FILE }) {

        load_image(file);

        struct fat_entry *big = find("/bigfile");
        vector<char> before(big->DIR_FileSize), after(big->DIR_FileSize);

        ASSERT_EQ(fat_read_whole_file(vol(), big, &before[0], before.size()),
                  before.size());

        /* Make a hole at the beginning: the content of that file is lost */
        const u32 hole = fat_get_first_cluster(find(F1_PATH));
        set_fat(hole, 0);
        fat_set_first_cluster(find(F1_PATH), 0);

        ASSERT_LT(fat_get_first_free_cluster_off(hdr()),
                  fat_calculate_used_bytes(hdr()));

        EXPECT_TRUE(fat_compact_clusters(vol())) << file;
        EXPECT_EQ(fat_get_first_free_cluster_off(hdr()),
                  fat_calculate_used_bytes(hdr())) << file;

        big = find("/bigfile");
        ASSERT_EQ(fat_read_whole_file(vol(), big, &after[0], after.size()),
                  after.size());
        EXPECT_TRUE(before == after) << file;
    }
}

TEST_F(fat_image, compaction_of_a_damaged_image)
{
    for (const char *file : { TEST_FATPART16_FILE, TEST_FATPART_FILE }) {

        load_image(file);

        const u32 big_clu = fat_get_first_cluster(find("/bigfile"));
        const u32 testdir_clu = fat_get_first_cluster(find("/testdir"));
        vector<u32> bad_next = bad_next_clusters();

        bad_next.push_back(big_clu); /* a loop */

        for (u32 next : bad_next) {

            load_image(file);
            set_fat(big_clu, next);
            const bool success = fat_compact_clusters(vol());

            /*
             * With 0, the first cluster of the file is a free one: another file
             * might have been moved there before, and that is not detected.
             */
            if (next != 0) {
                EXPECT_FALSE(success) << file << ": next cluster " << next;
            }
        }

        /* A directory inside itself: good chains, but a tree with no end */
        load_image(file);
        fat_set_first_cluster(find("/testdir/dir1"), testdir_clu);
        EXPECT_FALSE(fat_compact_clusters(vol())) << file;
    }
}
