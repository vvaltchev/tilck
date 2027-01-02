/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/wait.h>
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
#define TA_EXPAND_DOWN          (1u << 1)
#define TA_CODE                 (2u << 1)
#define TA_CONFORMING_CODE      (3u << 1)
#define TA_READ_ONLY            (1u << 3)
#define TA_LIMIT_IN_PAGES       (1u << 4)
#define TA_NOT_PRESENT          (1u << 5)
#define TA_USEABLE              (1u << 6)
#define TA_UNKNOWN_BITS         (~0x7fu)

#define TA_NORMAL               (TA_32BIT | TA_LIMIT_IN_PAGES | TA_USEABLE)
#define TA_EMPTY                (TA_READ_ONLY | TA_NOT_PRESENT)
#define TA_ANY_ENTRY            ((u32)-1)

struct thread_area {
    u32 entry;
    ulong base;
    u32 limit;
    u32 flags;
};

/* What the segments of the tests have at their beginning */
static u32 ta_values[3] = { 0xaaaa, 0xbbbb, 0xcccc };

/* Returns the number of the entry, or -errno */
static int ta_set(u32 entry, void *base, u32 limit, u32 flags)
{
    struct thread_area ta = { entry, (ulong)base, limit, flags };

    if (syscall(SYS_set_thread_area, &ta))
        return -errno;

    return (int)ta.entry;
}

/* A segment that begins with ta_values[n] */
static int ta_set_value(u32 entry, int n)
{
    return ta_set(entry, &ta_values[n], 0xfffff, TA_NORMAL);
}

static int ta_free(u32 entry)
{
    return ta_set(entry, NULL, 0, TA_EMPTY);
}

