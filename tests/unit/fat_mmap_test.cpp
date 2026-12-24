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
 * a FAT16 whose only file, /FILE, has three clusters, not in order.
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

/* The clusters are numbered from 2. A FAT16 has at least 4085 of them */
#define TOT_CLUSTERS          5000
#define USED_CLUSTERS            4

alignas(PAGE_SIZE) static char
fat_image[(META_SECTORS + USED_CLUSTERS * CLU_SECTORS) * SECTOR_SIZE];

static const u32 file_clusters[FILE_CLUSTERS] = { 2, 5, 3 };

/* The n-th page of the file is filled with this byte */
static char file_page_val(size_t n)
{
    return (char)('a' + n);
}

static void make_fat_image()
{
    struct fat_hdr *const h = (struct fat_hdr *)fat_image;
    struct fat_entry *e;
    u32 root_clu;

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

    e = fat_get_rootdir(h, fat16_type, &root_clu);
    memcpy(e->DIR_Name, "FILE       ", sizeof(e->DIR_Name));
    e->DIR_FileSize = FILE_PAGES * PAGE_SIZE;
    fat_set_first_cluster(e, file_clusters[0]);

    for (u32 i = 0; i < FILE_CLUSTERS; i++) {

        const u32 clu = file_clusters[i];
        const u32 next = i + 1 < FILE_CLUSTERS ? file_clusters[i + 1] : 0xffff;
        char *const data = (char *)fat_get_pointer_to_cluster_data(h, clu);

        fat_write_fat_entry(h, fat16_type, 0, clu, next);

        for (u32 j = 0; j < CLU_PAGES; j++) {
            memset(data + j * PAGE_SIZE,
                   file_page_val(i * CLU_PAGES + j),
                   PAGE_SIZE);
        }
    }
}

class fat_mmap_big_clusters : public vfs_test_base {

protected:

    /* Any address will do: the fake page tables just record it */
    const ulong map_va = 64 * MB;

    /* Our partition is fine for mmap(), without looking at how it is mapped */
    class MmapSupported : public KernelSingleton {
    public:

        int fat_ramdisk_prepare_for_mmap(void *d, size_t rd_size) override {
            return 0;
        }
    };

    MmapSupported mmap_supported;
    struct mnt_fs *fat_fs = nullptr;
    fs_handle h = nullptr;

    void SetUp() override {

        vfs_test_base::SetUp();
        make_fat_image();

        fat_fs = fat_mount_ramdisk(fat_image, sizeof(fat_image), 0);
        ASSERT_TRUE(fat_fs != nullptr);
        mp_init(fat_fs);
        ASSERT_EQ(vfs_open("/FILE", &h, 0, O_RDONLY), 0);
    }

    void TearDown() override {

        set_map_page_limit(-1);

        if (h)
            vfs_close(h);

        if (fat_fs)
            fat_umount_ramdisk(fat_fs);

        vfs_test_base::TearDown();
    }

    /* Maps `count` pages of the file, from its page `first` */
    int map_file(size_t first, size_t count) {

        struct user_mapping um = {};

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
