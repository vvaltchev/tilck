/* SPDX-License-Identifier: BSD-2-Clause */

#include <fcntl.h>
#include <sys/mman.h>

#include "vfs_test.h"
#include "mocking.h"

extern "C" {
    #include <tilck/common/page_size.h>
    #include <tilck/kernel/paging.h>
    #include <tilck/kernel/process_mm.h>
}

/*
 * mmap() of a file on a FAT partition with clusters of 4 pages, while the ones
 * of the ramdisk that Tilck builds are of one page. The partition is made here:
 * a FAT16 with these files, whose clusters are not in order:
 *
 *    /FILE    three full clusters
 *    /SHORT   two clusters, the last one with a page and 10 bytes of the file
 *    /EMPTY   no clusters
 */

#define SECTOR_SIZE            512
#define CLU_PAGES                4
#define CLU_SECTORS            (CLU_PAGES * PAGE_SIZE / SECTOR_SIZE)

/* The metadata: 64 sectors, so that the clusters are aligned to the page */
#define RSVD_SECTORS             8
#define FAT_SECTORS             24
#define ROOT_DIR_ENTRIES       512
#define META_SECTORS            64

#define FILE_CLUSTERS            3
#define FILE_PAGES             (FILE_CLUSTERS * CLU_PAGES)

#define SHORT_CLUSTERS           2
#define SHORT_SIZE             ((CLU_PAGES + 1) * PAGE_SIZE + 10)
#define SHORT_PAGES            (CLU_PAGES + 2)

/* The clusters are numbered from 2. A FAT16 has at least 4085 of them */
#define TOT_CLUSTERS          5000
#define USED_CLUSTERS            5

alignas(PAGE_SIZE) static char
fat_image[(META_SECTORS + USED_CLUSTERS * CLU_SECTORS) * SECTOR_SIZE];

static const u32 file_clusters[FILE_CLUSTERS] = { 2, 5, 3 };
static const u32 short_clusters[SHORT_CLUSTERS] = { 6, 4 };

/*
 * The n-th page of the clusters of a file is filled with this byte, also past
 * the end of the file.
 */
static char file_page_val(size_t n)
{
    return (char)('a' + n);
}

/* Adds a file as the n-th entry of the root directory. `name` is as on disk */
static void
add_file(struct fat_hdr *h,
         int n,
         const char *name,
         u32 size,
         const u32 *clusters,
         u32 count)
{
    struct fat_entry *e;
    u32 root_clu;

    e = fat_get_rootdir(h, fat16_type, &root_clu) + n;
    memcpy(e->DIR_Name, name, sizeof(e->DIR_Name));
    e->DIR_FileSize = size;
    fat_set_first_cluster(e, count ? clusters[0] : 0);

    for (u32 i = 0; i < count; i++) {

        const u32 clu = clusters[i];
        const u32 next = i + 1 < count ? clusters[i + 1] : 0xffff;
        char *const data = (char *)fat_get_pointer_to_cluster_data(h, clu);

        fat_write_fat_entry(h, fat16_type, 0, clu, next);

        for (u32 j = 0; j < CLU_PAGES; j++) {
            memset(data + j * PAGE_SIZE,
                   file_page_val(i * CLU_PAGES + j),
                   PAGE_SIZE);
        }
    }
}

static void make_fat_image()
{
    struct fat_hdr *const h = (struct fat_hdr *)fat_image;

    memset(fat_image, 0, sizeof(fat_image));

    h->BPB_BytsPerSec = SECTOR_SIZE;
    h->BPB_SecPerClus = CLU_SECTORS;
    h->BPB_RsvdSecCnt = RSVD_SECTORS;
    h->BPB_NumFATs = 1;
    h->BPB_FATSz16 = FAT_SECTORS;
    h->BPB_RootEntCnt = ROOT_DIR_ENTRIES;
    h->BPB_TotSec32 = META_SECTORS + TOT_CLUSTERS * CLU_SECTORS;

    ASSERT_EQ(fat_get_type(h), fat16_type);
    ASSERT_EQ(fat_get_first_data_sector(h), (u32)META_SECTORS);

    /* The entry of the cluster 0, which does not exist. Every tool sets it */
    fat_write_fat_entry(h, fat16_type, 0, 0, 0xfff8);

    add_file(h, 0, "FILE       ", FILE_PAGES * PAGE_SIZE,
             file_clusters, FILE_CLUSTERS);
    add_file(h, 1, "SHORT      ", SHORT_SIZE, short_clusters, SHORT_CLUSTERS);
    add_file(h, 2, "EMPTY      ", 0, nullptr, 0);
}

class fat_mmap_big_clusters : public vfs_test_base {

protected:

    /* Any address will do: the fake page tables just record it */
    const ulong map_va = 64 * MB;

    /* Our partition is fine for mmap(), without looking at how it is mapped */
    class MmapSupported : public KernelSingleton {
    public:

        int fat_ramdisk_prepare_for_mmap(void *hdr, size_t *sz) override {
            return 0;
        }
    };

    MmapSupported mmap_supported;
    struct mnt_fs *fat_fs = nullptr;
    struct mappings_info *mi = nullptr;
    fs_handle h = nullptr;

    void SetUp() override {

        vfs_test_base::SetUp();
        mi = alloc_mappings_info(nullptr);
        ASSERT_TRUE(mi != nullptr);
        make_fat_image();

        fat_fs = fat_mount_ramdisk(fat_image, sizeof(fat_image), 0);
        ASSERT_TRUE(fat_fs != nullptr);
        mp_init(fat_fs);
        open_file("/FILE");
    }

    void TearDown() override {

        set_map_page_limit(-1);

        if (h)
            vfs_close(h);

        if (fat_fs)
            fat_umount_ramdisk(fat_fs);

        if (mi)
            free_mappings_info(mi);

        vfs_test_base::TearDown();
    }

