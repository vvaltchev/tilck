/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * The debugger of the kernel: see debugger.h
 *
 * Its two modes have the same code, which does only what is fine in both:
 *
 *  - After a panic, the current task is alone and there is no scheduler. So, a
 *    command allocates no memory and waits for nobody. Nothing can interrupt it
 *    either: what is typed is looked at only between a command and the next.
 *
 *  - At run time, the system goes on, and a program can have its own run of the
 *    debugger on each terminal. So, all that a run has is on its stack, and the
 *    preemption is enabled when it waits for a line and when it writes one.
 *
 * Where the two differ, in_panic() tells which one this is.
 */

#include <tilck_gen_headers/config_debug.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/color_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/string_util.h>

#include <tilck/kernel/debugger.h>
#include <tilck/kernel/syscalls.h>
#include <tilck/kernel/tty.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/fs/vfs.h>
#include <tilck/kernel/fs/vfs_base.h>
#include <tilck/kernel/tty_struct.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/signal.h>
#include <tilck/kernel/fs/devfs.h>
#include <tilck/kernel/elf_utils.h>
#include <tilck/kernel/fault_resumable.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/paging_hw.h>
#include <tilck/kernel/system_mmap.h>

#if KERNEL_PANIC_DEBUGGER

/* What a run of the debugger has. It's on its stack: there can be many */
struct debugger {

    struct tty *tty;    /* its terminal: the text goes there */
    fs_handle h;        /* and the lines that are typed come from this file */
    bool quit;
};

struct debugger_cmd {

    const char *name;
    const char *alias;
    void (*handler)(struct debugger *d, int argc, char **argv);
    const char *help;
};

/* The text is always plain: no colors, no moves of the cursor */
ATTR_PRINTF_LIKE(2) static void
dbg_printf(struct debugger *d, const char *fmt, ...)
{
    char buf[256];
    va_list args;
    int len;

    va_start(args, fmt);
    len = vsnprintk(buf, sizeof(buf), fmt, args);
    va_end(args);

    tty_write_kmsg(d->tty, buf, (size_t)len, DEFAULT_COLOR16);
}

/*
 * At run time, Ctrl+C and Ctrl+Z have to work also in the middle of a command
 * that writes a lot: it ends, and the next read of the terminal does the rest.
 */
static bool dbg_is_interrupted(void)
{
    return !in_panic() &&
           (pending_signals() || get_curr_task()->stop_pending);
}

static void cmd_resolve(struct debugger *d, int argc, char **argv)
{
    ulong addr;

    if (argc != 1) {
        dbg_printf(d, "Expected a symbol\n");
        return;
    }

    addr = find_addr_of_symbol(argv[0]);

    if (addr) {
        dbg_printf(d, "%p\n", TO_PTR(addr));
    } else {
        dbg_printf(d, "Symbol '%s' not found\n", argv[0]);
    }
}

static void cmd_reboot(struct debugger *d, int argc, char **argv)
{
    shutdown_and_reboot();
}

static void cmd_quit(struct debugger *d, int argc, char **argv)
{
    d->quit = true;
}

static void cmd_mmap(struct debugger *d, int argc, char **argv)
{
    struct mem_region m;
    char buf[96];

    dbg_printf(d, "%s\n", MEM_REGION_STR_HEADER);

    for (int i = 0; i < get_mem_regions_count(); i++) {
        get_mem_region(i, &m);
        mem_region_to_str(&m, buf, sizeof(buf));
        dbg_printf(d, "%02d) %s\n", i, buf);
    }
}

static void cmd_print_help(struct debugger *d)
{
    dbg_printf(d, "\n");
    dbg_printf(d, "Syntax:\n");
    dbg_printf(d, "    print [<n>] <fmt> <vaddr/sym>\n");
    dbg_printf(d, "\n");
    dbg_printf(d, "    <n> is the number of consecutive items to print\n");
    dbg_printf(d, "    <fmt> is {i|u|x}<bits>\n");
    dbg_printf(d, "       i - signed integer\n");
    dbg_printf(d, "       u - unsigned integer\n");
    dbg_printf(d, "       x - unsigned integer (hex)\n");
    dbg_printf(d, "\n");
}


static void do_print_val(struct debugger *d, char type, u64 val, ulong w)
{
    switch (type) {

        case 'x':
            switch (w) {
                case 1:
                    dbg_printf(d, "%02x ", *(u8 *)&val);
                    break;
                case 2:
                    dbg_printf(d, "%04x ", *(u16 *)&val);
                    break;
                case 4:
                    dbg_printf(d, "%08x ", *(u32 *)&val);
                    break;
                case 8:
                    dbg_printf(d, "%016" PRIx64 " ", *(u64 *)&val);
                    break;
            }
            break;

        case 'd':
        case 'i':
            switch (w) {
                case 1:
                    dbg_printf(d, "%10d ", *(s8 *)&val);
                    break;
                case 2:
                    dbg_printf(d, "%10d ", *(s16 *)&val);
                    break;
                case 4:
                    dbg_printf(d, "%10d ", *(s32 *)&val);
                    break;
                case 8:
                    dbg_printf(d, "%20" PRId64 " ", *(s64 *)&val);
                    break;
            }
            break;

        case 'u':
            switch (w) {
                case 1:
                    dbg_printf(d, "%10u ", *(u8 *)&val);
                    break;
                case 2:
                    dbg_printf(d, "%10u ", *(u16 *)&val);
                    break;
                case 4:
                    dbg_printf(d, "%10u ", *(u32 *)&val);
                    break;
                case 8:
                    dbg_printf(d, "%20" PRIu64 " ", *(u64 *)&val);
                    break;
            }
            break;
    }
}

