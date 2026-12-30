/* SPDX-License-Identifier: BSD-2-Clause */
/* style_check: disable verbose_type_name */

#pragma once

#include <tilck/common/basic_defs.h>
#include <tilck/kernel/signal.h>

#include <features.h>   // system header

#if defined(__GLIBC__) && !defined(__USE_LARGEFILE64)
    #define __USE_LARGEFILE64
#endif

#include <sys/types.h>    // system header
#include <sys/time.h>     // system header
#include <sys/times.h>    // system header
#include <sys/uio.h>      // system header
#include <sys/select.h>   // system header
#include <sys/resource.h> // system header
#include <time.h>         // system header
#include <poll.h>         // system header
#include <utime.h>        // system header
#include <sys/stat.h>     // system header
#include <unistd.h>       // system header
#include <sys/utsname.h>  // system header
#include <sys/stat.h>     // system header
#include <fcntl.h>        // system header
#include <arpa/inet.h>    // system header

/*
 * RUSAGE_THREAD is linux-specific, so it
 * may not be defined by sys/resource.h
 */
#ifndef RUSAGE_THREAD
    #define RUSAGE_THREAD 1
#endif

#ifndef AT_EMPTY_PATH
    #define AT_EMPTY_PATH 0x1000
#endif

/* The fcntl() commands of the OFD locks are Linux-specific as well */
#ifndef F_OFD_GETLK
    #define F_OFD_GETLK   36
    #define F_OFD_SETLK   37
    #define F_OFD_SETLKW  38
#endif

#define MAX_SYSCALLS 500

typedef u64 tilck_ino_t;

/* From the man page of getdents64() */
struct linux_dirent64 {
    u64            d_ino;    /* 64-bit inode number */
    u64            d_off;    /* 64-bit offset to next structure */
    unsigned short d_reclen; /* Size of this dirent */
    unsigned char  d_type;   /* File type */
    char           d_name[]; /* Filename (null-terminated) */
};

struct k_sigaction {

    union {
        void (*handler)(int);
        void (*sigact_handler)(int, void * /* siginfo */, void *);
    };

    ulong sa_flags;
    void (*restorer)(void);
    ulong sa_mask[K_SIGACTION_MASK_WORDS];
};

/*
 * Classic timeval struct, with pointer-size tv_sec and tv_usec.
 * Suffers from the Y2038 bug on 32-bit systems.
 */
struct k_timeval {

    long tv_sec;
    long tv_usec;
};

/*
 * Classic utimbuf using pointer-size as time_t.
 * Suffers from the Y2038 bug on 32-bit systems.
 */
struct k_utimbuf {

    long actime;
    long modtime;
};

struct k_rusage {

    struct k_timeval ru_utime;
    struct k_timeval ru_stime;

/* linux extentions */
    long ru_maxrss;
    long ru_ixrss;
    long ru_idrss;
    long ru_isrss;
    long ru_minflt;
    long ru_majflt;
    long ru_nswap;
    long ru_inblock;
    long ru_oublock;
    long ru_msgsnd;
    long ru_msgrcv;
    long ru_nsignals;
    long ru_nvcsw;
    long ru_nivcsw;

    long reserved[16];
};

#ifdef BITS32
    STATIC_ASSERT(sizeof(struct k_rusage) == 136);
#endif

/*
 * Classic (old) timespec. Suffers from the Y2038 bug on ALL systems.
 */
struct k_timespec32 {

    s32 tv_sec;
    long tv_nsec;
};

/*
 * Modern timespec struct.
 */
struct k_timespec64 {

    s64 tv_sec;
    long tv_nsec;
};

/*
 * The one that the programs pass to the system calls with a 64-bit time. On a
 * 32-bit machine it's longer than the one above, and that matters where there's
 * an array of them. There, the upper half of tv_nsec has no meaning.
 */
struct k_user_timespec64 {

    s64 tv_sec;
    s64 tv_nsec;
};



#if defined(__i386__)

/*
 * Classic stat64 struct for 32-bit systems.
 *
 * It replaced the older "struct stat" which had no forced 64-bit fields on
 * 32-bit systems. For example, st_dev was just a long. But the story is not
 * over: before "struct stat" there was a version of that struct now called
 * "__old_kernel_stat" in Linux that used short for many fields like st_dev,
 * st_ino, st_uid etc.
 *
 * Suffers from the Y2038 bug because of the k_timespec32 fields. Workaround
 * used by libmusl? Using statx() and struct statx.
 */
struct k_stat64 {
    u64 st_dev;
    u32 __st_dev_padding;
    ulong __st_ino_truncated;
    u32 st_mode;
    u32 st_nlink;
    ulong st_uid;
    ulong st_gid;
    u64 st_rdev;
    u32 __st_rdev_padding;
    s64 st_size;
    ulong st_blksize;
    s64 st_blocks;
    struct k_timespec32 st_atim;
    struct k_timespec32 st_mtim;
    struct k_timespec32 st_ctim;
    u64 st_ino;
};

