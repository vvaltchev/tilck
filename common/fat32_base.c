/* SPDX-License-Identifier: BSD-2-Clause */
/* style_check: disable hex_literal_lowercase */

#include <tilck/common/basic_defs.h>
#include <tilck/common/assert.h>
#include <tilck/common/string_util.h>
#include <tilck/common/fat32_base.h>


/*
 * The following code uses in many cases the CamelCase naming convention
 * because it is based on the Microsoft's public document:
 *
 *    Microsoft Extensible Firmware Initiative
 *    FAT32 File System Specification
 *
 *    FAT: General Overview of On-Disk Format
 *
 *    Version 1.03, December 6, 2000
 *
 * Keeping the exact same names as the official document, helps a lot.
 */


#define FAT_ENTRY_LAST                       ((char)0)
#define FAT_ENTRY_AVAILABLE                  ((char)0xE5)

static u8 shortname_checksum(u8 *shortname)
{
    u8 sum = 0;

    for (int i = 0; i < 11; i++) {
        // NOTE: The operation is an unsigned char rotate right
        sum = (u8)( ((sum & 1u) ? 0x80u : 0u) + (sum >> 1u) + *shortname++ );
    }

    return sum;
}

/* The ASCII characters that a long name can have */
static const bool fat32_valid_chars[256] =
{
    [0 ... 31] = 0,

    [32] = 1, /* the space */
    [33] = 1, /* ! */
    [34] = 0, /* " */
    [35] = 1, /* # */
    [36] = 1, /* $ */
    [37] = 1, /* % */
    [38] = 1, /* & */
    [39] = 1, /* ' */
    [40] = 1, /* ( */
    [41] = 1, /* ) */
    [42] = 0, /* * */
    [43] = 1, /* + */
    [44] = 1, /* , */
    [45] = 1, /* - */
    [46] = 1, /* . */
    [47] = 0, /* / */
    [48] = 1, /* 0 */
    [49] = 1, /* 1 */
    [50] = 1, /* 2 */
    [51] = 1, /* 3 */
    [52] = 1, /* 4 */
    [53] = 1, /* 5 */
    [54] = 1, /* 6 */
    [55] = 1, /* 7 */
    [56] = 1, /* 8 */
    [57] = 1, /* 9 */
    [58] = 0, /* : */
    [59] = 1, /* ; */
    [60] = 0, /* < */
    [61] = 1, /* = */
    [62] = 0, /* > */
    [63] = 0, /* ? */
    [64] = 1, /* @ */
    [65] = 1, /* A */
    [66] = 1, /* B */
    [67] = 1, /* C */
    [68] = 1, /* D */
    [69] = 1, /* E */
    [70] = 1, /* F */
    [71] = 1, /* G */
    [72] = 1, /* H */
    [73] = 1, /* I */
    [74] = 1, /* J */
    [75] = 1, /* K */
    [76] = 1, /* L */
    [77] = 1, /* M */
    [78] = 1, /* N */
    [79] = 1, /* O */
    [80] = 1, /* P */
    [81] = 1, /* Q */
    [82] = 1, /* R */
    [83] = 1, /* S */
    [84] = 1, /* T */
    [85] = 1, /* U */
    [86] = 1, /* V */
    [87] = 1, /* W */
    [88] = 1, /* X */
    [89] = 1, /* Y */
    [90] = 1, /* Z */
    [91] = 1, /* [ */
    [92] = 0, /* \ */
    [93] = 1, /* ] */
    [94] = 1, /* ^ */
    [95] = 1, /* _ */
    [96] = 1, /* ` */
    [97] = 1, /* a */
    [98] = 1, /* b */
    [99] = 1, /* c */
    [100] = 1, /* d */
    [101] = 1, /* e */
    [102] = 1, /* f */
    [103] = 1, /* g */
    [104] = 1, /* h */
    [105] = 1, /* i */
    [106] = 1, /* j */
    [107] = 1, /* k */
    [108] = 1, /* l */
    [109] = 1, /* m */
    [110] = 1, /* n */
    [111] = 1, /* o */
    [112] = 1, /* p */
    [113] = 1, /* q */
    [114] = 1, /* r */
    [115] = 1, /* s */
    [116] = 1, /* t */
    [117] = 1, /* u */
    [118] = 1, /* v */
    [119] = 1, /* w */
    [120] = 1, /* x */
    [121] = 1, /* y */
    [122] = 1, /* z */
    [123] = 1, /* { */
    [124] = 0, /* | */
    [125] = 1, /* } */
    [126] = 1, /* ~ */

    [127 ... 255] = 0,
};

bool fat32_is_valid_filename_character(char c)
{
    return fat32_valid_chars[(u8)c];
}

/* How many bytes the character `c` takes in UTF-8 */
static u32 utf8_char_len(u32 c)
{
    if (c < 0x80)
        return 1;

    if (c < 0x800)
        return 2;

    return c < 0x10000 ? 3 : 4;
}

/* Writes the character `c` in UTF-8, in `len` bytes: see utf8_char_len() */
static void utf8_write_char(char *dest, u32 c, u32 len)
{
    /* The first byte has the length, unless there is just one */
    static const u8 first_byte[] = { 0, 0, 0xC0, 0xE0, 0xF0 };

    for (u32 i = len - 1; i > 0; i--) {
        dest[i] = (char)(0x80 | (c & 0x3F));
        c >>= 6;
    }

    dest[0] = (char)(first_byte[len] | c);
}