/*
 * Reads a value of `len` bytes. It can be a register of a device, that wants
 * one access, as wide as the register. No register is at an address that is not
 * aligned.
 */
static void dbg_load(u64 *dest, const volatile void *va, size_t len)
{
    if ((ulong)va & (len - 1)) {
        memcpy(dest, (const void *)va, len);
        return;
    }

    switch (len) {
        case 1:
            *dest = *(const volatile u8 *)va;
            break;
        case 2:
            *dest = *(const volatile u16 *)va;
            break;
        case 4:
            *dest = *(const volatile u32 *)va;
            break;
        case 8:
            *dest = *(const volatile u64 *)va;
            break;
    }
}

/*
 * As dbg_load(), but the address is what somebody typed: nothing says that it
 * can be read. So, just try: if there is a fault, the answer is no. That holds
 * for the memory of the kernel, of the current process and of a device, after a
 * panic too, and also if the page goes away in the middle.
 */
static bool dbg_try_load(u64 *dest, ulong vaddr, size_t len)
{
    return !fault_resumable_call(ALL_FAULTS_MASK, dbg_load, 3,
                                 dest, TO_PTR(vaddr), len);
}

static void cmd_print(struct debugger *d, int argc, char **argv)
{
    char type;
    u64 val;
    int error = 0;
    ulong vaddr, w, tmp, n = 1;

    if (argc < 2 || argc > 3) {
        cmd_print_help(d);
        return;
    }

    tmp = tilck_strtoul(argv[0], NULL, 10, &error);

    if (!error) {
        n = tmp;
        argc--; argv++;
    }

    if (argc < 2) {
        cmd_print_help(d);
        return;
    }

    type = argv[0][0];

    if (argv[0][1]) {

        w = tilck_strtoul(argv[0]+1, NULL, 10, &error);

        if (error || (w != 8 && w != 16 && w != 32 && w != 64)) {
            dbg_printf(d, "Invalid fmt: '%s'\n", argv[0]);
            return;
        }

        w >>= 3;

    } else {

        switch (type) {

            case 'x':
                w = 1;
                break;

            default:
                w = 4;
                break;
        }
    }

    if (argv[1][0] == '0' && argv[1][1] == 'x') {

        vaddr = tilck_strtoul(argv[1] + 2, NULL, 16, &error);

        if (error) {
            dbg_printf(d, "Invalid vaddr: %s\n", argv[1]);
            return;
        }

    } else {

        vaddr = find_addr_of_symbol(argv[1]);

        if (!vaddr) {
            dbg_printf(d, "Symbol '%s' not found\n", argv[1]);
            return;
        }
    }

    for (ulong i = 0; i < n; i++) {

        if (!(i % (8/w))) {

            if (i > 0)
                dbg_printf(d, "\n");

            if (dbg_is_interrupted())
                return;

            dbg_printf(d, "%p: ", TO_PTR(vaddr));
        }

        if (!dbg_try_load(&val, vaddr, w)) {
            dbg_printf(d, "Read error at vaddr: %p\n", TO_PTR(vaddr));
            return;
        }

        do_print_val(d, type, val, w);
        vaddr += w;
    }

    dbg_printf(d, "\n");
}

static void cmd_help(struct debugger *d, int argc, char **argv);

static void cmd_va2pa(struct debugger *d, int argc, char **argv)
{
    ulong vaddr, pa;
    int err;

    if (argc != 1) {
        dbg_printf(d, "Expected vaddr\n");
        return;
    }

    if (!(argv[0][0] == '0' && argv[0][1] == 'x')) {
        dbg_printf(d, "Expected vaddr\n");
        return;
    }

    vaddr = tilck_strtoul(argv[0] + 2, NULL, 16, &err);

    if (err) {
        dbg_printf(d, "Expected vaddr\n");
        return;
    }

    /* A page table can be freed at any time, but not now */
    disable_preemption();
    {
        err = get_mapping2(get_curr_pdir(), TO_PTR(vaddr), &pa);
    }
    enable_preemption();

    if (err) {
        dbg_printf(d, "The vaddr %p is not mapped in the current pdir\n",
                   TO_PTR(vaddr));
        return;
    }

    dbg_printf(d, "%p\n", TO_PTR(pa));
}

static const struct debugger_cmd all_debug_cmds[] =
{
    { "help", "?", &cmd_help, "show this help" },
    { "resolve", "res", &cmd_resolve, "resolve a symbol to a vaddr" },
    { "print", "p", &cmd_print, "print <n> <fmt> <vaddr/sym>: reads from mem" },
    { "va2pa", NULL, &cmd_va2pa, "va2pa <vaddr>: convert a vaddr to paddr" },
    { "mmap", NULL, &cmd_mmap, "Dump system's memory map" },
    { "quit", NULL, &cmd_quit, "quit the debugger" },
    { "reboot", NULL, &cmd_reboot, "reboot the machine" },
};

