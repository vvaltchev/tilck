/* SPDX-License-Identifier: BSD-2-Clause */

#include <functional>
#include <string>
#include <vector>

#include "vfs_test.h"

using namespace std;

/*
 * FAT volumes that no tool writes: each test takes a copy of an image made by
 * mtools (see scripts/templates/build_test_fatpart), damages it in memory and
 * mounts it.
 */

#define TEST_FATPART16_FILE   PROJ_BUILD_DIR "/test_fatpart16"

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