static void fat_drop_long_name(struct fat_walk_long_name_ctx *ctx)
{
    ctx->next_part = -1;
}

/*
 * Adds, before what there is of a long name, the UTF-16 unit that precedes it.
 * Returns false if the name is not valid, or if it's too long.
 */
static bool
fat_long_name_prepend(struct fat_walk_long_name_ctx *ctx, u16 unit)
{
    u32 c = unit;
    u32 len;

    if (IN_RANGE_INC(unit, 0xDC00, 0xDFFF)) {

        /* The second half of a character: the first one must come now */
        if (ctx->second_half)
            return false;

        ctx->second_half = unit;
        return true;
    }

    if (IN_RANGE_INC(unit, 0xD800, 0xDBFF) != !!ctx->second_half)
        return false; /* A half of a character, without the other one */

    if (ctx->second_half) {
        c = 0x10000 + ((c - 0xD800) << 10) + (ctx->second_half - 0xDC00u);
        ctx->second_half = 0;
    }

    if (c < 0x80 && !fat32_is_valid_filename_character((char)c))
        return false;

    len = utf8_char_len(c);

    if (len > ctx->off)
        return false;

    ctx->off -= len;
    utf8_write_char(&ctx->buf[ctx->off], c, len);
    return true;
}

/*
 * Adds a part to the long name that is being collected. The parts are numbered
 * from 1, and the greatest number comes first. A part that is not the expected
 * one makes the whole name invalid: the file has then just its short name.
 */
static void
fat_handle_long_dir_entry(struct fat_walk_long_name_ctx *ctx,
                          struct fat_long_entry *le)
{
    const bool is_last = !!(le->LDIR_Ord & FAT_LONG_ENTRY_LAST);
    const int part = le->LDIR_Ord & FAT_LONG_ENTRY_ORD_MASK;
    u16 chars[FAT_LONG_ENTRY_CHARS];
    int len = 0;

    STATIC_ASSERT(
        sizeof(chars) == sizeof(le->LDIR_Name1) +
                         sizeof(le->LDIR_Name2) +
                         sizeof(le->LDIR_Name3)
    );

    if (is_last) {

        /* A new name begins here, whatever there was before */
        ctx->off = sizeof(ctx->buf) - 1;
        ctx->buf[ctx->off] = 0;
        ctx->second_half = 0;
        ctx->chksum = le->LDIR_Chksum;
        ctx->next_part = part;
    }

    if (!part || part != ctx->next_part || le->LDIR_Chksum != ctx->chksum) {
        fat_drop_long_name(ctx);
        return;
    }

    memcpy(chars, le->LDIR_Name1, sizeof(le->LDIR_Name1));
    memcpy(chars + 5, le->LDIR_Name2, sizeof(le->LDIR_Name2));
    memcpy(chars + 11, le->LDIR_Name3, sizeof(le->LDIR_Name3));

    while (len < FAT_LONG_ENTRY_CHARS && chars[len])
        len++;

    /* Only the last part can have fewer characters */
    if (len < FAT_LONG_ENTRY_CHARS && !is_last) {
        fat_drop_long_name(ctx);
        return;
    }

    for (int i = len - 1; i >= 0; i--) {
        if (!fat_long_name_prepend(ctx, chars[i])) {
            fat_drop_long_name(ctx);
            return;
        }
    }

    ctx->next_part--;
}

/* The long name of the entry `e`, which follows its parts, or NULL */
static const char *
fat_get_long_name(struct fat_walk_long_name_ctx *ctx, struct fat_entry *e)
{
    if (ctx->next_part != 0 || ctx->second_half || !ctx->buf[ctx->off])
        return NULL;

    if (ctx->chksum != shortname_checksum((u8 *)e->DIR_Name))
        return NULL;

    return &ctx->buf[ctx->off];
}