static void cmd_help(struct debugger *d, int argc, char **argv)
{
    dbg_printf(d, "\n");
    dbg_printf(d, "%-12s %-8s %s\n", "Name", "Alias", "Help");
    dbg_printf(d, "--------------------------------------------------------\n");

    for (u32 i = 0; i < ARRAY_SIZE(all_debug_cmds); i++) {

        const struct debugger_cmd *cmd = &all_debug_cmds[i];

        dbg_printf(d, "%-12s %-8s %s\n",
                   cmd->name, cmd->alias ? cmd->alias : "", cmd->help);
    }

    dbg_printf(d, "\n");

    if (in_panic())
        dbg_printf(d, "The kernel panicked: `quit` halts the machine.\n");
    else
        dbg_printf(d, "The system is running: `quit` goes back to it.\n");

    dbg_printf(d, "\n");
}

/*
 * After a panic, a signal has no meaning: the task will never go back to its
 * program. But a read of the terminal fails as long as there is one.
 */
static void dbg_drop_signals(void)
{
    disable_preemption();
    {
        drop_all_pending_signals(get_curr_task());
    }
    enable_preemption();
}

/* Runs the command in `line`, `len` bytes that end with a new line */
static void dbg_run_line(struct debugger *d, char *line, int len)
{
    const struct debugger_cmd *cmd;
    char *args[8];
    const int max_args = ARRAY_SIZE(args);
    int last_arg = 0, n_args = 0;

    for (int i = 0; i < len; i++) {
        if (isspace(line[i])) {

            if (i != last_arg && !isspace(line[last_arg])) {

                if (n_args < max_args)
                    args[n_args] = line + last_arg;

                n_args++;    /* count also the words that don't fit */
            }

            line[i] = 0;
            last_arg = i + 1;
        }
    }

    if (!n_args)
        return;

    if (n_args > max_args) {
        dbg_printf(d, "Too many words: %d, the limit is %d\n",
                   n_args, max_args);
        return;
    }

    for (u32 i = 0; i < ARRAY_SIZE(all_debug_cmds); i++) {

        cmd = &all_debug_cmds[i];

        if (!strcmp(cmd->name, args[0])                   ||
            (cmd->alias && !strcmp(cmd->alias, args[0])))
        {
            cmd->handler(d, n_args - 1, args + 1);
            return;
        }
    }

    dbg_printf(d, "Unrecognized command '%s'\n", args[0]);
}

/* Runs the debugger on `t`: returns 0, or the error that made it end */
static int debugger_run(struct tty *t)
{
    struct debugger d = { .tty = t };
    char line[128];
    ssize_t rc;

    if ((rc = devfs_kernel_create_handle_for(t->devfile, &d.h)))
        return (int)rc;

    /* What was typed before the panic was not for the debugger */
    if (in_panic()) {
        dbg_drop_signals();
        tty_inbuf_reset(d.tty);
    }

    dbg_printf(&d, "--- Tilck's %s debugger ---\n",
               in_panic() ? "panic" : "runtime");

    while (!d.quit) {

        dbg_printf(&d, "> ");
        rc = vfs_read(d.h, line, sizeof(line));

        if (rc == -EINTR && in_panic()) {

            /* Ctrl+C: what is lost is just the line that was being typed */
            dbg_drop_signals();
            dbg_printf(&d, "\n");
            continue;
        }

        if (rc < 0)
            break; /* at run time, a signal: it's for the program */

        if (!rc && !in_panic()) {
            dbg_printf(&d, "\n");
            break; /* Ctrl+D, as for any other program */
        }

        dbg_run_line(&d, line, (int)rc);
    }

    devfs_kernel_destory_handle(d.h);
    return rc < 0 ? (int)rc : 0;
}

/*
 * After a panic, the debugger runs on the current tty: it's the one on the
 * screen, it gets the input of the keyboard, and panic() has prepared it: see
 * tty_setup_for_panic(). The tty of the process that panicked does not matter:
 * it can be another one, or the process can have none, like after setsid().
 */
void panic_debugger(void)
{
    struct tty *const t = get_curr_tty();
    const int rc = t ? debugger_run(t) : -ENXIO;

    if (rc)
        printk("ERROR: no terminal for the debugger: %d\n", rc);

    printk("Debugger exit: leaving the system fully halted.\n");
}

#if KERNEL_RUNTIME_DEBUGGER

/*
 * At run time, it's the terminal of the program that asks for the debugger: the
 * one where the user typed its name, no matter which one is on the screen. As
 * for an open of /dev/tty, it's an error when the program has none.
 */
int runtime_debugger(void)
{
    struct tty *const t = get_curr_process_tty();

    return t ? debugger_run(t) : -ENXIO;
}

#endif // #if KERNEL_RUNTIME_DEBUGGER
#endif // #if KERNEL_PANIC_DEBUGGER