static u32 ta_selector(int entry)
{
    return (u32)entry * 8 + 3;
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

static bool ta_cpu_limit(int entry, u32 *limit)
{
    return ta_selector_limit(ta_selector(entry), limit);
}

/* The first word of the segment that fs has now */
static u32 ta_read_fs(void)
{
    u32 val;
    asmVolatile("movl %%fs:0, %0" : "=r" (val));
    return val;
}

static u32 ta_load_fs(int entry)
{
    asmVolatile("movw %w0, %%fs" : : "r" (ta_selector(entry)));
    return ta_read_fs();
}

static void ta_wait_child(int pid)
{
    int rc, wstatus;

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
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

    entry = ta_set_value(TA_ANY_ENTRY, 0);
    DEVSHELL_CMD_ASSERT(entry > 0);

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {

        const u32 limit = cases[i].limit;
        u32 in_bytes = 0, in_pages = 0;
        int rc;

        rc = ta_set((u32)entry, ta_values, limit, TA_NORMAL);
        DEVSHELL_CMD_ASSERT(rc == entry);
        DEVSHELL_CMD_ASSERT(ta_cpu_limit(entry, &in_pages));

        rc = ta_set((u32)entry, ta_values, limit, TA_32BIT);
        DEVSHELL_CMD_ASSERT(rc == entry);
        DEVSHELL_CMD_ASSERT(ta_cpu_limit(entry, &in_bytes));

        printf("Limit %#x: in pages: %#x, in bytes: %#x\n",
               limit, in_pages, in_bytes);

        DEVSHELL_CMD_ASSERT(in_pages == cases[i].in_pages);
        DEVSHELL_CMD_ASSERT(in_bytes == cases[i].in_bytes);
    }
}

/* Which descriptors are valid, and which ones are empty */
static void ta_descriptors(void)
{
    static const struct {
        u32 flags;
        bool valid;
    } cases[] = {
        { TA_NORMAL | TA_READ_ONLY,         true  },
        { TA_NORMAL | TA_EXPAND_DOWN,       true  },
        { TA_NORMAL | TA_UNKNOWN_BITS,      true  },
        { TA_32BIT,                         true  },
        { TA_LIMIT_IN_PAGES | TA_USEABLE,   false },
        { TA_NORMAL | TA_CODE,              false },
        { TA_NORMAL | TA_CONFORMING_CODE,   false },
        { TA_NORMAL | TA_NOT_PRESENT,       false },
        { TA_EMPTY,                         false },
        { 0,                                false },
    };

    static const u32 empty[] = {
        TA_EMPTY, TA_EMPTY | TA_UNKNOWN_BITS, 0, TA_UNKNOWN_BITS,
    };

    int entry, rc;
    u32 limit = 0;

    entry = ta_set_value(TA_ANY_ENTRY, 0);
    DEVSHELL_CMD_ASSERT(entry > 0);

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {
        rc = ta_set((u32)entry, ta_values, 0xfffff, cases[i].flags);
        printf("Flags %#x: %d\n", cases[i].flags, rc);
        DEVSHELL_CMD_ASSERT(rc == (cases[i].valid ? entry : -EINVAL));
        DEVSHELL_CMD_ASSERT(ta_cpu_limit(entry, &limit));
    }

    for (int i = 0; i < ARRAY_SIZE(empty); i++) {

        rc = ta_set_value((u32)entry, 0);
        DEVSHELL_CMD_ASSERT(rc == entry);

        rc = ta_set((u32)entry, NULL, 0, empty[i]);
        printf("Flags %#x, with no base and no limit: %d\n", empty[i], rc);
        DEVSHELL_CMD_ASSERT(rc == entry);
        DEVSHELL_CMD_ASSERT(!ta_cpu_limit(entry, &limit));
    }

    /* With -1, an empty descriptor only tells which entry is free */
    rc = ta_free(TA_ANY_ENTRY);
    DEVSHELL_CMD_ASSERT(rc == entry);
}

/* A segment in use cannot become one that is not present: nothing changes */
static void ta_not_present(void)
{
    int entry, rc;

    entry = ta_set_value(TA_ANY_ENTRY, 0);
    DEVSHELL_CMD_ASSERT(entry > 0);
    DEVSHELL_CMD_ASSERT(ta_load_fs(entry) == ta_values[0]);

    rc = ta_set((u32)entry, ta_values, 0xfffff, TA_NORMAL | TA_NOT_PRESENT);
    DEVSHELL_CMD_ASSERT(rc == -EINVAL);
    DEVSHELL_CMD_ASSERT(ta_read_fs() == ta_values[0]);
}

/*
 * Set a thread area while ds, es, fs and gs have all `selector`: a segment that
 * begins at 0, without a limit. Then sleep, so that other tasks run, and look
 * at the four registers. No C code runs before they have their own values back.
 */
static int ta_set_in_use(const struct thread_area *ta, u32 selector, u16 *regs)
{
    int rc;

    asmVolatile("pushl %%ds\n\t"
                "pushl %%es\n\t"
                "pushl %%fs\n\t"
                "pushl %%gs\n\t"
                "movw %%dx, %%ds\n\t"
                "movw %%dx, %%es\n\t"
                "movw %%dx, %%fs\n\t"
                "movw %%dx, %%gs\n\t"
                "int $0x80\n\t"
                "movl %%eax, %%esi\n\t"
                "movl %[poll], %%eax\n\t"
                "xorl %%ebx, %%ebx\n\t"       /* no files: just 1 ms */
                "xorl %%ecx, %%ecx\n\t"
                "movl $1, %%edx\n\t"
                "int $0x80\n\t"
                "movw %%gs, %%dx\n\t"
                "popl %%gs\n\t"
                "movw %%fs, %%cx\n\t"
                "popl %%fs\n\t"
                "movw %%es, %%bx\n\t"
                "popl %%es\n\t"
                "movw %%ds, %%ax\n\t"
                "popl %%ds\n\t"
                : "=S" (rc),
                  "=a" (regs[0]), "=b" (regs[1]), "=c" (regs[2]), "=d" (regs[3])
                : "a" (SYS_set_thread_area), "b" (ta), "d" (selector),
                  [poll] "i" (SYS_poll)
                : "memory", "cc");

    return rc;
}

/* The same, but it's the stack that is in that segment, and with no sleep */
static int ta_set_in_use_by_stack(const struct thread_area *ta, u32 *selector)
{
    int rc;

    asmVolatile("movl %%ss, %%ecx\n\t"
                "movw %w1, %%ss\n\t"
                "int $0x80\n\t"
                "movw %%ss, %w1\n\t"
                "movl %%ecx, %%ss\n\t"
                : "=a" (rc), "+d" (*selector)
                : "a" (SYS_set_thread_area), "b" (ta)
                : "ecx", "memory", "cc");

    return rc;
}

/* A segment as the normal one of the programs */
static int ta_set_flat(void)
{
    const int entry = ta_set(TA_ANY_ENTRY, NULL, 0xfffff, TA_NORMAL);
    DEVSHELL_CMD_ASSERT(entry > 0);
    return entry;
}

static void
ta_check_in_use(const char *what,
                const struct thread_area *ta,
                u32 selector,
                u32 expected)
{
    u16 regs[4];
    int rc;

    rc = ta_set_in_use(ta, selector, regs);
    printf("%s: selector: %#x, then: ds: %#x, es: %#x, fs: %#x, gs: %#x\n",
           what, selector, regs[0], regs[1], regs[2], regs[3]);

    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int i = 0; i < ARRAY_SIZE(regs); i++)
        DEVSHELL_CMD_ASSERT(regs[i] == expected);
}