int
fat_walk(struct fat_walk_static_params *p, u32 cluster)
{
    const struct fat_volume *const v = p->vol;
    struct fat_walk_long_name_ctx *const ctx = p->ctx;
    u32 entries_count = fat_get_dir_entries_per_cluster(v->hdr);
    struct fat_entry *dentries = NULL;
    struct fat_chain chain;
    int rc;

    if (cluster == 0)
        dentries = fat_get_rootdir(v->hdr, v->type, &cluster);

    if (cluster == 0)
        entries_count = v->hdr->BPB_RootEntCnt; /* root dir on FAT16 */
    else if (!fat_chain_begin(v, &chain, cluster))
        return -1;

    if (ctx)
        fat_drop_long_name(ctx);

    do {

        if (cluster != 0) {

            /*
             * if cluster != 0, cluster is used and entry is overriden.
             * That's because on FAT16 we know only the sector of the root dir.
             * In that case, fat_get_rootdir() returns 0 as cluster. In all the
             * other cases, we need only the cluster.
             */
            dentries = fat_get_pointer_to_cluster_data(v->hdr, chain.clu);
        }

        ASSERT(dentries != NULL);

        for (u32 i = 0; i < entries_count; i++) {

            struct fat_entry *const e = &dentries[i];
            const char *long_name = NULL;
            int ret = 0;

            // that means all the rest of the entries are free.
            if (e->DIR_Name[0] == FAT_ENTRY_LAST)
                return 0;

            // an entry that was used, but now is free, can also be a part of
            // the long name of a deleted file: check this first.
            const bool is_free = e->DIR_Name[0] == FAT_ENTRY_AVAILABLE;

            if (!is_free && is_long_name_entry(e)) {

                if (ctx)
                    fat_handle_long_dir_entry(ctx, (void *)e);

                continue;
            }

            // the first "file" is the volume ID. Skip it.
            if (!is_free && !e->volume_id) {

                if (ctx)
                    long_name = fat_get_long_name(ctx, e);

                ret = p->cb(v->hdr, v->type, e, long_name, p->arg);
            }

            // the parts before this entry are not for the ones after it
            if (ctx)
                fat_drop_long_name(ctx);

            if (ret) {
                /* the callback returns a value != 0 to request a walk STOP. */
                return 0;
            }
        }

        /*
         * In case fat_walk has been called on the root dir on a FAT16,
         * cluster is 0 (invalid) and there is no chain: all the entries are in
         * one area, which has its own size, fixed when the volume was made.
         */
        if (cluster == 0)
            return 0;

        /*
         * If we're here, it means that there is more then one cluster for the
         * entries of this directory, or that we hit an exactly full cluster. We
         * have to follow the chain.
         */
        rc = fat_chain_next(v, &chain);

    } while (rc > 0);

    return rc;
}

/*
 * Gets the cluster to give to fat_walk() for the directory that the entry `e`
 * leads to: its first one, or 0 for the root directory. Returns false if the
 * entry is damaged, and leads to no directory.
 *
 * Only the ".." of a directory in the root leads to the root, with a 0 as first
 * cluster. The number of the root's one, on FAT32, means the same. In any other
 * entry, they would make a directory that contains itself: a program that
 * visits the whole tree would never end.
 */
bool
fat_get_dir_cluster(const struct fat_volume *v, struct fat_entry *e, u32 *clu)
{
    const u32 first_clu = fat_get_first_cluster(e);
    u32 root_clu;

    ASSERT(e->directory);
    fat_get_rootdir(v->hdr, v->type, &root_clu);

    if (!first_clu || first_clu == root_clu) {

        if (memcmp(e->DIR_Name, FAT_DIR_DOT_DOT, sizeof(e->DIR_Name)))
            return false;

        *clu = 0;
        return true;
    }

    *clu = first_clu;
    return fat_is_valid_cluster(v, first_clu);
}

u32 fat_get_cluster_count(struct fat_hdr *hdr)
{
    const u32 FATSz = fat_get_FATSz(hdr);
    const u32 TotSec = fat_get_TotSec(hdr);
    const u32 RootDirSectors = fat_get_root_dir_sectors(hdr);
    const u32 FatAreaSize = hdr->BPB_NumFATs * FATSz;
    const u32 DataSec = TotSec-(hdr->BPB_RsvdSecCnt+FatAreaSize+RootDirSectors);

    return DataSec / hdr->BPB_SecPerClus;
}

enum fat_type fat_get_type(struct fat_hdr *hdr)
{
    const u32 CountofClusters = fat_get_cluster_count(hdr);

    if (CountofClusters < 4085) {

        /* Volume is FAT12 */
        return fat12_type;

    } else if (CountofClusters < 65525) {

        /* Volume is FAT16 */
        return fat16_type;

    } else {

        /* Volume is FAT32 */
        return fat32_type;
    }
}

/*
 * The clusters of a volume are numbered from 2. Returns the number after the
 * last one: all the clusters have an entry in the FAT, so a FAT that is too
 * small for the space of the volume limits their number.
 */
u32 fat_get_end_cluster(struct fat_hdr *hdr)
{
    const u32 fat_bytes = fat_get_FATSz(hdr) * hdr->BPB_BytsPerSec;
    const u32 fat_entries = fat_bytes / fat_get_type(hdr);

    return MIN(fat_get_cluster_count(hdr) + 2, fat_entries);
}

/*
 * Checks the header of a volume: nothing else in an image can be used before
 * this. Returns NULL, or what is wrong with it.
 *
 * `size` is how much memory the image takes, or 0 if it's not known, because
 * only the header has been read. It can be less than what the header says, as
 * the free clusters at the end of the volume might have been left out.
 */
const char *fat_check_header(struct fat_hdr *hdr, size_t size)
{
    const u32 bps = hdr->BPB_BytsPerSec;
    const u32 spc = hdr->BPB_SecPerClus;
    u64 meta_sectors;

    if (bps != 512 && bps != 1024 && bps != 2048 && bps != 4096)
        return "bad sector size";

    if (!spc || (spc & (spc - 1)))
        return "bad cluster size";

    if (!hdr->BPB_RsvdSecCnt || !hdr->BPB_NumFATs || !fat_get_FATSz(hdr))
        return "no reserved sectors or no FAT";

    meta_sectors = (u64)hdr->BPB_NumFATs * fat_get_FATSz(hdr);
    meta_sectors += hdr->BPB_RsvdSecCnt + fat_get_root_dir_sectors(hdr);

    if (meta_sectors >= fat_get_TotSec(hdr))
        return "no space for the data";

    /* The offsets in the image are 32-bit integers */
    if (!size || size > UINT32_MAX)
        size = UINT32_MAX;

    /* With no cluster in use, one sector of the data area is still there */
    if ((meta_sectors + 1) * bps > size)
        return "the image is too short";

    switch (fat_get_type(hdr)) {

        case fat16_type:

            if (!hdr->BPB_FATSz16)
                return "too few clusters for a FAT32";

            return hdr->BPB_RootEntCnt ? NULL : "no root directory";

        case fat32_type:

            if (hdr->BPB_FATSz16 || hdr->BPB_RootEntCnt)
                return "too many clusters for a FAT16";

            if (fat_get_active_fat(hdr) >= hdr->BPB_NumFATs)
                return "the active FAT is not there";

            return NULL;

        default:
            return "FAT12 is not supported";
    }
}

