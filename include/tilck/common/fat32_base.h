/* SPDX-License-Identifier: BSD-2-Clause */
/* style_check: disable hex_literal_lowercase */

#pragma once

#include <tilck/common/basic_defs.h>

enum fat_type {

    fat_unknown = 0, // unknown FAT type
    fat12_type  = 1,
    fat16_type  = 2,
    fat32_type  = 4,
};

struct fat_hdr {

    u8 BS_jmpBoot[3];
    char BS_OEMName[8];
    u16 BPB_BytsPerSec;
    u8 BPB_SecPerClus;
    u16 BPB_RsvdSecCnt;
    u8 BPB_NumFATs;
    u16 BPB_RootEntCnt;
    u16 BPB_TotSec16;
    u8 BPB_Media;
    u16 BPB_FATSz16;
    u16 BPB_SecPerTrk;
    u16 BPB_NumHeads;
    u32 BPB_HiddSec;
    u32 BPB_TotSec32;

} PACKED;

struct fat16_header2 {

    u8 BS_DrvNum;
    u8 BS_Reserved1;
    u8 BS_BootSig;
    u32 BS_VolID;
    char BS_VolLab[11];
    char BS_FilSysType[8];

} PACKED;

struct fat32_header2 {

    u32 BPB_FATSz32;
    u16 BPB_ExtFlags;
    u16 BPB_FSVer;
    u32 BPB_RootClus;
    u16 BPB_FSInfo;
    u16 BPB_BkBootSec;
    u8 BPB_Reserved[12];
    u8 BS_DrvNum;
    u8 BS_Reserved1;
    u8 BS_BootSig;
    u32 BS_VolID;
    char BS_VolLab[11];
    char BS_FilSysType[8];

} PACKED;

/* BPB_ExtFlags: is only one FAT up to date, and which one */
#define FAT32_ONE_ACTIVE_FAT           0x80
#define FAT32_ACTIVE_FAT_MASK          0x0F

/*
 * Special flags in DIR_NTRes telling us if the base part or the extention of
 * a short name is entirely in lower case.
 */

#define FAT_ENTRY_NTRES_BASE_LOW_CASE  0x08
#define FAT_ENTRY_NTRES_EXT_LOW_CASE   0x10

/* In case an extact comparison using DIR_Name is needed */
#define FAT_DIR_DOT      ".          "
#define FAT_DIR_DOT_DOT  "..         "

struct fat_entry {

    char DIR_Name[11];

    u8 readonly : 1;     // lower-bit
    u8 hidden : 1;
    u8 system : 1;
    u8 volume_id : 1;
    u8 directory : 1;
    u8 archive : 1;
    u8 resbit1 : 1;      // reserved bit
    u8 resbit2 : 1;      // reserved bit

    u8 DIR_NTRes;        // reserved to be used by Windows NT

    u8 DIR_CrtTimeTenth; // creation time, hundredths of a second (0-199)
    u16 DIR_CrtTime;     // creation time, granularity: 2 seconds
    u16 DIR_CrtDate;     // creation date
    u16 DIR_LstAccDate;  // last access date

    u16 DIR_FstClusHI;   // high word of entry's first cluster
    u16 DIR_WrtTime;     // time of last write
    u16 DIR_WrtDate;     // date of last write
    u16 DIR_FstClusLO;   // low word of entry's first cluster
    u32 DIR_FileSize;

} PACKED;

/* LDIR_Ord: the number of the part, from 1, with a flag in the last one */
#define FAT_LONG_ENTRY_LAST            0x40
#define FAT_LONG_ENTRY_ORD_MASK        0x3F

/* The characters in each part of a long name */
#define FAT_LONG_ENTRY_CHARS             13

struct fat_long_entry {

    u8 LDIR_Ord;
    u8 LDIR_Name1[10];
    u8 LDIR_Attr;
    u8 LDIR_Type; /* 0 means sub-comp of a long name entry. != 0 reserved. */
    u8 LDIR_Chksum;
    u8 LDIR_Name2[12];
    u16 LDIR_FstClusLO; /* must be always 0 in this context. */
    u8 LDIR_Name3[4];

} PACKED;


static inline bool is_long_name_entry(struct fat_entry *e)
{
    return e->readonly && e->hidden && e->system && e->volume_id;
}

// FAT INTERNALS ---------------------------------------------------------------

enum fat_type fat_get_type(struct fat_hdr *hdr);

struct fat_entry *
fat_get_rootdir(struct fat_hdr *hdr,
                enum fat_type ft,
                u32 *cluster /*out*/);

/* 11 characters, each of up to 3 bytes in UTF-8, the dot and the final \0 */
#define FAT_SHORT_NAME_BUF_SIZE        (11 * 3 + 2)

