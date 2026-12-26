/* SPDX-License-Identifier: BSD-2-Clause */

#include <functional>
#include <string>
#include <vector>

#include "vfs_test.h"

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

class fat_image : public vfs_test_base {

protected:

    vector<char> image;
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

    struct fat_entry *find(const char *path) {
        return fat_search_entry(hdr(), fat_unknown, path, nullptr);
    }

    u32 end_of_chain() {
        return fat_get_type(hdr()) == fat16_type ? 0xffff : 0x0fffffff;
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

    string read_file(const char *path) {

        string res(100, 0);
        struct fat_entry *e = find(path);

        if (!e)
            return "<not found>";

        res.resize(fat_read_whole_file(hdr(), e, &res[0], res.size()));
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
        fat_compact_clusters(hdr());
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