    /* The file that map_file() maps */
    void open_file(const char *path) {

        if (h)
            vfs_close(h);

        h = nullptr;
        ASSERT_EQ(vfs_open(path, &h, 0, O_RDONLY), 0);
    }

    /* Maps `count` pages of the file, from its page `first` */
    int map_file(size_t first, size_t count) {

        struct user_mapping um = {};

        um.mi = mi;
        um.h = h;
        um.vaddr = map_va;
        um.off = first * PAGE_SIZE;
        um.len = count * PAGE_SIZE;
        um.prot = PROT_READ;
        return vfs_mmap(&um, nullptr, 0);
    }

    /* The byte that the n-th page of the mapping is filled with, 0 if absent */
    char mapped_page_val(size_t n) {

        const char *p;
        ulong pa;

        if (get_mapping2(nullptr, TO_PTR(map_va + n * PAGE_SIZE), &pa) < 0)
            return 0;

        p = (const char *)PA_TO_LIN_VA(pa);
        EXPECT_EQ(memcmp(p, p + 1, PAGE_SIZE - 1), 0);
        return *p;
    }
};

TEST_F(fat_mmap_big_clusters, failure_leaves_nothing_mapped)
{
    for (int limit = 0; limit < FILE_PAGES; limit++) {

        set_map_page_limit(limit);
        ASSERT_EQ(map_file(0, FILE_PAGES), -ENOMEM);

        for (size_t i = 0; i < FILE_PAGES; i++)
            ASSERT_EQ(mapped_page_val(i), 0) << "limit " << limit;
    }

    set_map_page_limit(FILE_PAGES);
    ASSERT_EQ(map_file(0, FILE_PAGES), 0);

    for (size_t i = 0; i < FILE_PAGES; i++)
        ASSERT_EQ(mapped_page_val(i), file_page_val(i));
}

/* Every region of the file: it can begin and end in the middle of a cluster */
TEST_F(fat_mmap_big_clusters, any_region_shows_its_own_pages)
{
    for (size_t first = 0; first < FILE_PAGES; first++) {
        for (size_t count = 1; count <= FILE_PAGES - first; count++) {

            ASSERT_EQ(map_file(first, count), 0);

            for (size_t i = 0; i < count; i++) {
                ASSERT_EQ(mapped_page_val(i), file_page_val(first + i))
                    << "page " << i << " of " << count << ", from " << first;
            }

            ASSERT_EQ(mapped_page_val(count), 0);
            unmap_pages(nullptr, TO_PTR(map_va), count, false);
        }
    }
}

/* There is no page to show, whatever the size of the mapping */
TEST_F(fat_mmap_big_clusters, empty_file_shows_nothing)
{
    open_file("/EMPTY");
    ASSERT_EQ(map_file(0, 2 * CLU_PAGES), 0);

    for (size_t i = 0; i < 2 * CLU_PAGES; i++)
        ASSERT_EQ(mapped_page_val(i), 0) << "page " << i;
}

/* The pages of the last cluster that are wholly past the end of the file */
TEST_F(fat_mmap_big_clusters, no_page_past_the_end_of_the_file)
{
    const size_t end = SHORT_CLUSTERS * CLU_PAGES + 1;

    open_file("/SHORT");

    for (size_t first = 0; first < end; first++) {

        ASSERT_EQ(map_file(first, end - first), 0);

        for (size_t i = first; i < end; i++) {
            ASSERT_EQ(mapped_page_val(i - first),
                      i < SHORT_PAGES ? file_page_val(i) : 0)
                << "page " << i << " of the file, mapped from " << first;
        }

        unmap_pages_permissive(nullptr, TO_PTR(map_va), end - first, false);
    }
}

/* Not about mmap(): a file takes whole clusters, and st_blocks says how much */
TEST_F(fat_mmap_big_clusters, blocks_of_a_file)
{
    struct k_stat64 st;

    ASSERT_EQ(vfs_stat64("/FILE", &st, true), 0);
    EXPECT_EQ(st.st_blocks, (s64)(FILE_CLUSTERS * CLU_SECTORS));

    ASSERT_EQ(vfs_stat64("/SHORT", &st, true), 0);
    EXPECT_EQ(st.st_blocks, (s64)(SHORT_CLUSTERS * CLU_SECTORS));

    ASSERT_EQ(vfs_stat64("/EMPTY", &st, true), 0);
    EXPECT_EQ(st.st_blocks, 0);
}

/* A chain that is damaged, or shorter than the file: nothing stays mapped */
TEST_F(fat_mmap_big_clusters, damaged_chain)
{
    struct fat_hdr *const hdr = (struct fat_hdr *)fat_image;
    const u32 clu = file_clusters[1];
    const size_t good_pages = 2 * CLU_PAGES;

    for (u32 next : { 0u, 1u, 100u, TOT_CLUSTERS + 2u, 0xfff7u, 0xffffu }) {

        fat_write_fat_entry(hdr, fat16_type, 0, clu, next);

        /* The whole file, and then only pages that cannot be reached */
        EXPECT_EQ(map_file(0, FILE_PAGES), -EIO) << next;
        EXPECT_EQ(map_file(good_pages + 1, 2), -EIO) << next;

        for (size_t i = 0; i < FILE_PAGES; i++)
            ASSERT_EQ(mapped_page_val(i), 0) << next;

        /* What comes before the damage can be mapped */
        ASSERT_EQ(map_file(0, good_pages), 0) << next;

        for (size_t i = 0; i < good_pages; i++)
            EXPECT_EQ(mapped_page_val(i), file_page_val(i)) << next;

        unmap_pages(nullptr, TO_PTR(map_va), good_pages, false);
    }
}