/*
 * Checks a volume in memory, whose image takes `size` bytes, and makes it ready
 * for use. Returns NULL, or what is wrong with it.
 */
const char *
fat_open_volume(struct fat_volume *v, struct fat_hdr *hdr, size_t size)
{
    const char *const err = fat_check_header(hdr, size);
    u32 data_off, data_size, root_cluster;

    if (err)
        return err;

    /* The offsets in the image are 32-bit integers */
    data_off = fat_get_first_data_sector(hdr) * hdr->BPB_BytsPerSec;
    data_size = (u32)MIN(size, (size_t)UINT32_MAX) - data_off;

    *v = (struct fat_volume) {
        .hdr = hdr,
        .type = fat_get_type(hdr),
        .fat = fat_get_active_fat(hdr),
        .end_cluster = MIN(fat_get_end_cluster(hdr),
                           data_size / fat_get_cluster_size(hdr) + 2),
    };

    fat_get_rootdir(hdr, v->type, &root_cluster);

    if (v->type == fat32_type && !fat_is_valid_cluster(v, root_cluster))
        return "the root directory is not in the image";

    return NULL;
}

static void *
fat_get_entry_ptr(struct fat_hdr *h, enum fat_type ft, u32 fatN, u32 clu)
{
    STATIC_ASSERT(fat16_type == 2);
    STATIC_ASSERT(fat32_type == 4);

    ASSERT(ft == fat16_type || ft == fat32_type);
    ASSERT(fatN < h->BPB_NumFATs);

    const u32 FATSz = fat_get_FATSz(h);
    const u32 FATOffset = clu * ft;

    const u32 ThisFATSecNum =
        fatN * FATSz + h->BPB_RsvdSecCnt + (FATOffset / h->BPB_BytsPerSec);

    const u32 ThisFATEntOffset = FATOffset % h->BPB_BytsPerSec;
    u8 *const SecBuf = (u8*)h + ThisFATSecNum * h->BPB_BytsPerSec;

    return SecBuf + ThisFATEntOffset;
}

/*
 * Reads the entry in the FAT 'fatN' for cluster 'clusterN'.
 * The entry may be 16 or 32 bit. It returns 32-bit integer for convenience.
 */
u32
fat_read_fat_entry(struct fat_hdr *h, enum fat_type ft, u32 fatN, u32 clusterN)
{
    void *ptr;
    ASSERT(ft == fat16_type || ft == fat32_type);

    ptr = fat_get_entry_ptr(h, ft, fatN, clusterN);
    return ft == fat16_type ? *(u16 *)ptr : (*(u32 *)ptr) & 0x0FFFFFFF;
}

void
fat_write_fat_entry(struct fat_hdr *h,
                    enum fat_type ft,
                    u32 fatN,
                    u32 clusterN,
                    u32 value)
{
    void *ptr;
    ASSERT(ft == fat16_type || ft == fat32_type);

    ptr = fat_get_entry_ptr(h, ft, fatN, clusterN);

    if (ft == fat16_type) {

        ASSERT((value & 0xFFFF0000U) == 0); /* the top 16 bits cannot be used */
        *(u16 *)ptr = (u16)value;

    } else {

        u32 oldval;
        ASSERT((value & 0xF0000000U) == 0); /* the top 4 bits cannot be used */
        oldval = *(u32 *)ptr & 0xF0000000U;
        *(u32 *)ptr = oldval | value;
    }
}

/*
 * Goes to the first cluster of a chain, whose number is in a directory entry.
 * Returns false, and goes nowhere, if there is no such cluster in the volume.
 */
bool
fat_chain_begin(const struct fat_volume *v, struct fat_chain *c, u32 first_clu)
{
    if (!fat_is_valid_cluster(v, first_clu))
        return false;

    *c = (struct fat_chain) {
        .clu = first_clu,
        .idx = 0,
    };

    return true;
}

/*
 * Goes to the next cluster of a chain. Returns 1, or 0 if there is none, or -1
 * if the chain is damaged: what comes next is not a cluster of the volume, or
 * the chain has more clusters than the volume, which means that it's a loop.
 */
int fat_chain_next(const struct fat_volume *v, struct fat_chain *c)
{
    const u32 val = fat_read_fat_entry(v->hdr, v->type, v->fat, c->clu);

    if (fat_is_end_of_clusterchain(v->type, val))
        return 0;

    if (!fat_is_valid_cluster(v, val) || c->idx + 1 >= v->end_cluster - 2)
        return -1;

    c->clu = val;
    c->idx++;
    return 1;
}

