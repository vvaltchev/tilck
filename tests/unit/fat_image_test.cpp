/* SPDX-License-Identifier: BSD-2-Clause */

#include <algorithm>
#include <ctime>
#include <functional>
#include <map>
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
    map<string, u64> inodes;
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

    /* Adds a FAT after the only one that there is: the rest moves forward */
    void add_second_fat() {

        const vector<char> fat = fat_content(0);
        const size_t end = hdr()->BPB_RsvdSecCnt * 512 + fat.size();

        image.insert(image.begin() + end, fat.begin(), fat.end());
        hdr()->BPB_NumFATs = 2;

        if (hdr()->BPB_TotSec16)
            hdr()->BPB_TotSec16 += fat_get_FATSz(hdr());
        else
            hdr()->BPB_TotSec32 += fat_get_FATSz(hdr());
    }

    vector<char> fat_content(int n) {

        const size_t size = fat_get_FATSz(hdr()) * 512;
        const char *const fat = &image[hdr()->BPB_RsvdSecCnt * 512 + n * size];

        return vector<char>(fat, fat + size);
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

    /* The slots of the directory with that first cluster, 0 for the root */
    vector<struct fat_entry *> slots_of(u32 clu) {

        vector<struct fat_entry *> res;
        u32 count = fat_get_dir_entries_per_cluster(hdr());
        struct fat_entry *root = nullptr;
        struct fat_chain chain;

        if (!clu)
            root = fat_get_rootdir(hdr(), fat_get_type(hdr()), &clu);

        if (!clu) {

            for (u32 i = 0; i < hdr()->BPB_RootEntCnt; i++)
                res.push_back(root + i);

            return res;
        }

        EXPECT_TRUE(fat_chain_begin(vol(), &chain, clu));

        do {
            for (u32 i = 0; i < count; i++)
                res.push_back((struct fat_entry *)cluster_data(chain.clu) + i);
        } while (fat_chain_next(vol(), &chain) > 0);

        return res;
    }

    /* The directories in the directory with that first cluster, not "." */
    vector<struct fat_entry *> subdirs_of(u32 clu) {

        vector<struct fat_entry *> res;

        for (struct fat_entry *e : slots_of(clu)) {

            if (!e->DIR_Name[0])
                break;

            if (e->directory && !e->volume_id && e->DIR_Name[0] != '.' &&
                e->DIR_Name[0] != (char)0xe5)
            {
                res.push_back(e);
            }
        }

        return res;
    }

    /* Moves a directory with one cluster, as a tool that knows FAT would do */
    void move_dir(const char *path, u32 clu) {

        move_file(path, clu);
        fat_set_first_cluster(slots_of(clu)[0], clu);

        for (struct fat_entry *e : subdirs_of(clu))
            fat_set_first_cluster(slots_of(fat_get_first_cluster(e))[1], clu);
    }

    /* Checks the "." and the ".." of all the directories inside this one */
    void check_dot_entries(u32 parent = 0) {

        for (struct fat_entry *e : subdirs_of(parent)) {

            const u32 clu = fat_get_first_cluster(e);
            const auto slots = slots_of(clu);
            const string name(e->DIR_Name, sizeof(e->DIR_Name));

            EXPECT_EQ(memcmp(slots[0]->DIR_Name, FAT_DIR_DOT, 11), 0);
            EXPECT_EQ(memcmp(slots[1]->DIR_Name, FAT_DIR_DOT_DOT, 11), 0);
            EXPECT_EQ(fat_get_first_cluster(slots[0]), clu) << name;
            EXPECT_EQ(fat_get_first_cluster(slots[1]), parent) << name;
            check_dot_entries(clu);
        }
    }

    /*
     * Lists a directory of the mounted volume with calls of getdents64(), until
     * one returns 0 (the end) or an error, which is returned. The numbers of
     * the inodes go in `inodes`, by name.
     */
    int list_dir(const char *path, vector<string> &names) {

        fs_handle h;
        int rc;

        names.clear();
        inodes.clear();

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
                inodes[de->d_name] = de->d_ino;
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

    /* Makes /bigfile a directory with these slots in it, as they are */
    void make_dir(const vector<struct fat_entry> &slots) {

        struct fat_entry *e = find("/bigfile");
        const u32 per_cluster = fat_get_dir_entries_per_cluster(hdr());
        struct fat_chain chain;

        e->directory = 1;
        e->DIR_FileSize = 0;
        ASSERT_TRUE(fat_chain_begin(vol(), &chain, fat_get_first_cluster(e)));

        /* One more slot: the mark of the end, which is a zeroed slot */
        for (size_t i = 0; i <= slots.size(); i++) {

            struct fat_entry slot = {};

            if (i > 0 && i % per_cluster == 0) {
                ASSERT_EQ(fat_chain_next(vol(), &chain), 1);
            }

            if (i < slots.size())
                slot = slots[i];

            ((struct fat_entry *)cluster_data(chain.clu))[i % per_cluster] =
                slot;
        }
    }

    /* The names in the directory made by make_dir(), as a program sees them */
    vector<string> list_slots(const vector<struct fat_entry> &slots) {

        vector<string> names;

        make_dir(slots);
        EXPECT_EQ(list_dir("/bigfile", names), 0);
        return names;
    }

    void umount() {

        if (fs)
            fat_umount_ramdisk(fs);

        fs = nullptr;
    }
};

/* The slot of an empty file, without a long name. `name` is as on disk */
static struct fat_entry short_slot(const char *name)
{
    struct fat_entry e = {};
    memcpy(e.DIR_Name, name, sizeof(e.DIR_Name));
    return e;
}

/* The number that ties the parts of a long name to the short name */
static u8 checksum_of(const struct fat_entry &e)
{
    u8 sum = 0;

    for (char c : e.DIR_Name)
        sum = (u8)((sum << 7) | (sum >> 1)) + (u8)c;

    return sum;
}

/* The n-th part, from 1, of a long name: its 13 characters are in `text` */
static struct fat_entry
long_slot(int n, bool last, u8 checksum, const u16string &text)
{
    struct fat_long_entry le = {};
    struct fat_entry e;
    u16 units[13];

    /* The text ends with a zero, if there is space for it, and then 0xffff */
    for (size_t i = 0; i < 13; i++)
        units[i] = i < text.size() ? text[i] : (i == text.size() ? 0 : 0xffff);

    le.LDIR_Ord = (u8)(n | (last ? 0x40 : 0));
    le.LDIR_Attr = 0x0f;
    le.LDIR_Chksum = checksum;
    memcpy(le.LDIR_Name1, &units[0], sizeof(le.LDIR_Name1));
    memcpy(le.LDIR_Name2, &units[5], sizeof(le.LDIR_Name2));
    memcpy(le.LDIR_Name3, &units[11], sizeof(le.LDIR_Name3));

    static_assert(sizeof(le) == sizeof(e), "the slots have one size");
    memcpy(&e, &le, sizeof(e));
    return e;
}

/* All the slots of a file with a long name: the last part of it comes first */
static vector<struct fat_entry>
long_name_slots(const char *short_name, const u16string &name)
{
    const struct fat_entry e = short_slot(short_name);
    const int parts = (int)(name.size() + 12) / 13;
    vector<struct fat_entry> res;

    for (int n = parts; n > 0; n--) {
        res.push_back(long_slot(n,
                                n == parts,
                                checksum_of(e),
                                name.substr((n - 1) * 13, 13)));
    }

    res.push_back(e);
    return res;
}

static struct fat_entry deleted(struct fat_entry e)
{
    e.DIR_Name[0] = (char)0xe5;
    return e;
}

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
        { "the active FAT is not there",
          [](hdr_t *h, hdr32_t *h2) { h2->BPB_ExtFlags = 0x81; } },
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

/*
 * The number 0 is for the root directory, but only in the ".." of a directory
 * that is in it. In any other entry, it would make a tree with no end.
 */
TEST_F(fat_image, directory_that_leads_to_the_root)
{
    vector<string> names;
    struct k_stat64 st;

    if (!user_mem_available())
        GTEST_SKIP() << "static data above BASE_VA on this host";

    for (const char *file : { TEST_FATPART16_FILE, TEST_FATPART_FILE }) {

        vector<u32> root_clusters = { 0 };
        load_image(file);

        if (fat_get_type(hdr()) == fat32_type)
            root_clusters.push_back(hdr32()->BPB_RootClus);

        for (u32 clu : root_clusters) {

            SCOPED_TRACE(string(file) + ": cluster " + to_string(clu));
            int err = 0;

            load_image(file);
            ASSERT_TRUE(mount());
            ASSERT_EQ(vfs_stat64("/", &st, true), 0);
            const auto root_ino = st.st_ino;

            /* In the "..", both of them are good */
            fat_set_first_cluster(find("/testdir/.."), clu);
            ASSERT_EQ(vfs_stat64("/testdir/..", &st, true), 0);
            EXPECT_EQ(st.st_ino, root_ino);
            EXPECT_EQ(vfs_stat64("/testdir/../bigfile", &st, true), 0);
            EXPECT_TRUE(find("/testdir/../bigfile", &err));
            EXPECT_EQ(err, 0);

            /* This directory is there, but nothing can be read from it */
            fat_set_first_cluster(find("/testdir/dir1"), clu);
            EXPECT_EQ(vfs_stat64("/testdir/dir1", &st, true), 0);
            EXPECT_TRUE(S_ISDIR(st.st_mode));
            EXPECT_NE(st.st_ino, root_ino);
            EXPECT_EQ(list_dir("/testdir/dir1", names), -EIO);
            EXPECT_EQ(names.size(), 0u);

            for (const char *path : { F1_PATH, "/testdir/dir1/bigfile" }) {
                EXPECT_EQ(vfs_stat64(path, &st, true), -ENOENT) << path;
                EXPECT_TRUE(find(path, &err) == nullptr) << path;
                EXPECT_EQ(err, -EIO) << path;
            }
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

/*
 * A long name is good only if all its parts are there, in the right order, all
 * for the file that follows. If not, the file has just its short name.
 */
TEST_F(fat_image, parts_of_a_long_name)
{
    typedef vector<string> names_t;

    if (!user_mem_available())
        GTEST_SKIP() << "static data above BASE_VA on this host";

    const struct fat_entry e = short_slot("FILE~1  TXT");
    const u8 sum = checksum_of(e);
    const u16string part1 = u"first-part-13";
    const u16string part2 = u"-the-second-1";
    const u16string part3 = u".txt";
    const string full = "first-part-13-the-second-1.txt";
    const names_t short_only = { "FILE~1.TXT" };

    const struct fat_entry p1 = long_slot(1, false, sum, part1);
    const struct fat_entry p2 = long_slot(2, false, sum, part2);
    const struct fat_entry p3 = long_slot(3, true, sum, part3);

    load_image(TEST_FATPART16_FILE);
    ASSERT_TRUE(mount());

    EXPECT_EQ(list_slots({ p3, p2, p1, e }), names_t({ full }));
    EXPECT_EQ(list_slots(long_name_slots("FILE~1  TXT", part1 + part2 + part3)),
              names_t({ full }));

    /* No space for the end of the name: 13 characters, or 26 */
    EXPECT_EQ(list_slots(long_name_slots("FILE~1  TXT", part1)),
              names_t({ "first-part-13" }));
    EXPECT_EQ(list_slots(long_name_slots("FILE~1  TXT", part1 + part2)),
              names_t({ "first-part-13-the-second-1" }));

    /* The parts are not in order, or some are missing, or there twice */
    EXPECT_EQ(list_slots({ p1, p2, p3, e }), short_only);
    EXPECT_EQ(list_slots({ p3, p1, p2, e }), short_only);
    EXPECT_EQ(list_slots({ p3, p2, e }), short_only);
    EXPECT_EQ(list_slots({ p3, p1, e }), short_only);
    EXPECT_EQ(list_slots({ p2, p1, e }), short_only);
    EXPECT_EQ(list_slots({ p3, p2, p2, p1, e }), short_only);
    EXPECT_EQ(list_slots({ p3, p2, p1, p1, e }), short_only);
    EXPECT_EQ(list_slots({ long_slot(0, true, sum, part1), e }), short_only);

    /* A part of another file, and a part that ends before the last one */
    EXPECT_EQ(list_slots({ p3, long_slot(2, false, sum + 1, part2), p1, e }),
              short_only);
    EXPECT_EQ(list_slots({ p3, long_slot(2, false, sum, u"short"), p1, e }),
              short_only);

    /* The whole name of another file */
    EXPECT_EQ(list_slots({ p3, p2, p1, short_slot("OTHER   TXT") }),
              names_t({ "OTHER.TXT" }));

    /* A new name can start at any point: what comes before is forgotten */
    EXPECT_EQ(list_slots({ p3, p2, p3, p2, p1, e }), names_t({ full }));

    /* A name does not outlive the file that it was for */
    EXPECT_EQ(list_slots({ p3, p2, p1, e, e }),
              names_t({ full, "FILE~1.TXT" }));
}

/* What is left of a deleted file is not for the next one with its short name */
TEST_F(fat_image, parts_of_a_deleted_long_name)
{
    typedef vector<string> names_t;

    if (!user_mem_available())
        GTEST_SKIP() << "static data above BASE_VA on this host";

    const struct fat_entry e = short_slot("FILE~1  TXT");
    const u8 sum = checksum_of(e);
    const struct fat_entry p1 = long_slot(1, false, sum, u"old-name-of-1");
    const struct fat_entry p2 = long_slot(2, true, sum, u"3.txt");
    const struct fat_entry new_p1 = long_slot(1, true, sum, u"new.txt");
    struct fat_entry label = short_slot("A LABEL    ");

    label.volume_id = 1;
    load_image(TEST_FATPART16_FILE);
    ASSERT_TRUE(mount());

    EXPECT_EQ(list_slots({ deleted(p2), deleted(p1), deleted(e), e }),
              names_t({ "FILE~1.TXT" }));
    EXPECT_EQ(list_slots({ deleted(p2), deleted(p1), e }),
              names_t({ "FILE~1.TXT" }));
    EXPECT_EQ(list_slots({ deleted(p2), deleted(p1), new_p1, e }),
              names_t({ "new.txt" }));

    /* The parts are not deleted, but something is between them and the file */
    EXPECT_EQ(list_slots({ p2, p1, deleted(e), e }),
              names_t({ "FILE~1.TXT" }));
    EXPECT_EQ(list_slots({ p2, p1, label, e }), names_t({ "FILE~1.TXT" }));
    EXPECT_EQ(list_slots({ p2, deleted(e), p1, e }),
              names_t({ "FILE~1.TXT" }));
}

/* The longest name has 255 characters, in 20 parts with space for 260 */
TEST_F(fat_image, longest_long_name)
{
    if (!user_mem_available())
        GTEST_SKIP() << "static data above BASE_VA on this host";

    load_image(TEST_FATPART16_FILE);
    ASSERT_TRUE(mount());

    for (size_t len : { 1, 12, 13, 14, 253, 254, 255 }) {
        EXPECT_EQ(list_slots(long_name_slots("FILE~1  TXT",
                                             u16string(len, u'x'))),
                  vector<string>({ string(len, 'x') }));
    }

    for (size_t len : { 256, 257, 259, 260, 273, 63 * 13 }) {
        EXPECT_EQ(list_slots(long_name_slots("FILE~1  TXT",
                                             u16string(len, u'x'))),
                  vector<string>({ "FILE~1.TXT" })) << len;
    }
}

/* Names written by mcopy. In the kernel, all the names are in UTF-8 */
TEST_F(fat_image, long_names_of_mtools)
{
    vector<string> names;

    if (!user_mem_available())
        GTEST_SKIP() << "static data above BASE_VA on this host";

    load_image(TEST_FATPART16_FILE);
    ASSERT_TRUE(mount());
    ASSERT_EQ(list_dir("/names", names), 0);

    EXPECT_EQ(names, vector<string>({
        string("."), "..",
        "caff\u00e8_latte.txt",
        "\u65e5\u672c\u8a9e.txt",
        "hello world!.txt",
    }));

    for (size_t i = 2; i < names.size(); i++) {

        const string path = "/names/" + names[i];
        struct k_stat64 st;

        EXPECT_EQ(vfs_stat64(path.c_str(), &st, true), 0) << path;
        EXPECT_EQ(read_file(path.c_str()), F1_CONTENT) << path;
    }

    /* The names are compared as they are: same letter, but another character */
    struct k_stat64 st;
    EXPECT_EQ(vfs_stat64("/names/caffe\u0300_latte.txt", &st, true), -ENOENT);
    EXPECT_EQ(vfs_stat64("/names/caffe_latte.txt", &st, true), -ENOENT);
}

TEST_F(fat_image, long_names_in_utf8)
{
    if (!user_mem_available())
        GTEST_SKIP() << "static data above BASE_VA on this host";

    auto list_name = [&](const u16string &name) {
        const auto names = list_slots(long_name_slots("FILE~1  TXT", name));
        return names.size() == 1 ? names[0] : string("<not one name>");
    };

    const string short_name = "FILE~1.TXT";

    load_image(TEST_FATPART16_FILE);
    ASSERT_TRUE(mount());

    /* The first and the last character of each length in UTF-8 */
    EXPECT_EQ(list_name(u"a~b"), "a~b");
    EXPECT_EQ(list_name(u"a\u0080\u07ffb"), "a\u0080\u07ffb");
    EXPECT_EQ(list_name(u"a\u0800\ufffdb"), "a\u0800\ufffdb");
    EXPECT_EQ(list_name(u"a\U00010000\U0010ffffb"), "a\U00010000\U0010ffffb");

    /* A pair of surrogates, half in a part and half in the next one */
    EXPECT_EQ(list_name(u"123456789012\U0001f600.txt"),
              "123456789012\U0001f600.txt");

    /* Surrogates without the other half, or in the wrong order */
    EXPECT_EQ(list_name({ u'a', 0xd83d }), short_name);
    EXPECT_EQ(list_name({ u'a', 0xde00 }), short_name);
    EXPECT_EQ(list_name({ 0xde00, u'a' }), short_name);
    EXPECT_EQ(list_name({ 0xd83d, u'a' }), short_name);
    EXPECT_EQ(list_name({ 0xde00, 0xd83d }), short_name);
    EXPECT_EQ(list_name({ 0xd83d, 0xd83d, 0xde00 }), short_name);
    EXPECT_EQ(list_name({ 0xd83d, 0xde00, 0xde00 }), short_name);

    /* The limit is of 255 bytes, as for the paths: 3 bytes per character */
    const u16string jp(84, u'\u65e5');
    string jp_utf8;

    for (size_t i = 0; i < jp.size(); i++)
        jp_utf8 += "\u65e5";

    EXPECT_EQ(list_name(jp + u"ab"), jp_utf8 + "ab");
    EXPECT_EQ(list_name(jp + u"\u65e5\u65e5"), short_name);
    EXPECT_EQ(list_name(jp + u"ab\u65e5"), short_name);

    /* Legal in a long name, not in a short one: these and the space */
    EXPECT_EQ(list_name(u" a !+,;=[].b"), " a !+,;=[].b");

    /* Not legal, or with a meaning in a path */
    for (char16_t c : u"\x01\x1f\"*/:<>?\\|") {
        if (c) {
            EXPECT_EQ(list_name({ u'a', c, u'b' }), short_name) << (int)c;
        }
    }
}

/* The root directory of a FAT16 has its own size, and is not in clusters */
TEST_F(fat_image, big_root_directory_of_a_fat16)
{
    vector<string> names;
    struct k_stat64 st;

    if (!user_mem_available())
        GTEST_SKIP() << "static data above BASE_VA on this host";

    load_image(TEST_FATPART16_FILE);
    ASSERT_TRUE(mount());
    ASSERT_EQ(list_dir("/", names), 0);

    /* The 150 files, what the other tests use, "." and ".." */
    EXPECT_EQ(names.size(), 155u);

    for (int i = 1; i <= 150; i++) {

        const string name = "file_number_" + to_string(i) + ".txt";
        const string path = "/" + name;

        EXPECT_EQ(count(names.begin(), names.end(), name), 1) << name;
        EXPECT_EQ(vfs_stat64(path.c_str(), &st, true), 0) << path;
        EXPECT_EQ(read_file(path.c_str()), to_string(i) + "\n") << path;
    }

    /* With no free slot, the directory ends where its space does */
    u32 unused;
    struct fat_entry *slots = fat_get_rootdir(hdr(), fat16_type, &unused);
    size_t added = 0;

    ASSERT_EQ(hdr()->BPB_RootEntCnt, 512);

    for (int i = 0; i < 512; i++) {
        if (!slots[i].DIR_Name[0]) {
            slots[i] = short_slot("ANOTHER    ");
            added++;
        }
    }

    ASSERT_GT(added, 0u);
    ASSERT_EQ(list_dir("/", names), 0);
    EXPECT_EQ(names.size(), 155u + added);
    EXPECT_EQ(vfs_stat64("/nonexistent", &st, true), -ENOENT);
}

/*
 * The first slot of the root directory is the label of the volume, but only if
 * the volume has one: here, a file takes its place.
 */
TEST_F(fat_image, volume_without_a_label)
{
    vector<string> names;
    struct k_stat64 root, st;

    if (!user_mem_available())
        GTEST_SKIP() << "static data above BASE_VA on this host";

    for (const char *file : { TEST_FATPART16_FILE, TEST_FATPART_FILE }) {

        SCOPED_TRACE(file);
        load_image(file);

        u32 unused;
        struct fat_entry *slot =
            fat_get_rootdir(hdr(), fat_get_type(hdr()), &unused);

        ASSERT_TRUE(slot->volume_id);
        *slot = short_slot("FIRST   TXT");
        slot->DIR_FileSize = strlen(F1_CONTENT);
        fat_set_first_cluster(slot, fat_get_first_cluster(find(F1_PATH)));
        ASSERT_TRUE(mount());

        ASSERT_EQ(vfs_stat64("/", &root, true), 0);
        EXPECT_TRUE(S_ISDIR(root.st_mode));
        EXPECT_EQ(root.st_size, 0);

        ASSERT_EQ(vfs_stat64("/first.txt", &st, true), 0);
        EXPECT_TRUE(S_ISREG(st.st_mode));
        EXPECT_EQ(st.st_size, (offt)strlen(F1_CONTENT));
        EXPECT_NE(st.st_ino, root.st_ino);

        ASSERT_EQ(list_dir("/", names), 0);
        EXPECT_EQ(names[2], "FIRST.TXT"); /* after "." and ".." */
        EXPECT_EQ(list_dir("/first.txt", names), -ENOTDIR);
    }
}

/* The root directory has no "." and ".." on the disk: programs see them */
TEST_F(fat_image, dot_entries_of_the_root)
{
    vector<string> names, one_by_one;
    struct k_stat64 st;
    fs_handle h;

    if (!user_mem_available())
        GTEST_SKIP() << "static data above BASE_VA on this host";

    for (const char *file : { TEST_FATPART16_FILE, TEST_FATPART_FILE }) {

        SCOPED_TRACE(file);
        load_image(file);
        ASSERT_TRUE(mount());
        ASSERT_EQ(vfs_stat64("/", &st, true), 0);
        ASSERT_EQ(list_dir("/", names), 0);
        ASSERT_GT(names.size(), 3u);

        EXPECT_EQ(names[0], ".");
        EXPECT_EQ(names[1], "..");
        EXPECT_EQ(inodes["."], st.st_ino);
        EXPECT_EQ(inodes[".."], st.st_ino);
        EXPECT_EQ(count(names.begin(), names.end(), "."), 1);
        EXPECT_EQ(count(names.begin(), names.end(), ".."), 1);

        /* With space for one entry only: the longest name takes 20 bytes */
        auto *const de = (struct linux_dirent64 *)dents_buf;
        const u32 size = sizeof(struct linux_dirent64) + 20;
        one_by_one.clear();
        ASSERT_EQ(vfs_open("/", &h, O_RDONLY, 0), 0);

        while (vfs_getdents64(h, de, size) > 0)
            one_by_one.push_back(de->d_name);

        EXPECT_EQ(one_by_one, names);

        /* The positions are the same as in the other directories */
        ASSERT_EQ(vfs_seek(h, 1, SEEK_SET), 1);
        ASSERT_GT(vfs_getdents64(h, de, size), 0);
        EXPECT_STREQ(de->d_name, "..");
        ASSERT_EQ(vfs_seek(h, 2, SEEK_SET), 2);
        ASSERT_GT(vfs_getdents64(h, de, size), 0);
        EXPECT_EQ(de->d_name, names[2]);
        vfs_close(h);
    }
}

/* The number of an inode is one, in a listing and from stat() */
TEST_F(fat_image, inode_numbers)
{
    vector<string> names;
    struct k_stat64 st;

    if (!user_mem_available())
        GTEST_SKIP() << "static data above BASE_VA on this host";

    for (const char *file : { TEST_FATPART16_FILE, TEST_FATPART_FILE }) {

        SCOPED_TRACE(file);
        load_image(file);
        ASSERT_TRUE(mount());
        ASSERT_EQ(list_dir(MANYFILES_PATH, names), 0);

        for (size_t i = 0; i < names.size(); i++) {
            const string path = MANYFILES_PATH "/" + names[i];
            ASSERT_EQ(vfs_stat64(path.c_str(), &st, true), 0);
            EXPECT_EQ(st.st_ino, inodes[names[i]]) << path;
            EXPECT_NE(st.st_ino, 0u);
        }
    }
}

/* A directory has an entry in its parent, one in itself, one in each child */
TEST_F(fat_image, inode_number_of_a_directory)
{
    struct k_stat64 st;
    vector<string> names;

    if (!user_mem_available())
        GTEST_SKIP() << "static data above BASE_VA on this host";

    for (const char *file : { TEST_FATPART16_FILE, TEST_FATPART_FILE }) {

        SCOPED_TRACE(file);
        load_image(file);
        ASSERT_TRUE(mount());

        auto ino = [&](const char *path) {
            EXPECT_EQ(vfs_stat64(path, &st, true), 0) << path;
            return st.st_ino;
        };

        const auto testdir = ino("/testdir");
        const auto root = ino("/");

        EXPECT_NE(testdir, root);
        EXPECT_NE(testdir, ino("/testdir/dir1"));
        EXPECT_EQ(testdir, ino("/testdir/."));
        EXPECT_EQ(testdir, ino("/testdir/dir1/.."));
        EXPECT_EQ(testdir, ino("/testdir/manyfiles/.."));
        EXPECT_EQ(root, ino("/testdir/.."));

        /* The same in the listings */
        ASSERT_EQ(list_dir("/", names), 0);
        EXPECT_EQ(inodes["testdir"], testdir);
        ASSERT_EQ(list_dir("/testdir", names), 0);
        EXPECT_EQ(inodes["."], testdir);
        EXPECT_EQ(inodes[".."], root);
        ASSERT_EQ(list_dir("/testdir/dir1", names), 0);
        EXPECT_EQ(inodes[".."], testdir);
    }
}

static s64 utc(int year, int month, int day, int hour, int min, int sec)
{
    struct tm t = {};

    t.tm_year = year - 1900;
    t.tm_mon = month - 1;
    t.tm_mday = day;
    t.tm_hour = hour;
    t.tm_min = min;
    t.tm_sec = sec;
    return timegm(&t);
}

static u16 fat_date(int year, int month, int day)
{
    return (u16)(((year - 1980) << 9) | (month << 5) | day);
}

/* The seconds are in units of two */
static u16 fat_time(int hour, int min, int sec_div2)
{
    return (u16)((hour << 11) | (min << 5) | sec_div2);
}

TEST_F(fat_image, times)
{
    struct k_stat64 st;
    const char *const path = "/testdir/attrs/dated.txt";

    load_image(TEST_FATPART16_FILE);
    ASSERT_TRUE(mount());

    /* As mcopy has written it */
    ASSERT_EQ(vfs_stat64(path, &st, true), 0);
    EXPECT_EQ(st.st_mtim.tv_sec, utc(2024, 2, 29, 17, 35, 58));

    struct fat_entry *const e = find(path);

    auto stat_with = [&](u16 date, u16 time, u8 hundredths) {
        e->DIR_WrtDate = e->DIR_CrtDate = date;
        e->DIR_WrtTime = e->DIR_CrtTime = time;
        e->DIR_CrtTimeTenth = hundredths;
        EXPECT_EQ(vfs_stat64(path, &st, true), 0);
    };

    /*
     * The time of creation has one more field, in hundredths of a second, up to
     * 199: it has also the odd second.
     */
    stat_with(fat_date(2001, 12, 31), fat_time(23, 59, 29), 199);
    EXPECT_EQ(st.st_mtim.tv_sec, utc(2001, 12, 31, 23, 59, 58));
    EXPECT_EQ(st.st_mtim.tv_nsec, 0);
    EXPECT_EQ(st.st_ctim.tv_sec, utc(2001, 12, 31, 23, 59, 59));
    EXPECT_EQ(st.st_ctim.tv_nsec, 990 * 1000 * 1000);

    stat_with(fat_date(1980, 1, 1), fat_time(0, 0, 1), 50);
    EXPECT_EQ(st.st_ctim.tv_sec, utc(1980, 1, 1, 0, 0, 2));
    EXPECT_EQ(st.st_ctim.tv_nsec, 500 * 1000 * 1000);

    /* No date: a tool can leave out the ones of the creation */
    stat_with(0, 0, 0);
    EXPECT_EQ(st.st_mtim.tv_sec, utc(1980, 1, 1, 0, 0, 0));
    EXPECT_EQ(st.st_ctim.tv_sec, utc(1980, 1, 1, 0, 0, 0));

    /* Fields out of their range: the closest value that is in it */
    stat_with(fat_date(2000, 15, 31), fat_time(31, 63, 31), 255);
    EXPECT_EQ(st.st_mtim.tv_sec, utc(2000, 12, 31, 23, 59, 59));
    EXPECT_EQ(st.st_ctim.tv_sec, utc(2000, 12, 31, 23, 59, 59));
    EXPECT_LT(st.st_ctim.tv_nsec, 1000 * 1000 * 1000);

    stat_with(fat_date(2000, 0, 0), fat_time(12, 0, 0), 0);
    EXPECT_EQ(st.st_mtim.tv_sec, utc(2000, 1, 1, 12, 0, 0));

    /* The root directory has no date */
    ASSERT_EQ(vfs_stat64("/", &st, true), 0);
    EXPECT_EQ(st.st_mtim.tv_sec, utc(1980, 1, 1, 0, 0, 0));
}

TEST_F(fat_image, mode_and_blocks)
{
    struct k_stat64 st;

    load_image(TEST_FATPART16_FILE);
    ASSERT_TRUE(mount());

    auto mode = [&](const char *path) {
        EXPECT_EQ(vfs_stat64(path, &st, true), 0) << path;
        return (int)st.st_mode;
    };

    EXPECT_EQ(mode(F1_PATH), S_IFREG | 0777);
    EXPECT_EQ(mode("/testdir/attrs/ro_file"), S_IFREG | 0555);

    /* As on Linux: on a directory, this attribute has another meaning */
    ASSERT_TRUE(find("/testdir/attrs/ro_dir")->readonly);
    EXPECT_EQ(mode("/testdir/attrs/ro_dir"), S_IFDIR | 0777);

    /* The space that a file takes, in units of 512 bytes: here, the clusters */
    struct fat_entry *const e = find(F1_PATH);

    static const struct { u32 size, blocks; } cases[] = {
        { 0, 0 }, { 1, 1 }, { 511, 1 }, { 512, 1 }, { 513, 2 }, { 1025, 3 },
        { 0xffffffff, 8 * 1024 * 1024 },
    };

    for (const auto &c : cases) {
        e->DIR_FileSize = c.size;
        ASSERT_EQ(vfs_stat64(F1_PATH, &st, true), 0);
        EXPECT_EQ(st.st_blocks, c.blocks) << c.size;
    }
}

/* A path that goes on after a file */
TEST_F(fat_image, path_through_a_file)
{
    struct k_stat64 st;

    load_image(TEST_FATPART16_FILE);
    ASSERT_TRUE(mount());

    for (const char *path : { F1_PATH "/", F1_PATH "/x", F1_PATH "/x/y" }) {

        int err = 0;

        EXPECT_EQ(vfs_stat64(path, &st, true), -ENOTDIR) << path;
        EXPECT_TRUE(find(path, &err) == nullptr) << path;
        EXPECT_EQ(err, -ENOTDIR) << path;
    }

    for (const char *path : { "/testdir/x", "/testdir/x/y" }) {

        int err = 0;

        EXPECT_EQ(vfs_stat64(path, &st, true), -ENOENT) << path;
        EXPECT_TRUE(find(path, &err) == nullptr) << path;
        EXPECT_EQ(err, -ENOENT) << path;
    }
}

/* A short name is padded with spaces, and in the code page 437 */
TEST_F(fat_image, short_names)
{
    if (!user_mem_available())
        GTEST_SKIP() << "static data above BASE_VA on this host";

    static const struct { const char *on_disk, *expected; } cases[] = {

        { "FILE    TXT", "FILE.TXT" },
        { "FILE       ", "FILE" },
        { "LONGNAMEEXT", "LONGNAME.EXT" },

        /* The spaces at the end are not part of the name, the others are */
        { "A B C   T X", "A B C.T X" },

        /* The first byte cannot be 0xe5, a free slot: it's 0x05 instead */
        { "\x05" "BC     TXT", "\u03c3BC.TXT" },

        /* The characters from 0x80 on, in UTF-8 */
        { "\x90T\x90     TXT", "\u00c9T\u00c9.TXT" },
        { "\x80\xff      \x9e  ", "\u00c7\u00a0.\u20a7" },
        { "\xb0\xb0\xb0\xb0\xb0\xb0\xb0\xb0\xb0\xb0\xb0",
          "\u2591\u2591\u2591\u2591\u2591\u2591\u2591\u2591."
          "\u2591\u2591\u2591" },
    };

    load_image(TEST_FATPART16_FILE);
    ASSERT_TRUE(mount());

    for (const auto &c : cases) {

        struct k_stat64 st;
        const string path = string("/bigfile/") + c.expected;

        EXPECT_EQ(list_slots({ short_slot(c.on_disk) }),
                  vector<string>({ c.expected }));
        EXPECT_EQ(vfs_stat64(path.c_str(), &st, true), 0) << path;
    }

    /* The two flags for the lower case, and the lookup without case: ASCII */
    struct fat_entry e = short_slot("AB\x90     TXT");
    struct k_stat64 st;

    e.DIR_NTRes = FAT_ENTRY_NTRES_BASE_LOW_CASE | FAT_ENTRY_NTRES_EXT_LOW_CASE;
    EXPECT_EQ(list_slots({ e }), vector<string>({ "ab\u00c9.txt" }));
    EXPECT_EQ(vfs_stat64("/bigfile/aB\u00c9.tXt", &st, true), 0);
    EXPECT_EQ(vfs_stat64("/bigfile/ab\u00e9.txt", &st, true), -ENOENT);

    /* The checksum in a long name is of the short one as it is on disk */
    EXPECT_EQ(list_slots(long_name_slots("\x05" "BC~1   TXT", u"\u03c3bc.txt")),
              vector<string>({ "\u03c3bc.txt" }));
}

/*
 * Short names that cannot be the name of a file: programs do not see the file,
 * unless it has a long name too, but its clusters are still in use.
 */
TEST_F(fat_image, bad_short_names)
{
    typedef vector<string> names_t;

    if (!user_mem_available())
        GTEST_SKIP() << "static data above BASE_VA on this host";

    static const string bad_names[] = {
        "A/B     TXT",
        "/          ",
        "ABC     T/T",
        "\x01" "BC     TXT",
        "A\x05" "C     TXT",
        "A\x1f" "C     TXT",
        "A\nC     TXT",
        "A\x7f" "C     TXT",
        string("A\0C     TXT", 11),
        "           ",
    };

    const struct fat_entry good1 = short_slot("GOOD1      ");
    const struct fat_entry good2 = short_slot("GOOD2      ");
    struct k_stat64 st;

    load_image(TEST_FATPART16_FILE);
    ASSERT_TRUE(mount());

    for (const string &name : bad_names) {

        SCOPED_TRACE("name: '" + name + "'");
        const struct fat_entry e = short_slot(name.c_str());

        ASSERT_EQ(name.size(), 11u);
        EXPECT_EQ(list_slots({ good1, e, good2 }), names_t({"GOOD1","GOOD2"}));
        EXPECT_EQ(list_slots(long_name_slots(name.c_str(), u"long.txt")),
                  names_t({ "long.txt" }));
    }

    make_dir({ short_slot("A\x01" "B        ") });
    EXPECT_EQ(vfs_stat64("/bigfile/A\x01" "B", &st, true), -ENOENT);
    EXPECT_TRUE(find("/bigfile/A\x01" "B") == nullptr);

    /* The compaction moves such a file, as any other */
    load_image(TEST_FATPART16_FILE);

    const u32 hole = fat_get_first_cluster(find(F1_PATH));
    struct fat_entry *const e = find("/testdir/attrs/ro_file");

    fat_set_first_cluster(find(F1_PATH), 0);
    set_fat(hole, 0);
    memcpy(e->DIR_Name, "A/B        ", 11);
    ASSERT_TRUE(find("/testdir/attrs/ro_file") == nullptr);
    ASSERT_GT(fat_get_first_cluster(e), hole);
    ASSERT_TRUE(fat_compact_clusters(vol()));

    EXPECT_EQ(fat_get_first_free_cluster_off(hdr()),
              fat_calculate_used_bytes(hdr()));

    /* Its directory has been moved as well: `e` is not its entry anymore */
    u32 clu = 0;

    for (auto *s : slots_of(fat_get_first_cluster(find("/testdir/attrs")))) {
        if (!memcmp(s->DIR_Name, "A/B        ", 11))
            clu = fat_get_first_cluster(s);
    }

    ASSERT_NE(clu, 0u);
    EXPECT_EQ(memcmp(cluster_data(clu), F1_CONTENT, strlen(F1_CONTENT)), 0);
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

/* The "." and the ".." of a directory follow it, and its parent, when moved */
TEST_F(fat_image, compaction_moves_directories)
{
    typedef vector<const char *> paths_t;

    /* Directories with one cluster. A parent comes after its children */
    const pair<const char *, paths_t> cases[] = {
        { TEST_FATPART16_FILE,
          { "/testdir/dir1", "/testdir/attrs", "/testdir" } },
        { TEST_FATPART_FILE,
          { "/testdir/dir1", "/testdir/dir2" } },
    };

    for (const auto &c : cases) {

        SCOPED_TRACE(c.first);
        load_image(c.first);
        untruncate_image();

        u32 clu = end_cluster();
        check_dot_entries();

        for (const char *path : c.second)
            move_dir(path, clu -= 3);

        check_dot_entries();
        ASSERT_FALSE(HasFailure());

        ASSERT_TRUE(fat_compact_clusters(vol()));
        EXPECT_LT(fat_get_first_cluster(find(c.second[0])), clu);
        check_dot_entries();

        /* What a program sees */
        struct k_stat64 st;
        ASSERT_TRUE(mount());
        EXPECT_EQ(vfs_stat64("/testdir/dir1/../dir1/f1", &st, true), 0);
        EXPECT_EQ(vfs_stat64("/testdir/dir1/./f1", &st, true), 0);
        EXPECT_EQ(vfs_stat64("/testdir/dir1/../../bigfile", &st, true), 0);
        EXPECT_EQ(read_file(F1_PATH), F1_CONTENT);
    }
}

/* On FAT32, the root directory is in the clusters too, anywhere in them */
TEST_F(fat_image, compaction_moves_the_root_directory)
{
    load_image(TEST_FATPART_FILE);
    untruncate_image();

    const u32 old_clu = hdr32()->BPB_RootClus;
    const u32 clu1 = end_cluster() - 3;
    const u32 clu2 = end_cluster() - 5;
    const u32 per_cluster = fat_get_dir_entries_per_cluster(hdr());

    /* Two clusters, not in order, and a file in the slots of the second one */
    ASSERT_EQ(get_fat(old_clu), end_of_chain());
    memcpy(cluster_data(clu1), cluster_data(old_clu), 512);
    set_fat(clu1, clu2);
    set_fat(clu2, end_of_chain());
    set_fat(old_clu, 0);
    hdr32()->BPB_RootClus = clu1;

    for (struct fat_entry *e : slots_of(0)) {
        if (!e->DIR_Name[0])
            *e = deleted(short_slot("SOMETHING  "));
    }

    memset(cluster_data(clu2), 0, 512);
    *slots_of(0)[per_cluster] = short_slot("LAST    TXT");

    ASSERT_TRUE(find("/last.txt"));
    ASSERT_EQ(read_file(F1_PATH), F1_CONTENT);

    /* The bootloaders stop if the two are not the same, after the compaction */
    ASSERT_TRUE(fat_compact_clusters(vol()));
    EXPECT_EQ(fat_get_first_free_cluster_off(hdr()),
              fat_calculate_used_bytes(hdr()));

    EXPECT_LT(hdr32()->BPB_RootClus, clu2);
    EXPECT_TRUE(find("/last.txt"));
    EXPECT_EQ(read_file(F1_PATH), F1_CONTENT);
    check_dot_entries();

    /* What a program sees */
    struct k_stat64 st;
    ASSERT_TRUE(mount());
    EXPECT_EQ(vfs_stat64("/testdir/../last.txt", &st, true), 0);
}

/* A volume can have more copies of the FAT, and each of them must be good */
TEST_F(fat_image, compaction_with_two_fats)
{
    for (const char *file : { TEST_FATPART16_FILE, TEST_FATPART_FILE }) {

        SCOPED_TRACE(file);
        load_image(file);
        add_second_fat();
        ASSERT_EQ(read_file(F1_PATH), F1_CONTENT);

        const vector<char> fat = fat_content(0);
        ASSERT_TRUE(fat_content(1) == fat);

        /* Make a hole, in both of them */
        const u32 hole = fat_get_first_cluster(find(F1_PATH));
        const enum fat_type ft = fat_get_type(hdr());
        fat_write_fat_entry(hdr(), ft, 0, hole, 0);
        fat_write_fat_entry(hdr(), ft, 1, hole, 0);
        fat_set_first_cluster(find(F1_PATH), 0);

        ASSERT_TRUE(fat_compact_clusters(vol()));
        EXPECT_EQ(fat_get_first_free_cluster_off(hdr()),
                  fat_calculate_used_bytes(hdr()));

        EXPECT_TRUE(fat_content(0) != fat);
        EXPECT_TRUE(fat_content(1) == fat_content(0));
    }
}

/*
 * The header of a FAT32 can say that only one of the FATs is up to date: here,
 * it's the second one, and there is just garbage in the first.
 */
TEST_F(fat_image, only_one_fat_is_active)
{
    vector<string> names;

    if (!user_mem_available())
        GTEST_SKIP() << "static data above BASE_VA on this host";

    load_image(TEST_FATPART_FILE);
    add_second_fat();

    const u32 used = fat_calculate_used_bytes(hdr());
    const u32 first_free = fat_get_first_free_cluster_off(hdr());
    char *const fat1 = &image[hdr()->BPB_RsvdSecCnt * 512];

    memset(fat1, 0xff, fat_content(0).size());
    hdr32()->BPB_ExtFlags = 0x81;

    EXPECT_EQ(fat_calculate_used_bytes(hdr()), used);
    EXPECT_EQ(fat_get_first_free_cluster_off(hdr()), first_free);

    /* A directory and a file with many clusters */
    ASSERT_TRUE(mount());
    EXPECT_EQ(list_dir(MANYFILES_PATH, names), 0);
    EXPECT_EQ(names.size(), 22u);

    struct fat_entry *big = find("/bigfile");
    vector<char> before(big->DIR_FileSize), after(big->DIR_FileSize);
    EXPECT_EQ(fat_read_whole_file(vol(), big, &before[0], before.size()),
              before.size());

    /* The compaction uses the active one. At the end, both of them are good */
    const u32 hole = fat_get_first_cluster(find(F1_PATH));
    fat_write_fat_entry(hdr(), fat32_type, 1, hole, 0);
    fat_set_first_cluster(find(F1_PATH), 0);

    ASSERT_TRUE(fat_compact_clusters(vol()));
    EXPECT_EQ(fat_get_first_free_cluster_off(hdr()),
              fat_calculate_used_bytes(hdr()));
    EXPECT_LT(fat_calculate_used_bytes(hdr()), used);
    EXPECT_TRUE(fat_content(0) == fat_content(1));

    big = find("/bigfile");
    EXPECT_EQ(fat_read_whole_file(vol(), big, &after[0], after.size()),
              after.size());
    EXPECT_TRUE(before == after);

    /* Without the flag 0x80, the number of the FAT means nothing */
    memset(fat1 + fat_content(0).size(), 0xff, fat_content(0).size());
    hdr32()->BPB_ExtFlags = 0x01;
    ASSERT_TRUE(mount());
    EXPECT_EQ(list_dir(MANYFILES_PATH, names), 0);
    EXPECT_EQ(names.size(), 22u);
}

/*
 * A FAT32 has a copy of its header, which has to follow the changes. The other
 * sector outside the FAT with something about the clusters has the number of
 * the free ones, which never changes: not even when they are moved.
 */
TEST_F(fat_image, copy_of_the_header)
{
    load_image(TEST_FATPART_FILE);
    untruncate_image();

    const size_t copy_off = hdr32()->BPB_BkBootSec * 512;
    const size_t info_off = hdr32()->BPB_FSInfo * 512;

    auto check = [&](const char *when) {

        u32 count, free_count = 0;

        for (u32 clu = 2; clu < end_cluster(); clu++)
            free_count += !get_fat(clu);

        memcpy(&count, &image[info_off + 488], sizeof(count));
        EXPECT_EQ(count, free_count) << when;
        EXPECT_EQ(memcmp(&image[0], &image[copy_off], 512), 0) << when;
    };

    ASSERT_EQ(copy_off, 6u * 512);
    ASSERT_EQ(info_off, 1u * 512);
    check("as made by mformat");

    ASSERT_FALSE(fat_is_first_data_sector_aligned(hdr(), PAGE_SIZE));
    fat_align_first_data_sector(hdr(), PAGE_SIZE);
    check("after the alignment");

    /* Move the root directory after a hole: the header has its cluster */
    const u32 old_clu = hdr32()->BPB_RootClus;
    const u32 clu = end_cluster() - 3;

    memcpy(cluster_data(clu), cluster_data(old_clu), 512);
    set_fat(clu, get_fat(old_clu));
    set_fat(old_clu, 0);
    hdr32()->BPB_RootClus = clu;

    ASSERT_TRUE(fat_compact_clusters(vol()));
    ASSERT_LT(hdr32()->BPB_RootClus, clu);
    check("after the compaction");

    /* There might be no copy: with 0, or with a sector that is not reserved */
    for (u32 sec : { 0u, 0xffffu }) {

        load_image(TEST_FATPART_FILE);
        untruncate_image();
        hdr32()->BPB_BkBootSec = (u16)sec;

        const vector<char> before(&image[512], &image[16 * KB]);
        fat_align_first_data_sector(hdr(), PAGE_SIZE);
        EXPECT_TRUE(before == vector<char>(&image[512], &image[16 * KB]));
        EXPECT_EQ(read_file(F1_PATH), F1_CONTENT);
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