/*
 * When a segment goes away, the registers that have it get the null one, no
 * matter which privilege level is in their selector. The 64-bit kernel of Linux
 * does that at once only for the level 3: for the others, at the next switch to
 * the task. So, we look at them after a sleep.
 */
static void ta_in_use(void)
{
    struct thread_area ta = {0};
    int entry, other_entry;

    for (u32 rpl = 0; rpl < 4; rpl++) {

        entry = ta_set_flat();
        ta = (struct thread_area) { (u32)entry, 0, 0, TA_EMPTY };
        ta_check_in_use("Removed", &ta, (u32)entry * 8 + rpl, 0);
    }

    entry = ta_set_flat();
    other_entry = ta_set_flat();

    ta.entry = (u32)other_entry;
    ta_check_in_use("Another one removed",
                    &ta, ta_selector(entry), ta_selector(entry));

    ta = (struct thread_area) {
        (u32)entry, 0, 0xffff, TA_NORMAL | TA_READ_ONLY
    };
    ta_check_in_use("Changed", &ta, ta_selector(entry), ta_selector(entry));
}

/* The same for the stack, when its segment is still good for that */
static void ta_stack_in_use(void)
{
    const int entry = ta_set_flat();
    const int other_entry = ta_set_flat();
    u32 selector = ta_selector(entry);
    int rc;

    struct thread_area ta = { (u32)other_entry, 0, 0, TA_EMPTY };

    rc = ta_set_in_use_by_stack(&ta, &selector);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(selector == ta_selector(entry));

    ta = (struct thread_area) { (u32)entry, 0, 0xffffe, TA_NORMAL };
    rc = ta_set_in_use_by_stack(&ta, &selector);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(selector == ta_selector(entry));
}

static sigjmp_buf ta_segv_jmp;
static volatile u32 ta_segv_cs, ta_segv_ss;

static void ta_segv_handler(int sig)
{
    u32 cs, ss;

    asmVolatile("movl %%cs, %0\n\t"
                "movl %%ss, %1\n\t"
                : "=r" (cs), "=r" (ss));

    ta_segv_cs = cs;
    ta_segv_ss = ss;
    siglongjmp(ta_segv_jmp, 1);
}

/* The stack cannot be in a segment like that: the program gets SIGSEGV */
static void ta_stack_lost(u32 limit, u32 flags)
{
    const int entry = ta_set_flat();
    const struct thread_area ta = { (u32)entry, 0, limit, flags };
    u32 selector = ta_selector(entry);
    u32 normal_ss;

    asmVolatile("movl %%ss, %0" : "=r" (normal_ss));

    if (!sigsetjmp(ta_segv_jmp, 1)) {
        ta_set_in_use_by_stack(&ta, &selector);
        DEVSHELL_CMD_ASSERT(false);
    }

    printf("In the handler: cs: %#x, ss: %#x\n", ta_segv_cs, ta_segv_ss);
    DEVSHELL_CMD_ASSERT((ta_segv_cs & 3) == 3);
    DEVSHELL_CMD_ASSERT(ta_segv_ss == normal_ss);
}