u32 fat_get_first_data_sector(struct fat_hdr *hdr)
{
    u32 RootDirSectors = fat_get_root_dir_sectors(hdr);
    u32 FATSz;

    if (hdr->BPB_FATSz16 != 0) {
        FATSz = hdr->BPB_FATSz16;
    } else {
        struct fat32_header2 *h32 = (struct fat32_header2 *)(hdr + 1);
        FATSz = h32->BPB_FATSz32;
    }

    const u32 FirstDataSector = hdr->BPB_RsvdSecCnt +
        (hdr->BPB_NumFATs * FATSz) + RootDirSectors;

    return FirstDataSector;
}

u32 fat_get_sector_for_cluster(struct fat_hdr *hdr, u32 N)
{
    u32 FirstDataSector = fat_get_first_data_sector(hdr);

    // FirstSectorofCluster
    return ((N - 2) * hdr->BPB_SecPerClus) + FirstDataSector;
}

struct fat_entry *
fat_get_rootdir(struct fat_hdr *hdr, enum fat_type ft, u32 *cluster /* out */)
{
    u32 sector;

    ASSERT(ft == fat16_type || ft == fat32_type);

    if (ft == fat16_type) {

        u32 FirstDataSector =
            (u32)hdr->BPB_RsvdSecCnt + (u32)(hdr->BPB_NumFATs*hdr->BPB_FATSz16);

        sector = FirstDataSector;
        *cluster = 0; /* On FAT16 the root dir entry is NOT a cluster chain! */

    } else {

        /* FAT32 case */
        struct fat32_header2 *h32 = (struct fat32_header2 *) (hdr + 1);
        *cluster = h32->BPB_RootClus;
        sector = fat_get_sector_for_cluster(hdr, *cluster);
    }

    return (struct fat_entry *)((u8 *)hdr + (hdr->BPB_BytsPerSec * sector));
}

/*
 * The characters from 0x80 on, in the DOS code page 437: a FAT volume does not
 * say which code page its short names are in, and this is the usual default.
 */
static const u16 code_page_437[128] =
{
    0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7,
    0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x00EC, 0x00C4, 0x00C5,
    0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9,
    0x00FF, 0x00D6, 0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192,
    0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA, 0x00BA,
    0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB,
    0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556,
    0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510,
    0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F,
    0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567,
    0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B,
    0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580,
    0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4,
    0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229,
    0x2261, 0x00B1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248,
    0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0,
};

/*
 * Copies a part of a short name, the base or the extension, converting it to
 * UTF-8, without the spaces at its end. Returns how many bytes it has written.
 */
static u32
fat_copy_short_name_part(char *dest, const char *part, int len, bool low_case)
{
    u32 written = 0;

    while (len > 0 && part[len - 1] == ' ')
        len--;

    for (int i = 0; i < len; i++) {

        u32 c = (u8)part[i];
        u32 char_len;

        if (c >= 0x80)
            c = code_page_437[c - 0x80];
        else if (low_case)
            c = (u32)tolower((int)c);

        char_len = utf8_char_len(c);
        utf8_write_char(dest + written, c, char_len);
        written += char_len;
    }

    return written;
}

/*
 * Gets the short name of an entry, in UTF-8: `destbuf` must have space for
 * FAT_SHORT_NAME_BUF_SIZE bytes. Returns false if that cannot be the name of a
 * file: it's empty, or it has a slash or a control character in it. Without a
 * long name, such an entry is damaged, and programs must not see it.
 */
bool fat_get_short_name(struct fat_entry *entry, char *destbuf)
{
    const bool base_low = entry->DIR_NTRes & FAT_ENTRY_NTRES_BASE_LOW_CASE;
    const bool ext_low = entry->DIR_NTRes & FAT_ENTRY_NTRES_EXT_LOW_CASE;
    char name[sizeof(entry->DIR_Name)];
    u32 len, ext_len;

    memcpy(name, entry->DIR_Name, sizeof(name));

    /* A name cannot begin with 0xE5, which means a free slot: see the spec */
    if (name[0] == 0x05)
        name[0] = (char)0xE5;

    for (u32 i = 0; i < sizeof(name); i++) {
        if ((u8)name[i] < ' ' || name[i] == '/' || name[i] == 0x7F)
            return false;
    }

    len = fat_copy_short_name_part(destbuf, name, 8, base_low);
    ext_len = fat_copy_short_name_part(destbuf + len + 1, name + 8, 3, ext_low);

    if (ext_len) {
        destbuf[len] = '.';
        len += 1 + ext_len;
    }

    destbuf[len] = 0;
    return len > 0;
}

static bool fat_fetch_next_component(struct fat_search_ctx *ctx)
{
    ASSERT(ctx->pcl == 0);

    /*
     * Fetch a path component from the abspath: we'll use it while iterating
     * the whole directory. On a match, we reset pcl and start a new walk on
     * the subdirectory.
     */

    while (*ctx->path && *ctx->path != '/') {
        ctx->pc[ctx->pcl++] = *ctx->path++;
    }

    ctx->pc[ctx->pcl++] = 0;
    return ctx->pcl != 0;
}