bool fat_get_short_name(struct fat_entry *entry, char *destbuf);

u32 fat_get_sector_for_cluster(struct fat_hdr *hdr, u32 N);

u32 fat_read_fat_entry(struct fat_hdr *hdr,
                       enum fat_type ft,
                       u32 fatN,
                       u32 clusterN);

void
fat_write_fat_entry(struct fat_hdr *h,
                    enum fat_type ft,
                    u32 fatN,
                    u32 clusterN,
                    u32 value);

u32 fat_get_first_data_sector(struct fat_hdr *hdr);
u32 fat_get_cluster_count(struct fat_hdr *hdr);
u32 fat_get_end_cluster(struct fat_hdr *hdr);

static inline u32 fat_get_reserved_sectors_count(struct fat_hdr *hdr)
{
    return hdr->BPB_RsvdSecCnt;
}

static inline u32 fat_get_sector_size(struct fat_hdr *hdr)
{
    return hdr->BPB_BytsPerSec;
}

static inline u32 fat_get_cluster_size(struct fat_hdr *hdr)
{
    return hdr->BPB_BytsPerSec * hdr->BPB_SecPerClus;
}

// FATSz is the number of sectors per FAT
static inline u32 fat_get_FATSz(struct fat_hdr *hdr)
{
    if (hdr->BPB_FATSz16 != 0)
        return hdr->BPB_FATSz16;

    struct fat32_header2 *h2 = (struct fat32_header2*)(hdr+1);
    return h2->BPB_FATSz32;
}

/*
 * The number of the FAT to use, from 0. The FATs are all the same, unless the
 * header of a FAT32 says that just one of them is kept up to date.
 */
static inline u32 fat_get_active_fat(struct fat_hdr *hdr)
{
    struct fat32_header2 *const h2 = (struct fat32_header2 *)(hdr + 1);

    if (hdr->BPB_FATSz16 || !(h2->BPB_ExtFlags & FAT32_ONE_ACTIVE_FAT))
        return 0;

    return h2->BPB_ExtFlags & FAT32_ACTIVE_FAT_MASK;
}

static inline u32 fat_get_TotSec(struct fat_hdr *hdr)
{
    return hdr->BPB_TotSec16 != 0 ? hdr->BPB_TotSec16 : hdr->BPB_TotSec32;
}

static inline u32 fat_get_root_dir_sectors(struct fat_hdr *hdr)
{
    const u32 bps = hdr->BPB_BytsPerSec;
    return ((hdr->BPB_RootEntCnt * 32u) + (bps - 1u)) / bps;
}

static inline u32 fat_get_first_cluster(struct fat_entry *e)
{
    return ((u32)e->DIR_FstClusHI << 16u) | e->DIR_FstClusLO;
}

static inline void fat_set_first_cluster(struct fat_entry *e, u32 clu)
{
    e->DIR_FstClusHI = clu >> 16;
    e->DIR_FstClusLO = clu & 0xFFFF;
}

static inline bool fat_is_end_of_clusterchain(enum fat_type ft, u32 val)
{
    ASSERT(ft == fat16_type || ft == fat32_type);

    /*
     * NOTES about the FAT32 case: despite the FAT32 File System Specification
     * states that EOC is when val >= 0x0FFFFFF8, in practice we can found also
     * values in the range [0x0FFFFFF0, 0x0FFFFFF6] which technically are
     * "reserved". So, how do we treat them? Well, it seems reasonable to treat
     * them as EOC by checking any val >= 0x0FFFFFF0 except 0x0FFFFFF7 (bad
     * cluster case).
     */

    return ft == fat16_type
                ? val >= 0xFFF8
                : val >= 0x0FFFFFF0 && val != 0x0FFFFFF7;
}

static inline bool fat_is_bad_cluster(enum fat_type ft, u32 val)
{
    ASSERT(ft == fat16_type || ft == fat32_type);

    return ft == fat16_type
        ? val == 0xFFF7
        : val == 0x0FFFFFF7;
}

static inline void *
fat_get_pointer_to_cluster_data(struct fat_hdr *hdr, u32 clusterN)
{
    u32 sector = fat_get_sector_for_cluster(hdr, clusterN);
    return ((u8*)hdr + sector * hdr->BPB_BytsPerSec);
}

static inline u32
fat_get_dir_entries_per_cluster(struct fat_hdr *h)
{
    return ((u32)h->BPB_BytsPerSec*h->BPB_SecPerClus)/sizeof(struct fat_entry);
}

/*
 * A FAT volume in memory, checked by fat_open_volume().
 *
 * Its clusters are numbered from 2 to `end_cluster` excluded. An image can be
 * shorter than its volume, because the free clusters at the end might have been
 * left out: the clusters that are not in memory are not in that range.
 */
