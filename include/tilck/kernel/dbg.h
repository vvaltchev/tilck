/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * How to look at a kernel that may be broken: for the report of a panic, and
 * for the debugger. The design is in docs/plans/debugger-design.md.
 *
 * For the code in kernel/dbg/, the rest of the kernel is data to read and not
 * code to call: no lock, no allocation, no printk(), no terminal. And no
 * pointer that comes from the kernel is followed: dbg_read() is for that.
 */

#pragma once
#include <tilck/common/basic_defs.h>
#include <tilck/kernel/hal_types.h>
#include <tilck/kernel/hal.h>

/* All that it takes to write on the framebuffer, with a font in PSF format */
struct dbg_framebuffer {

    ulong paddr;
    u32 pitch;
    u32 width;
    u32 height;
    u32 bytes_per_pixel;    /* 3 or 4 */

    const u8 *glyphs;
    u32 glyph_size;
    u32 font_w;
    u32 font_h;
};

#if defined(__i386__) || defined(UNIT_TEST_ENVIRONMENT)

/*
 * To call once at boot, when the map of the memory has its final form: it makes
 * a copy of what dbg_read() needs to know.
 */
void dbg_save_ram_map(void);

/* The same for the framebuffer, if there is one. The font is not copied. */
void dbg_save_framebuffer(const struct dbg_framebuffer *info);

/*
 * The first 4 KB of what has been written, for who has to show it on a terminal
 * too. It's there only in a kernel with KERNEL_PANIC_DEBUGGER.
 */
size_t dbg_get_written_text(const char **text);

#else

/* Only i386 has the code in kernel/dbg/, for now */
static inline void dbg_save_ram_map(void) { }
static inline void dbg_save_framebuffer(const struct dbg_framebuffer *i) { }

static inline size_t dbg_get_written_text(const char **text)
{
    *text = NULL;
    return 0;
}

#endif

/*
 * To call before the first dbg_read(). Returns false if there is no good copy
 * of the map: because it's too early in the boot, or because something has
 * written there. Then, only the image of the kernel can be read.
 */
bool dbg_check_ram_map(void);

/* Is all of this physical memory RAM, and in the kernel's linear mapping? */
bool dbg_is_ram(ulong paddr, size_t len);

/* Is any part of it? */
bool dbg_has_ram(ulong paddr, size_t len);

/*
 * The checked reads: false means that a part of it cannot be read, and that
 * what is in `dest` has no meaning. They cannot fault, whatever the address is
 * and whatever the page tables of the kernel have become, as they look at
 * nothing before they know that it's RAM. The memory of a device is not: to
 * read a register can change the device.
 *
 * dbg_read() takes a virtual address, as seen with the page directory that is
 * at the physical address `pdir`. Its page tables are just data, read in the
 * same way: the CPU may be using others.
 */
bool dbg_read_phys(ulong paddr, void *dest, size_t len);
bool dbg_read(ulong pdir, ulong vaddr, void *dest, size_t len);

/*
 * As dbg_read(), for a string. In `dest` there is always one, with at most
 * `size` bytes: a longer one is cut, and so is one that goes on where nothing
 * can be read. False means that not even its first byte can be, or that `size`
 * is 0: then, nothing is written.
 */
bool dbg_read_str(ulong pdir, ulong vaddr, char *dest, size_t size);

/*
 * For dbg_read(): finds `vaddr` in the page tables, walking them with
 * dbg_read_phys(). Returns false if nothing is mapped there.
 */
bool arch_dbg_walk_ptables(ulong pdir, ulong vaddr, ulong *paddr);

/*
 * The copy of the description of the framebuffer, or NULL if there is no good
 * one: see dbg_check_ram_map().
 */
const struct dbg_framebuffer *dbg_get_framebuffer(void);

/*
 * To call before writing anything. The screen is the framebuffer, that is
 * mapped at `fb_vaddr`, or the one of the text mode of a PC, at `text_vaddr`.
 * NULL for both means no screen.
 */