static void ta_stack_removed(void)
{
    ta_stack_lost(0, TA_EMPTY);
}

static void ta_stack_removed_handled(void)
{
    sigh_install(SIGSEGV, &ta_segv_handler);
    ta_stack_lost(0, TA_EMPTY);
}

static void ta_stack_read_only_handled(void)
{
    sigh_install(SIGSEGV, &ta_segv_handler);
    ta_stack_lost(0xfffff, TA_NORMAL | TA_READ_ONLY);
}

/* The kernel writes in the struct only the number of an entry that it chose */
static void ta_read_only_struct(void)
{
    static const char path[] = "/tmp/thread_area";
    struct thread_area *map;
    int fd, rc;

    struct thread_area ta = {
        TA_ANY_ENTRY, (ulong)&ta_values[1], 0xfffff, TA_NORMAL,
    };

    fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    unlink(path);

    rc = write(fd, &ta, sizeof(ta));
    DEVSHELL_CMD_ASSERT(rc == sizeof(ta));
    map = mmap(NULL, PAGE_SIZE, PROT_READ, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);

    rc = syscall(SYS_set_thread_area, map);
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EFAULT);

    /* That took nothing: all the entries but the one of the C library */
    ta.entry = (u32)ta_set_value(TA_ANY_ENTRY, 0);
    DEVSHELL_CMD_ASSERT((int)ta.entry > 0);
    DEVSHELL_CMD_ASSERT(ta_set_value(TA_ANY_ENTRY, 0) > 0);

    rc = pwrite(fd, &ta, sizeof(ta), 0);
    DEVSHELL_CMD_ASSERT(rc == sizeof(ta));

    rc = syscall(SYS_set_thread_area, map);
    DEVSHELL_CMD_ASSERT(!rc);
    DEVSHELL_CMD_ASSERT(ta_load_fs((int)ta.entry) == ta_values[1]);
}

/* The entries that are not for the programs. The first one is the null one */
static void ta_bad_entries(void)
{
    static const u32 entries[] = { 0, 1, 2, 3, 4, 5, 8191, 8192, (u32)-2 };

    for (int i = 0; i < ARRAY_SIZE(entries); i++) {

        const int rc1 = ta_set_value(entries[i], 0);
        const int rc2 = ta_free(entries[i]);

        printf("Entry %d: set: %d, free: %d\n", (int)entries[i], rc1, rc2);
        DEVSHELL_CMD_ASSERT(rc1 == -EINVAL && rc2 == -EINVAL);
    }
}

/* With an empty descriptor an entry is free again, and nobody else gets it */
static void ta_free_entry(void)
{
    int entry, rc, pid;
    u32 limit = 0;

    entry = ta_set_value(TA_ANY_ENTRY, 0);
    DEVSHELL_CMD_ASSERT(entry > 0);

    rc = ta_free((u32)entry);
    DEVSHELL_CMD_ASSERT(rc == entry);
    DEVSHELL_CMD_ASSERT(!ta_cpu_limit(entry, &limit));

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        rc = ta_set_value(TA_ANY_ENTRY, 1);
        DEVSHELL_CMD_ASSERT(rc == entry);
        DEVSHELL_CMD_ASSERT(ta_load_fs(entry) == ta_values[1]);
        _exit(0);
    }

    ta_wait_child(pid);
    DEVSHELL_CMD_ASSERT(!ta_cpu_limit(entry, &limit));

    rc = ta_set_value(TA_ANY_ENTRY, 2);
    DEVSHELL_CMD_ASSERT(rc == entry);
    DEVSHELL_CMD_ASSERT(ta_load_fs(entry) == ta_values[2]);
}

/*
 * Each of the two tasks has in the same entry a segment of its own, and does
 * not see the entry that only the other one has.
 */