struct fat_volume {

    struct fat_hdr *hdr;
    enum fat_type type;
    u32 fat;                   /* the FAT to use: see fat_get_active_fat() */
    u32 end_cluster;
};

/* The FAT has no such number for a free cluster (0) nor for a bad one */
static inline bool
fat_is_valid_cluster(const struct fat_volume *v, u32 clu)
{
    return IN_RANGE(clu, 2, v->end_cluster);
}

/*
 * A position in a chain of clusters, the ones of a file or of a directory. The
 * image is not trusted: a cluster gets here only if it is one of the volume, so
 * its data can be always read.
 */
struct fat_chain {

    u32 clu;       /* the cluster at this position */
    u32 idx;       /* how many clusters there are before it, in the chain */
};

bool
fat_chain_begin(const struct fat_volume *v, struct fat_chain *c, u32 first_clu);

int
fat_chain_next(const struct fat_volume *v, struct fat_chain *c);

// PUBLIC interface ------------------------------------------------------------

const char *fat_check_header(struct fat_hdr *hdr, size_t size);

const char *
fat_open_volume(struct fat_volume *v, struct fat_hdr *hdr, size_t size);

bool fat32_is_valid_filename_character(char c);

/*
 * A long name while its parts are being collected. On disk, the parts come
 * before the entry of the file, the last one first: so, the name is written in
 * `buf` from its end to its beginning.
 *
 * The name is in UTF-16 on disk, and in UTF-8 here, like all the names in the
 * kernel. A name that takes more than 255 bytes in UTF-8 cannot be in a path,
 * so it is dropped, and the file can be reached with its short name.
 */
struct fat_walk_long_name_ctx {

    char buf[256];       /* the end of the name, with the final \0 */
    u32 off;             /* where it begins, in `buf` */
    u16 second_half;     /* the second UTF-16 unit of a character, whose first
                            one has yet to come, or 0 */
    int next_part;       /* the part that must come next, from 1. With 0, the
                            name is complete. With -1, there is no name. */
    u8 chksum;           /* checksum of the short name: it is in every part */
};

typedef int (*fat_dentry_cb)(struct fat_hdr *,
                             enum fat_type,
                             struct fat_entry *,
                             const char *,         /* long name */
                             void *);              /* user data pointer */

struct fat_walk_static_params {

    struct fat_walk_long_name_ctx *ctx;
    const struct fat_volume *vol;
    fat_dentry_cb cb;
    void *arg;
};

/*
 * Walk the FAT directory having dir entries in the specified cluster.
 * For the root directory, just set cluster = 0.
 *
 * Returns 0, also when the callback stops the walk by returning a value != 0,
 * or -1 if the image is damaged: the clusters of the directory after a point
 * cannot be reached. The entries before it have been given to the callback.
 */
int fat_walk(struct fat_walk_static_params *p, u32 cluster);

bool
fat_get_dir_cluster(const struct fat_volume *v, struct fat_entry *e, u32 *clu);

struct fat_entry *
fat_search_entry(const struct fat_volume *v, const char *abspath, int *err);

size_t fat_get_file_size(struct fat_entry *entry);
u32 fat_get_first_free_cluster_off(struct fat_hdr *hdr);
u32 fat_calculate_used_bytes(struct fat_hdr *hdr);
bool fat_compact_clusters(const struct fat_volume *v);
bool fat_is_first_data_sector_aligned(struct fat_hdr *hdr, u32 page_size);
void fat_align_first_data_sector(struct fat_hdr *hdr, u32 page_size);

size_t
fat_read_whole_file(const struct fat_volume *v,
                    struct fat_entry *entry,
                    char *dest_buf,
                    size_t dest_buf_size);

// IMPLEMENTATION INTERNALS --------------------------------------------------

struct fat_search_ctx {

    // Input fields
    const char *path;          // the searched path.
    bool single_comp;          // search only for the first component

    // Output fields
    struct fat_entry *result;  // the found entry or NULL
    struct fat_entry *subdir;  // the directory we have to walk to, or NULL
    bool not_dir;              // there's a '/' after an entry that's NOT a dir

    // Internal fields
    char pc[256];              // path component
    size_t pcl;                // path component's length
    char shortname[FAT_SHORT_NAME_BUF_SIZE];  // the one of the current entry
    struct fat_walk_long_name_ctx walk_ctx; // walk context: contains long names
};

void
fat_init_search_ctx(struct fat_search_ctx *ctx,
                    const char *path,
                    bool single_comp);

int fat_search_entry_cb(struct fat_hdr *hdr,
                        enum fat_type ft,
                        struct fat_entry *entry,
                        const char *long_name,
                        void *arg);