int fat_search_entry_cb(struct fat_hdr *hdr,
                        enum fat_type ft,
                        struct fat_entry *entry,
                        const char *long_name,
                        void *arg)
{
    struct fat_search_ctx *ctx = arg;

    if (ctx->pcl == 0) {
        if (!fat_fetch_next_component(ctx)) {
            // The path was empty, so no path component has been fetched.
            return -1;
        }
    }

    /*
     * NOTE: the following is NOT fully FAT32 compliant: for long names this
     * code compares file names using a CASE SENSITIVE comparison!
     * This HACK allows a UNIX system like Tilck to use FAT32 [case sensitivity
     * is a MUST in UNIX] by just forcing each file to have a long name, even
     * when that is not necessary.
     */

    if (long_name) {

        if (strcmp(long_name, ctx->pc)) {
            // no match, continue.
            return 0;
        }

        // we have a long-name match (case sensitive)

    } else {

        /*
         * no long name: for short names, we do a compliant case INSENSITIVE
         * string comparison.
         */

        if (!fat_get_short_name(entry, ctx->shortname))
            return 0; // damaged entry, continue.

        if (stricmp(ctx->shortname, ctx->pc)) {
            // no match, continue.
            return 0;
        }

        // we have a short-name match (case insensitive)
    }

    // we've found a match.

    if (ctx->single_comp || *ctx->path == 0) {
        ctx->result = entry; // if the path ended, that's it. Just return.
        return -1;
    }

    /*
     * The next char in path MUST be a '/' since otherwise
     * fat_fetch_next_component() would have continued, until a '/' or a
     * '\0' is hit.
     */
    ASSERT(*ctx->path == '/');

    // path's next char is a '/': maybe there are more components in the path.
    ctx->path++;

    if (*ctx->path == 0) {

        /*
         * The path just ended with '/'. That's OK only if entry is acutally is
         * a directory.
         */

        if (entry->directory)
            ctx->result = entry;
        else
            ctx->not_dir = true;

        return -1;
    }

    if (!entry->directory) {
        ctx->not_dir = true; // the path goes on, but not from here: we failed.
        return -1;
    }

    // The path did not end: we have to do a walk in the sub-dir.
    ctx->pcl = 0;
    ctx->subdir = entry;
    return -1;
}

void
fat_init_search_ctx(struct fat_search_ctx *ctx,
                    const char *path,
                    bool single_comp)
{
    bzero(ctx, sizeof(struct fat_search_ctx));

#ifdef __clang_analyzer__
    ctx->pcl = 0;       /* SA: make it sure ctx.pcl is zeroed */
    ctx->result = NULL; /* SA: make it sure ctx.result is zeroed */
#endif

    ctx->path = path;
    ctx->single_comp = single_comp;
}

struct fat_entry *
fat_search_entry(const struct fat_volume *v, const char *abspath, int *err)
{
    struct fat_walk_static_params walk_params;
    struct fat_search_ctx ctx;
    u32 cluster;
    int rc;

    ASSERT(*abspath == '/');
    abspath++;

    if (!*abspath) {
        /* the whole abspath was just '/' */
        u32 unused;
        return fat_get_rootdir(v->hdr, v->type, &unused);
    }

    walk_params = (struct fat_walk_static_params) {
        .ctx = &ctx.walk_ctx,
        .vol = v,
        .cb = &fat_search_entry_cb,
        .arg = &ctx,
    };

    fat_init_search_ctx(&ctx, abspath, false);
    rc = fat_walk(&walk_params, 0);

    while (ctx.subdir) {

        if (!fat_get_dir_cluster(v, ctx.subdir, &cluster)) {
            rc = -1;
            break;
        }

        ctx.subdir = NULL;
        rc = fat_walk(&walk_params, cluster);
    }

    if (err) {
        if (rc < 0)
            *err = -5; /* -EIO */
        else if (ctx.not_dir)
            *err = -20; /* -ENOTDIR */
        else
            *err = !ctx.result ? -2 /* ENOENT */: 0;
    }

    return ctx.result;
}

size_t fat_get_file_size(struct fat_entry *entry)
{
    return entry->DIR_FileSize;
}

/*
 * Returns the number of bytes read. They are fewer than expected if the file is
 * damaged: its chain is shorter than its size, or has something wrong in it.
 */
size_t
fat_read_whole_file(const struct fat_volume *v,
                    struct fat_entry *entry,
                    char *dest_buf,
                    size_t dest_buf_size)
{
    const u32 cs = fat_get_cluster_size(v->hdr);
    const size_t to_read = MIN((size_t)entry->DIR_FileSize, dest_buf_size);
    struct fat_chain chain;
    size_t tot_read = 0;

    if (!to_read || !fat_chain_begin(v, &chain, fat_get_first_cluster(entry)))
        return 0;

    do {

        const size_t n = MIN(to_read - tot_read, (size_t)cs);

        memcpy(dest_buf + tot_read,
               fat_get_pointer_to_cluster_data(v->hdr, chain.clu),
               n);

        tot_read += n;

    } while (tot_read < to_read && fat_chain_next(v, &chain) > 0);

    return tot_read;
}

/*
 * The compaction visits the directories with a recursion, in the bootloaders,
 * where the stack is small: this is the greatest depth of a directory.
 */
#define FAT_COMPACT_MAX_DEPTH                  64

struct compact_ctx {