void dbg_writer_init(void *fb_vaddr, void *text_vaddr);

/* They write on the screen and on the serial port */
void dbg_putc(char c);
void dbg_start_line(void);      /* ends the current line, if it's not empty */
ATTR_PRINTF_LIKE(1)
void dbg_printf(const char *fmt, ...);

/*
 * The first serial port, by polling. The writes wait for the port, but never
 * forever: with a port that doesn't work, they do nothing.
 */
void arch_dbg_serial_init(void);
void arch_dbg_serial_write(char c);

/*
 * ----------------------------- The small world -----------------------------
 *
 * After a panic, nothing of the kernel can be trusted: the stack, the page
 * tables, the tables of the CPU, the fault handlers. So, the report is made in
 * a small world that has its own ones, in each architecture's world.c. There,
 * the interrupts are always disabled, and what can be reached with a pointer
 * is the RAM in the linear mapping and the image of the kernel: for all the
 * rest, as the kernel stacks, there is dbg_read().
 *
 * world_enter() goes there, and world_leave() puts back what the CPU was using.
 * Both run with the interrupts disabled, on a stack that is in the image of the
 * kernel: they don't change it.
 */
void world_enter(void);
void world_leave(void);

/* The page directory that the CPU was using before, just for dbg_read() */
ulong world_get_kernel_pdir(void);

/*
 * Calls func(arg). If there is a fault in the middle, a double fault included,
 * it ends there, and what comes after the call goes on. It returns 0 if the
 * function has come to its end, and otherwise why it has not.
 *
 * That's how the report survives when a part of it cannot be made. A function
 * can call this too, for a part of its own.
 */
int world_guard(void (*func)(void *), void *arg);

#define GUARD_FAULT(num)                   (0x100 | (num))
#define GUARD_FAULT_NUM(reason)           ((reason) & 0xff)
#define GUARD_PANIC                                  0x200

/* The end of the report: it turns off a VM, and stops a real machine */
NORETURN void world_power_off(void);

/*
 * -------------------------------- The report --------------------------------
 */

/*
 * A walk of the frames of a kernel stack, from a function to its caller. It
 * goes on through the faults and the interrupts, with the function that was
 * interrupted. All that it reads, it reads with dbg_read(), from `pdir`.
 */
struct frame_walk {

    ulong pdir;
    ulong ip;               /* where the current function is */
    ulong fp;               /* its frame */
    ulong trap_regs;        /* for the next step: see arch_walk_next_frame() */

    /*
     * Is `ip` the instruction itself? Otherwise, it's the one after a call: if
     * the call doesn't return, that can be the beginning of another function.
     */
    bool exact_ip;

    /* If a fault or an interrupt has stopped the current function there */
    bool interrupted;
    regs_t regs;            /* its registers */

    const char *end_reason; /* why there is no next step, if it's not usual */
};

/* Goes to the next function: false means that there are no more */
bool arch_walk_next_frame(struct frame_walk *w);

/* The name of the function at w->ip, or "???", and the offset in it */
const char *frame_walk_get_func(const struct frame_walk *w, long *off);

struct panic_info {

    const char *fmt;        /* what panic() has been called with */
    const ulong *args;      /* and the words after that, good or not */

    /* Or, in place of the two above, the ASSERT that has failed */
    const struct assert_info *assertion;

    /* From who called panic(), or from the function that had a double fault */
    struct frame_walk walk;
    const regs_t *regs;
};

/* Writes the report, on the screen and on the serial port */
void panic_report(const struct panic_info *info);

/* Calls func(fmt, ...), with the words in `args` in place of the dots */
typedef void (*printf_like_func)(const char *fmt, ...);
void
arch_call_with_args(printf_like_func func, const char *fmt, const ulong *args);

const char *arch_get_fault_name(int fault_num);
void arch_report_fault_details(const regs_t *r);
void arch_report_regs(const regs_t *r);

/* For the tests: one more part, at the end of the report */
void panic_report_set_test_part(void (*func)(void *));
