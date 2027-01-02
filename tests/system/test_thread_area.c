/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/syscall.h>

#include "devshell.h"
#include "test_common.h"

/*
 * The thread areas of i386: a task has a few segments of its own, each with an
 * entry of the GDT, and it uses them through the registers fs and gs. The C
 * library uses one for the data of the thread. All of these tests pass on Linux
 * too, where the numbers of the entries are others.
 */

#if defined(__i386__)

#define TA_32BIT                (1u << 0)
#define TA_LIMIT_IN_PAGES       (1u << 4)
#define TA_USEABLE              (1u << 6)

#define TA_NORMAL               (TA_32BIT | TA_LIMIT_IN_PAGES | TA_USEABLE)
#define TA_ANY_ENTRY            ((u32)-1)

struct thread_area {
    u32 entry;
    ulong base;
    u32 limit;
    u32 flags;
};

static u32 ta_value = 0xaaaa;

/* Returns the number of the entry, or -errno */
static int ta_set(u32 entry, void *base, u32 limit, u32 flags)
{
    struct thread_area ta = { entry, (ulong)base, limit, flags };

    if (syscall(SYS_set_thread_area, &ta))
        return -errno;

    return (int)ta.entry;
}

/* The limit of a segment, in bytes, if the CPU finds one for that selector */
static bool ta_selector_limit(u32 selector, u32 *limit)
{
    bool found;

    asmVolatile("lsl %2, %0\n\t"
                "setz %1\n\t"
                : "+r" (*limit), "=q" (found)
                : "r" (selector)
                : "cc");

    return found;
}

static u32 ta_cpu_limit(int entry)
{
    u32 limit = 0;
    DEVSHELL_CMD_ASSERT(ta_selector_limit((u32)entry * 8 + 3, &limit));
    return limit;
}

/* Nobody gave an LDT to this program: its selectors have to be just invalid */
static void ta_no_ldt(void)
{
    u32 limit = 0;

    /* The first entry, with the privilege level of user mode */
    DEVSHELL_CMD_ASSERT(!ta_selector_limit(0x7, &limit));
}

/* A limit has 20 bits: the kernel ignores the other ones */
static void ta_limits(void)
{
    static const struct {
        u32 limit;
        u32 in_bytes;
        u32 in_pages;
    } cases[] = {
        { 0x000fffff, 0x000fffff, 0xffffffff },
        { 0x00100000, 0x00000000, 0x00000fff },
        { 0x12345678, 0x00045678, 0x45678fff },
        { 0xffffffff, 0x000fffff, 0xffffffff },
    };

    int entry;

    entry = ta_set(TA_ANY_ENTRY, &ta_value, 0xfffff, TA_NORMAL);
    DEVSHELL_CMD_ASSERT(entry > 0);

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {

        const u32 limit = cases[i].limit;
        u32 in_bytes, in_pages;
        int rc;

        rc = ta_set((u32)entry, &ta_value, limit, TA_NORMAL);
        DEVSHELL_CMD_ASSERT(rc == entry);
        in_pages = ta_cpu_limit(entry);

        rc = ta_set((u32)entry, &ta_value, limit, TA_32BIT);
        DEVSHELL_CMD_ASSERT(rc == entry);
        in_bytes = ta_cpu_limit(entry);

        printf("Limit %#x: in pages: %#x, in bytes: %#x\n",
               limit, in_pages, in_bytes);

        DEVSHELL_CMD_ASSERT(in_pages == cases[i].in_pages);
        DEVSHELL_CMD_ASSERT(in_bytes == cases[i].in_bytes);
    }
}

/* Test set_thread_area() */
int cmd_thread_area(int argc, char **argv)
{
    sigh_run("No LDT", &ta_no_ldt, 0);
    sigh_run("Limits", &ta_limits, 0);
    return 0;
}

#else

int cmd_thread_area(int argc, char **argv)
{
    printf("Not on x86 (32 bit): skip\n");
    return 0;
}

#endif /* defined(__i386__) */