    struct fat_walk_static_params walk_params;
    u32 ffc;                                     /* first free cluster */
    u32 clusters_left;                           /* clusters not visited yet */
    u32 depth;                                   /* depth of the directory */
    u32 dir_clu;                                 /* its first cluster */
    u32 parent_clu;                              /* the one of its parent */
    bool damaged;                                /* the image is damaged */
};

/*
 * Moves the clusters of a chain to free ones that come before them, if any.
 * `first_clu` is its first cluster: the caller writes back the new value where
 * that number is stored. Returns false if the image is damaged.
 */
static bool
fat_compact_chain(struct compact_ctx *ctx, u32 *first_clu)
{
    const struct fat_volume *const v = ctx->walk_params.vol;
    struct fat_hdr *const hdr = v->hdr;
    const enum fat_type ft = v->type;
    const u32 fat = v->fat;
    struct fat_chain chain;
    u32 prev_clu = 0;
    int rc;

    if (!fat_chain_begin(v, &chain, *first_clu))
        return false;

    do {

        const u32 clu = chain.clu;

        /*
         * A cluster is in one chain only: with more clusters in the chains than
         * in the volume, some chains, or some directories, are not separate.
         */
        if (!ctx->clusters_left)
            return false;

        ctx->clusters_left--;

        /* Move forward `ctx->ffc`, if necessary */
        while (ctx->ffc < clu && fat_read_fat_entry(hdr, ft, fat, ctx->ffc))
            ctx->ffc++;

        if (ctx->ffc < clu) {

            chain.clu = ctx->ffc++;

            memcpy(fat_get_pointer_to_cluster_data(hdr, chain.clu),
                   fat_get_pointer_to_cluster_data(hdr, clu),
                   fat_get_cluster_size(hdr));

            fat_write_fat_entry(hdr, ft, fat, chain.clu,
                                fat_read_fat_entry(hdr, ft, fat, clu));
            fat_write_fat_entry(hdr, ft, fat, clu, 0);

            if (prev_clu)
                fat_write_fat_entry(hdr, ft, fat, prev_clu, chain.clu);
            else
                *first_clu = chain.clu;
        }

        prev_clu = chain.clu;
        rc = fat_chain_next(v, &chain);

    } while (rc > 0);

    return !rc;
}

static int
fat_compact_walk_cb(struct fat_hdr *hdr,
                    enum fat_type ft,
                    struct fat_entry *e,
                    const char *longname,
                    void *arg)
{
    struct compact_ctx *const ctx = arg;
    u32 clu = fat_get_first_cluster(e);

    /*
     * It makes no sense to visit '.' and '..', but the directories that they
     * lead to might have been moved. For the root, the cluster in '..' is 0.
     */

    if (!memcmp(e->DIR_Name, FAT_DIR_DOT, sizeof(e->DIR_Name))) {
        fat_set_first_cluster(e, ctx->dir_clu);
        return 0;
    }

    if (!memcmp(e->DIR_Name, FAT_DIR_DOT_DOT, sizeof(e->DIR_Name))) {
        fat_set_first_cluster(e, ctx->parent_clu);
        return 0;
    }

    if (!e->directory && !clu)
        return 0; /* An empty file has no clusters */

    if (!fat_compact_chain(ctx, &clu)) {
        ctx->damaged = true;
        return -1;
    }

    fat_set_first_cluster(e, clu);

    if (e->directory) {

        const u32 saved_parent_clu = ctx->parent_clu;

        if (ctx->depth == FAT_COMPACT_MAX_DEPTH) {
            ctx->damaged = true;
            return -1;
        }

        ctx->depth++;
        ctx->parent_clu = ctx->dir_clu;
        ctx->dir_clu = clu;

        if (fat_walk(&ctx->walk_params, ctx->dir_clu) < 0)
            ctx->damaged = true;

        ctx->dir_clu = ctx->parent_clu;
        ctx->parent_clu = saved_parent_clu;
        ctx->depth--;
    }

    return ctx->damaged ? -1 : 0; /* stop all the walks, if damaged */
}

/*
 * A FAT32 can have a copy of the header, in one of the reserved sectors: to be
 * called after each change in the header. In a FAT16, there is no copy.
 */
static void fat_update_header_copy(struct fat_hdr *hdr)
{
    const u32 bps = hdr->BPB_BytsPerSec;
    const struct fat32_header2 *const h32 = (struct fat32_header2 *)(hdr + 1);

    if (fat_get_type(hdr) != fat32_type)
        return;

    if (IN_RANGE(h32->BPB_BkBootSec, 1, hdr->BPB_RsvdSecCnt))
        memcpy((char *)hdr + h32->BPB_BkBootSec * bps, hdr, bps);
}

/* The root directory of a FAT32 is a chain too: only the header leads to it */
static bool
fat_compact_root_dir(struct compact_ctx *ctx)
{
    struct fat_hdr *const hdr = ctx->walk_params.vol->hdr;
    struct fat32_header2 *const h32 = (struct fat32_header2 *)(hdr + 1);
    u32 clu = h32->BPB_RootClus;

    if (!fat_compact_chain(ctx, &clu))
        return false;

    h32->BPB_RootClus = clu;
    fat_update_header_copy(hdr);
    return true;
}