#elif defined(__riscv) && __riscv_xlen == 32

struct k_stat64 {
    u64 st_dev;
    u64 st_ino;
    u32 st_mode;
    u32 st_nlink;
    u32 st_uid;
    u32 st_gid;
    u64 st_rdev;
    u64 __pad1;
    s64 st_size;
    int st_blksize;
    int __pad2;
    s64 st_blocks;
    struct k_timespec32 st_atim;
    struct k_timespec32 st_mtim;
    struct k_timespec32 st_ctim;
    u32 __unused4;
    u32 __unused5;
};

#elif defined(__x86_64__)

/*
 * Modern struct stat for 64-bit systems.
 * Note: it's called simply "stat" in the Linux kernel.
 */
struct k_stat64 {
    ulong st_dev;
    ulong st_ino;
    ulong st_nlink;
    u32 st_mode;
    u32 st_uid;
    u32 st_gid;
    u32 __pad0;
    ulong st_rdev;
    long st_size;
    long st_blksize;
    long st_blocks;
    struct k_timespec64 st_atim;
    struct k_timespec64 st_mtim;
    struct k_timespec64 st_ctim;
    long __pad3[3];
};

#elif (defined(__riscv) && __riscv_xlen == 64) || defined(__aarch64__)

struct k_stat64 {
    ulong st_dev;
    ulong st_ino;
    u32 st_mode;
    u32 st_nlink;
    u32 st_uid;
    u32 st_gid;
    ulong st_rdev;
    ulong __pad1;
    long st_size;
    int st_blksize;
    int __pad2;
    long st_blocks;
    struct k_timespec64 st_atim;
    struct k_timespec64 st_mtim;
    struct k_timespec64 st_ctim;
    u32 __unused4;
    u32 __unused5;
};

#endif /* __i386__ */


/*
 * Linux-internal __O_* constants (from <asm-generic/fcntl.h>).
 * Platforms that define their own O_DIRECTORY etc. (via <fcntl.h>) will
 * skip the O_xxx fallbacks below, but the __O_xxx forms are still needed
 * because Tilck kernel code references them directly.
 */
#ifndef __O_DIRECTORY
    #define __O_DIRECTORY  0200000
#endif

#ifndef __O_TMPFILE
    #define __O_TMPFILE  020000000
#endif

#ifndef __O_DIRECT
    #define __O_DIRECT     040000
#endif

#ifndef __O_NOATIME
    #define __O_NOATIME  01000000
#endif

#ifndef __O_PATH
    #define __O_PATH    010000000
#endif

#ifndef O_LARGEFILE
    #define O_LARGEFILE    0100000
#endif

#ifndef O_DIRECTORY
    #define O_DIRECTORY __O_DIRECTORY
#endif

#ifndef O_TMPFILE
    #define O_TMPFILE (__O_TMPFILE | O_DIRECTORY)
#endif

#ifndef O_DIRECT
    #define O_DIRECT __O_DIRECT
#endif

#ifndef O_NOATIME
    #define O_NOATIME __O_NOATIME
#endif

#ifndef O_PATH
    #define O_PATH __O_PATH
#endif

#define FCNTL_CHANGEABLE_FL (                                         \
    O_APPEND      |                                                   \
    O_ASYNC       |                                                   \
    O_DIRECT      |                                                   \
    O_NOATIME     |                                                   \
    O_NONBLOCK                                                        \
)

/*
 * The flags of open() that are of the open file: its handle has them, and
 * fcntl(F_GETFL) returns them. The others are for the opening only (O_CREAT,
 * O_EXCL, O_NOCTTY, O_TRUNC) or of the descriptor (O_CLOEXEC). The two sets are
 * the ones of Linux.
 */
#define OPEN_FILE_FL (                                                \
    FCNTL_CHANGEABLE_FL   |                                           \
    O_ACCMODE             |                                           \
    O_DIRECTORY           |                                           \
    O_DSYNC               |                                           \
    O_LARGEFILE           |                                           \
    O_NOFOLLOW            |                                           \
    O_PATH                |                                           \
    O_SYNC                                                            \
)

#if defined(__i386__)

/*
 * On i386, fcntl64() takes the record lock commands in two flavors: with a
 * struct flock64, which <fcntl.h> names F_GETLK, F_SETLK and F_SETLKW, and
 * the original ones, with a 32-bit off_t in struct flock, which it does not
 * name at all.
 */
#define FCNTL_GETLK_OFF32         5
#define FCNTL_SETLK_OFF32         6
#define FCNTL_SETLKW_OFF32        7

#endif

#define EXITCODE(ret, sig)    ((ret) << 8 | (sig))
#define STOPCODE(sig)          ((sig) << 8 | 0x7f)
#define IS_STOPCODE(st)    (((st) & 0xff) == 0x7f)
#define CONTINUED                           0xffff
#define COREFLAG                              0x80