static void ta_fork(void)
{
    int to_child[2], to_parent[2];
    int entry, other_entry, rc, pid;
    u32 limit = 0;
    char c = 0;

    DEVSHELL_CMD_ASSERT(!pipe(to_child) && !pipe(to_parent));

    entry = ta_set_value(TA_ANY_ENTRY, 0);
    DEVSHELL_CMD_ASSERT(entry > 0);
    DEVSHELL_CMD_ASSERT(ta_load_fs(entry) == ta_values[0]);

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        DEVSHELL_CMD_ASSERT(ta_read_fs() == ta_values[0]);
        rc = ta_set_value((u32)entry, 1);
        DEVSHELL_CMD_ASSERT(rc == entry);
        other_entry = ta_set_value(TA_ANY_ENTRY, 1);
        DEVSHELL_CMD_ASSERT(other_entry > 0);

        /* Now the parent looks at its own segment, and changes it */
        rc = write(to_parent[1], &other_entry, sizeof(other_entry));
        DEVSHELL_CMD_ASSERT(rc == sizeof(other_entry));
        DEVSHELL_CMD_ASSERT(read(to_child[0], &c, 1) == 1);
        DEVSHELL_CMD_ASSERT(ta_read_fs() == ta_values[1]);
        _exit(0);
    }

    rc = read(to_parent[0], &other_entry, sizeof(other_entry));
    DEVSHELL_CMD_ASSERT(rc == sizeof(other_entry));
    DEVSHELL_CMD_ASSERT(ta_read_fs() == ta_values[0]);
    DEVSHELL_CMD_ASSERT(!ta_cpu_limit(other_entry, &limit));

    rc = ta_set_value((u32)entry, 2);
    DEVSHELL_CMD_ASSERT(rc == entry);
    DEVSHELL_CMD_ASSERT(write(to_child[1], &c, 1) == 1);

    ta_wait_child(pid);
    DEVSHELL_CMD_ASSERT(ta_read_fs() == ta_values[2]);
}

/* A new program has just the entry of its C library: nothing of the old one */
static void ta_execve(void)
{
    static const char cmd[] = "thread_area";

    DEVSHELL_CMD_ASSERT(ta_set_value(TA_ANY_ENTRY, 0) > 0);
    DEVSHELL_CMD_ASSERT(ta_set_value(TA_ANY_ENTRY, 1) > 0);

    execl(get_devshell_path(), "devshell", "-c", cmd, "new_program", NULL);
    DEVSHELL_CMD_ASSERT(false);
}

static int ta_new_program(void)
{
    DEVSHELL_CMD_ASSERT(ta_set_value(TA_ANY_ENTRY, 0) > 0);
    DEVSHELL_CMD_ASSERT(ta_set_value(TA_ANY_ENTRY, 1) > 0);
    DEVSHELL_CMD_ASSERT(ta_set_value(TA_ANY_ENTRY, 2) == -ESRCH);
    return 0;
}

/* Test set_thread_area() */
int cmd_thread_area(int argc, char **argv)
{
    if (argc > 0 && !strcmp(argv[0], "new_program"))
        return ta_new_program();

    sigh_run("No LDT", &ta_no_ldt, 0);
    sigh_run("Limits", &ta_limits, 0);
    sigh_run("Descriptors", &ta_descriptors, 0);
    sigh_run("Not present", &ta_not_present, 0);
    sigh_run("In use", &ta_in_use, 0);
    sigh_run("In use by the stack", &ta_stack_in_use, 0);
    sigh_run("Stack removed", &ta_stack_removed, -SIGSEGV);
    sigh_run("Stack removed, handler", &ta_stack_removed_handled, 0);
    sigh_run("Stack read-only, handler", &ta_stack_read_only_handled, 0);
    sigh_run("Read-only struct", &ta_read_only_struct, 0);
    sigh_run("Bad entries", &ta_bad_entries, 0);
    sigh_run("Free an entry", &ta_free_entry, 0);
    sigh_run("fork()", &ta_fork, 0);
    sigh_run("execve()", &ta_execve, 0);
    return 0;
}

#else

int cmd_thread_area(int argc, char **argv)
{
    printf("Not on x86 (32 bit): skip\n");
    return 0;
}

#endif /* defined(__i386__) */