/*
 * Moves the clusters in use to the beginning of the volume. Returns false if it
 * finds that the image is damaged: then, the image must not be used anymore.
 *
 * NOTE: when the FAT says that a cluster of a file is free, another file might
 * be moved there before that one is visited. This is not detected: that would
 * take one more visit of all the files, at boot.
 */
bool fat_compact_clusters(const struct fat_volume *v)
{
    struct compact_ctx cctx;

    cctx = (struct compact_ctx) {
        .walk_params = {
            .ctx = NULL,
            .vol = v,
            .cb = &fat_compact_walk_cb,
            .arg = &cctx,
        },
        .ffc = 2,
        .clusters_left = v->end_cluster - 2,
        .depth = 0,
        .dir_clu = 0,
        .parent_clu = 0,
        .damaged = false,
    };

    if (v->type == fat32_type && !fat_compact_root_dir(&cctx))
        return false;

    if (fat_walk(&cctx.walk_params, 0) < 0 || cctx.damaged)
        return false;

    /* Only the active FAT has changed: make the others, if any, copies of it */
    for (u32 i = 0; i < v->hdr->BPB_NumFATs; i++) {

        if (i == v->fat)
            continue;

        memcpy(fat_get_entry_ptr(v->hdr, v->type, i, 0),
               fat_get_entry_ptr(v->hdr, v->type, v->fat, 0),
               fat_get_FATSz(v->hdr) * v->hdr->BPB_BytsPerSec);
    }

    return true;
}

u32
fat_get_first_free_cluster_off(struct fat_hdr *hdr)
{
    const u32 end = fat_get_end_cluster(hdr);
    const enum fat_type ft = fat_get_type(hdr);
    const u32 fat = fat_get_active_fat(hdr);
    u32 clu, ff_sector;

    for (clu = 2; clu < end; clu++) {
        if (!fat_read_fat_entry(hdr, ft, fat, clu))
            break;
    }

    ff_sector = fat_get_sector_for_cluster(hdr, clu);
    return (ff_sector + 1) * hdr->BPB_BytsPerSec;
}

u32
fat_calculate_used_bytes(struct fat_hdr *hdr)
{
    const enum fat_type ft = fat_get_type(hdr);
    const u32 fat = fat_get_active_fat(hdr);
    u32 val, clu, ff_sector;

    for (clu = fat_get_end_cluster(hdr); clu > 2; clu--) {

        val = fat_read_fat_entry(hdr, ft, fat, clu-1);

        if (val && !fat_is_bad_cluster(ft, val))
            break;
    }

    ff_sector = fat_get_sector_for_cluster(hdr, clu);
    return (ff_sector + 1) * hdr->BPB_BytsPerSec;
}

bool fat_is_first_data_sector_aligned(struct fat_hdr *hdr, u32 page_size)
{
    u32 fdc = fat_get_first_data_sector(hdr);
    u32 fdc_off = fdc * hdr->BPB_BytsPerSec;
    return (fdc_off % page_size) == 0;
}

static void fat_set_TotSec(struct fat_hdr *hdr, u32 val)
{
    const bool fits_in_16_bits = val <= UINT16_MAX;

    hdr->BPB_TotSec16 = fits_in_16_bits ? (u16)val : 0;
    hdr->BPB_TotSec32 = fits_in_16_bits ? 0 : val;
}

/*
 * Aligns the first data sector to `page_size`, by moving all the data sectors
 * by a number of bytes between 0 and page_size-1. The volume keeps all of its
 * clusters: if there is no space for them, because of the move, it gets longer.
 *
 * WARNING: this function assumes it is safe to write up to 1 page after the
 * value returned by fat_calculate_used_bytes().
 */
void fat_align_first_data_sector(struct fat_hdr *hdr, u32 page_size)
{
    const u32 used = fat_calculate_used_bytes(hdr);
    const u32 fdc = fat_get_first_data_sector(hdr);
    const u32 bps = hdr->BPB_BytsPerSec;
    const u32 fdc_off = fdc * bps;
    const u32 rem = page_size - (fdc_off % page_size);
    const u32 rem_sectors = rem / hdr->BPB_BytsPerSec;
    const u32 res_data = hdr->BPB_RsvdSecCnt * bps;
    const u32 cluster_count = fat_get_cluster_count(hdr);
    char *const data = (char *)hdr + res_data;

    ASSERT((page_size % bps) == 0);
    ASSERT((rem % bps) == 0);

    if (!rem)
        return; /* already aligned, nothing to do */

    /* Make sure fat_is_first_data_sector_aligned() returns false */
    ASSERT(!fat_is_first_data_sector_aligned(hdr, page_size));

    /* Move forward the data by `rem` bytes */
    memmove(data + rem, data, used - res_data);

    /* Increase the number of reserved sectors by `rem_sectors` */
    hdr->BPB_RsvdSecCnt += rem_sectors;

    if (fat_get_cluster_count(hdr) < cluster_count)
        fat_set_TotSec(hdr, fat_get_TotSec(hdr) + rem_sectors);

    /* Now, make sure fat_is_first_data_sector_aligned() returns true */
    ASSERT(fat_is_first_data_sector_aligned(hdr, page_size));

    /* Finally, zero the data now part of the reserved sectors */
    bzero(data, rem);
    fat_update_header_copy(hdr);
}
