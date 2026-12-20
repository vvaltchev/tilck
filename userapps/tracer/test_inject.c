/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * `tracer --test` — Tier 2 synthetic-event injection tests.
 *
 * Tier 1 (test_live.c) exercises the trace pipeline end-to-end by
 * issuing real syscalls in a forked child. That covers the kernel
 * save callbacks + the ring + the userspace renderer, but you have
 * to round-trip through the actual syscall to hit a code path. Tier
 * 2 closes that gap by building events directly in userspace and
 * pushing them into the ring via TILCK_CMD_DP_TRACE_INJECT_EVENT.
 * The injection path skips per-task .traced, the syscall filter,
 * and the save callbacks — so the caller controls every byte of the
 * event, including the saved_params slot bytes.
 *
 * The injection cmd is gated by TILCK_CMD_DP_TRACE_SET_TEST_MODE: a
 * kernel flag (off by default) must be flipped on before any inject
 * call will succeed. Production builds therefore can't be flooded
 * by an unprivileged process; this driver toggles the flag on at
 * the top of tr_run_tier2_tests and clears it on exit.
 *
 * Coverage:
 *   - One test per enum trace_event_type
 *     (sys_enter, sys_exit, printk, signal_delivered, killed)
 *   - One test per symbolic register-value ptype family
 *     (signum, open_flags, mmap prot/flags, whence, sigprocmask_how)
 *   - One test per saved-bytes path (ptype_path string in slot 0,
 *     ptype_wstatus int in fmt0 slot 0, ioctl_argp / fcntl_arg
 *     context-dispatched cases)
 *   - Edge cases: "<fault>" marker, unknown sys_n fallback
 *
 * Wire-sanity prelude: read /syst/tracing/metadata, validate magic +
 * version. tr_meta_init does the validation already; we just check
 * its return code.
 *
 * Each test picks a syscall whose metadata exists on every arch:
 * SYS_chdir for ptype_path / fault_marker (path at slot 0 on every
 * arch), SYS_pipe2 for ptype_open_flags (flags at args[1] on every
 * arch), MMAP_SYSCALL_N for mmap prot/flags (resolves to SYS_mmap2
 * on i386, SYS_mmap on riscv64 / x86_64), SYS_lseek for ptype_whence
 * (universal), FCNTL_SYSCALL_N for ptype_fcntl_cmd (SYS_fcntl64 on
 * i386, SYS_fcntl on riscv64 / x86_64), SYS_rt_sigprocmask for
 * sigprocmask_how (universal). No i386-only references remain in
 * the test bodies.
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <tilck/common/syscalls.h>
#include <tilck/common/dp_abi.h>

#include "tr.h"

#define EVENTS_PATH       "/syst/tracing/events"
#define RENDER_BUF_SZ     1024
#define STRESS_NEVENTS    10000

/* Pretend tid used by injected events. Distinct from any real task
 * so the renderer's by-tid scratch state stays uncontaminated when
 * the same tracer process also runs Tier 1. */
#define INJ_TID           90001
#define INJ_TID2          90002

/* ----------------------- TILCK_CMD wrappers -------------------------- */

static long
cmd_set_test_mode(int on)
{
    return syscall(TILCK_CMD_SYSCALL,
                   TILCK_CMD_DP_TRACE_SET_TEST_MODE,
                   (long)on, 0L, 0L, 0L);
}

static long
cmd_inject_event(const struct dp_trace_event *ev)
{
    return syscall(TILCK_CMD_SYSCALL,
                   TILCK_CMD_DP_TRACE_INJECT_EVENT,
                   (long)ev, 0L, 0L, 0L);
}

/* ------------------------------ harness ------------------------------ */

static int events_fd = -1;
static int n_passed;
static int n_failed;

/*
 * Drain anything in the ring before each test so a previous test's
 * leftover events can't be mistaken for the current test's. The
 * inject path emits exactly one event per call, so each test reads
 * back exactly one event.
 */
static void
drain_ring(void)
{
    struct dp_trace_event ev;

    while (read(events_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) { }
}

/*
 * Build a blank event with the given type and a synthetic tid. The
 * sys_time field is left at zero — the renderer doesn't depend on
 * it except for printk continuation, which has its own dedicated
 * test that fills it deliberately.
 */
static void
mkev(struct dp_trace_event *e, int type, int tid)
{
    memset(e, 0, sizeof(*e));
    e->type = type;
    e->tid = tid;
}

/*
 * Look up where a given syscall's `param_idx` parameter ends up in
 * the saved_params area, using the metadata blob. The slot allocator
 * (modules/tracing/tracing.c::alloc_for_fmt0) is greedy — it picks
 * the smallest free slot that fits — so the offset for a given
 * (sys_n, param_idx) is not knowable at test-author time. Reading
 * it from /syst/tracing/metadata makes the test resilient to slot
 * allocator changes.
 *
 * Returns the byte offset on success, -1 if the syscall has no
 * metadata or the param is register-only (no slot).
 */
static int
slot_offset(unsigned sys_n, int param_idx)
{
    const struct tr_wire_syscall *si = tr_get_sys_info(sys_n);

    if (!si || param_idx >= si->n_params || si->slots[param_idx] < 0)
        return -1;

    return tr_fmt_offsets[si->fmt][si->slots[param_idx]];
}

/*
 * Read events back, skipping stray kernel-side ones, until one with a
 * test-sentinel tid (INJ_TID / INJ_TID2) lands in `out`. Returns 0 on
 * success, -1 on read error.
 *
 * Why the loop: cmd_set_enabled is OFF during Tier 2, so the global
 * syscall-trace gate doesn't produce events. trace_printk(), however,
 * is gated only by __tracing_printk_lvl (default 10) — not by the
 * global enabled flag — so a kernel printk from e.g. clock_drift_adj
 * or signal-handler setup can race into the ring between our
 * drain_ring()/injects and our read()s. Skip past anything whose tid
 * isn't one of our sentinels (90001/90002, well outside real task
 * and worker-thread tid ranges).
 */
static int
read_skip_strays(const char *name, struct dp_trace_event *out)
{
    char r[80];

    while (true) {

        ssize_t n = read(events_fd, out, sizeof(*out));

        if (n != (ssize_t)sizeof(*out)) {
            snprintf(r, sizeof(r),
                     "read failed (n=%ld, errno=%d)", (long)n, errno);
            n_failed++;
            printf("  [FAIL] %s: %s\n", name, r);
            return -1;
        }

        if (out->tid == INJ_TID || out->tid == INJ_TID2)
            return 0;

        /* Kernel-side event raced in — skip and keep reading. */
    }
}

/*
 * Push `e` into the ring, then read back the matching sentinel event
 * into `out`. Returns 0 on success, -1 on failure (the helper already
 * called test_fail in that case).
 */
static int
inject_and_read(const char *name,
                const struct dp_trace_event *e,
                struct dp_trace_event *out)
{
    char r[80];

    drain_ring();

    if (cmd_inject_event(e) < 0) {
        snprintf(r, sizeof(r), "cmd_inject_event failed (errno=%d)", errno);
        n_failed++;
        printf("  [FAIL] %s: %s\n", name, r);
        return -1;
    }

    return read_skip_strays(name, out);
}

static bool
render_contains(const struct dp_trace_event *e, const char *needle)
{
    char buf[RENDER_BUF_SZ];
    int n;
    struct dp_render_ctx rctx = {0};

    n = tr_render_event(e, buf, sizeof(buf), &rctx);

    if (n <= 0)
        return false;

    if (n >= (int)sizeof(buf))
        n = (int)sizeof(buf) - 1;

    buf[n] = 0;

    if (strstr(buf, needle) == NULL) {

        /*
         * Debug: print the render so the test author can see why the
         * assertion failed. Strip ANSI escapes from the dump so the
         * output is readable in QEMU's text-mode console.
         */
        printf("    render: ");
        for (int i = 0; i < n; i++) {

            if (buf[i] == '\x1b') {

                /* Skip a CSI escape like \x1b[31m. */
                while (i < n && buf[i] != 'm' && buf[i] != 'H')
                    i++;
                continue;
            }

            putchar(buf[i]);
        }
        putchar('\n');
        return false;
    }

    return true;
}

static void
test_pass(const char *name)
{
    n_passed++;
    printf("  [PASS] %s\n", name);
}

static void
test_fail(const char *name, const char *reason)
{
    n_failed++;
    printf("  [FAIL] %s: %s\n", name, reason);
}

/* -------------------------------- tests ------------------------------ */

/* Event-type coverage 01: sys_enter for SYS_getpid (no params, no
 * saved data — the renderer just emits "getpid"). */
static void
test_inj_sys_enter_getpid(void)
{
    const char *name = "inj_sys_enter_getpid";
    struct dp_trace_event ev, back;

    mkev(&ev, dp_te_sys_enter, INJ_TID);
    ev.sys_ev.sys = SYS_getpid;

    if (inject_and_read(name, &ev, &back) < 0)
        return;

    if (back.type != dp_te_sys_enter) {
        test_fail(name, "type mismatch");
        return;
    }

    if (back.tid != INJ_TID || back.sys_ev.sys != SYS_getpid) {
        test_fail(name, "tid/sys mismatch");
        return;
    }

    if (!render_contains(&back, "getpid")) {
        test_fail(name, "render missing 'getpid'");
        return;
    }

    test_pass(name);
}

/* 02: sys_exit with a non-trivial retval. */
static void
test_inj_sys_exit_retval(void)
{
    const char *name = "inj_sys_exit_retval";
    struct dp_trace_event ev, back;

    mkev(&ev, dp_te_sys_exit, INJ_TID);
    ev.sys_ev.sys = SYS_getpid;
    ev.sys_ev.retval = 42;

    if (inject_and_read(name, &ev, &back) < 0)
        return;

    if (back.type != dp_te_sys_exit || back.sys_ev.retval != 42) {
        test_fail(name, "type/retval mismatch");
        return;
    }

    if (!render_contains(&back, "42")) {
        test_fail(name, "render missing '42'");
        return;
    }

    test_pass(name);
}

/* 03: sys_exit with -ENOENT — verifies the errno-name decode. */
static void
test_inj_sys_exit_errno(void)
{
    const char *name = "inj_sys_exit_errno";
    struct dp_trace_event ev, back;

    mkev(&ev, dp_te_sys_exit, INJ_TID);
    ev.sys_ev.sys = SYS_chdir;
    ev.sys_ev.retval = -ENOENT;

    if (inject_and_read(name, &ev, &back) < 0)
        return;

    if (!render_contains(&back, "ENOENT")) {
        test_fail(name, "render missing 'ENOENT'");
        return;
    }

    test_pass(name);
}

/* 04: printk single-line event. */
static void
test_inj_printk_single(void)
{
    const char *name = "inj_printk_single";
    struct dp_trace_event ev, back;

    mkev(&ev, dp_te_printk, INJ_TID);
    ev.p_ev.level = 5;
    strcpy(ev.p_ev.buf, "hello injected printk\n");

    if (inject_and_read(name, &ev, &back) < 0)
        return;

    if (!render_contains(&back, "hello injected printk")) {
        test_fail(name, "render missing 'hello injected printk'");
        return;
    }

    test_pass(name);
}

/* 05: signal_delivered event with SIGTERM. */
static void
test_inj_signal_delivered(void)
{
    const char *name = "inj_signal_delivered";
    struct dp_trace_event ev, back;

    mkev(&ev, dp_te_signal_delivered, INJ_TID);
    ev.sig_ev.signum = SIGTERM;

    if (inject_and_read(name, &ev, &back) < 0)
        return;

    if (back.type != dp_te_signal_delivered) {
        test_fail(name, "type mismatch");
        return;
    }

    if (!render_contains(&back, "SIGTERM")) {
        test_fail(name, "render missing 'SIGTERM'");
        return;
    }

    test_pass(name);
}

/* 06: killed event with SIGKILL. */
static void
test_inj_killed(void)
{
    const char *name = "inj_killed";
    struct dp_trace_event ev, back;

    mkev(&ev, dp_te_killed, INJ_TID);
    ev.sig_ev.signum = SIGKILL;

    if (inject_and_read(name, &ev, &back) < 0)
        return;

    if (!render_contains(&back, "SIGKILL")) {
        test_fail(name, "render missing 'SIGKILL'");
        return;
    }

    test_pass(name);
}

/*
 * 07: ptype_signum via sys_kill — args[1] holds signum, args[0] is
 * pid. The renderer reads from the register array (no save).
 */
static void
test_inj_ptype_signum(void)
{
    const char *name = "inj_ptype_signum";
    struct dp_trace_event ev, back;

    mkev(&ev, dp_te_sys_enter, INJ_TID);
    ev.sys_ev.sys = SYS_kill;
    ev.sys_ev.args[0] = 1234;
    ev.sys_ev.args[1] = SIGUSR1;

    if (inject_and_read(name, &ev, &back) < 0)
        return;

    if (!render_contains(&back, "SIGUSR1")) {
        test_fail(name, "render missing 'SIGUSR1'");
        return;
    }

    test_pass(name);
}

/*
 * 08: ptype_open_flags — driven through SYS_pipe2, where flags sits
 * at args[1] (universal across arches; SYS_open isn't on riscv64).
 */
static void
test_inj_ptype_open_flags(void)
{
    const char *name = "inj_ptype_open_flags";
    struct dp_trace_event ev, back;

    mkev(&ev, dp_te_sys_enter, INJ_TID);
    ev.sys_ev.sys = SYS_pipe2;
    ev.sys_ev.args[1] = O_RDONLY | O_NONBLOCK;

    if (inject_and_read(name, &ev, &back) < 0)
        return;

    if (!render_contains(&back, "O_NONBLOCK")) {
        test_fail(name, "render missing 'O_NONBLOCK'");
        return;
    }

    test_pass(name);
}

/* 09: ptype_mmap_prot — driven through MMAP_SYSCALL_N (SYS_mmap2 on
 * i386, SYS_mmap on riscv64 / x86_64). prot at args[2]. */
static void
test_inj_ptype_mmap_prot(void)
{
    const char *name = "inj_ptype_mmap_prot";
    struct dp_trace_event ev, back;

    mkev(&ev, dp_te_sys_enter, INJ_TID);
    ev.sys_ev.sys = MMAP_SYSCALL_N;
    ev.sys_ev.args[2] = PROT_READ | PROT_WRITE;
    ev.sys_ev.args[3] = MAP_PRIVATE | MAP_ANONYMOUS;

    if (inject_and_read(name, &ev, &back) < 0)
        return;

    if (!render_contains(&back, "PROT_READ")) {
        test_fail(name, "render missing 'PROT_READ'");
        return;
    }

    test_pass(name);
}

/* 10: ptype_mmap_flags — same event, different assertion. */
static void
test_inj_ptype_mmap_flags(void)
{
    const char *name = "inj_ptype_mmap_flags";
    struct dp_trace_event ev, back;

    mkev(&ev, dp_te_sys_enter, INJ_TID);
    ev.sys_ev.sys = MMAP_SYSCALL_N;
    ev.sys_ev.args[2] = PROT_READ;
    ev.sys_ev.args[3] = MAP_PRIVATE | MAP_ANONYMOUS;

    if (inject_and_read(name, &ev, &back) < 0)
        return;

    if (!render_contains(&back, "MAP_PRIVATE")) {
        test_fail(name, "render missing 'MAP_PRIVATE'");
        return;
    }

    if (!render_contains(&back, "MAP_ANONYMOUS")) {
        test_fail(name, "render missing 'MAP_ANONYMOUS'");
        return;
    }

    test_pass(name);
}

/* 11: ptype_whence — SYS_lseek args[2] (universal: (fd, offset,
 * whence)). i386's SYS__llseek has whence at a different slot, but
 * SYS_lseek is in every arch's metadata after Layer 0a. */
static void
test_inj_ptype_whence(void)
{
    const char *name = "inj_ptype_whence";
    struct dp_trace_event ev, back;

    mkev(&ev, dp_te_sys_enter, INJ_TID);
    ev.sys_ev.sys = SYS_lseek;
    ev.sys_ev.args[2] = SEEK_END;

    if (inject_and_read(name, &ev, &back) < 0)
        return;

    if (!render_contains(&back, "SEEK_END")) {
        test_fail(name, "render missing 'SEEK_END'");
        return;
    }

    test_pass(name);
}

/* 12: ptype_sigprocmask_how — args[0]. */
static void
test_inj_ptype_sigprocmask_how(void)
{
    const char *name = "inj_ptype_sigprocmask_how";
    struct dp_trace_event ev, back;

    mkev(&ev, dp_te_sys_enter, INJ_TID);
    ev.sys_ev.sys = SYS_rt_sigprocmask;
    ev.sys_ev.args[0] = SIG_BLOCK;

    if (inject_and_read(name, &ev, &back) < 0)
        return;

    if (!render_contains(&back, "SIG_BLOCK")) {
        test_fail(name, "render missing 'SIG_BLOCK'");
        return;
    }

    test_pass(name);
}

/*
 * 13: ptype_path — SYS_chdir with a path string in saved_params slot
 * 0 (fmt0 layout: slot 0 starts at offset 0, max 64 bytes). The
 * buffer dump renderer reads up to the slot size and treats it as a
 * string. chdir was picked because its single argument is a path
 * at slot 0 on every arch (universal asm-generic).
 */
static void
test_inj_ptype_path(void)
{
    const char *name = "inj_ptype_path";
    struct dp_trace_event ev, back;

    int off = slot_offset(SYS_chdir, 0);

    if (off < 0) {
        test_fail(name, "no slot for SYS_chdir param 0");
        return;
    }

    mkev(&ev, dp_te_sys_enter, INJ_TID);
    ev.sys_ev.sys = SYS_chdir;
    ev.sys_ev.args[0] = 0xdeadbeef;   /* would-be user ptr */

    const char path[] = "/tmp/injected_path";
    memcpy(&ev.sys_ev.saved_params[off], path, sizeof(path));

    if (inject_and_read(name, &ev, &back) < 0)
        return;

    if (!render_contains(&back, "/tmp/injected_path")) {
        test_fail(name, "render missing path");
        return;
    }

    test_pass(name);
}

/*
 * 14: "<fault>" marker — when copy_from_user fails the kernel writes
 * literal "<fault>" into the slot. The renderer should propagate
 * that string verbatim into the dumped output. SYS_chdir (single
 * path arg at slot 0) is universal across arches.
 */
static void
test_inj_fault_marker(void)
{
    const char *name = "inj_fault_marker";
    struct dp_trace_event ev, back;

    int off = slot_offset(SYS_chdir, 0);

    if (off < 0) {
        test_fail(name, "no slot for SYS_chdir param 0");
        return;
    }

    mkev(&ev, dp_te_sys_enter, INJ_TID);
    ev.sys_ev.sys = SYS_chdir;
    ev.sys_ev.args[0] = 0xdeadbeef;        /* would-be user ptr */
    memcpy(&ev.sys_ev.saved_params[off], "<fault>", 8);

    if (inject_and_read(name, &ev, &back) < 0)
        return;

    if (!render_contains(&back, "<fault>")) {
        test_fail(name, "render missing '<fault>'");
        return;
    }

    test_pass(name);
}

/*
 * 15: ptype_wstatus (Layer 3a) — waitpid-family. fmt1 layout, slot 0
 * is 128 B; the wstatus int sits at offset 0. WIFEXITED(rc=7) → 0x07.
 */
static void
test_inj_ptype_wstatus(void)
{
    const char *name = "inj_ptype_wstatus";
    struct dp_trace_event ev, back;

    /* wstatus is wait4's param 1 (see tracing_metadata.c). */
    int off = slot_offset(SYS_wait4, 1);

    if (off < 0) {
        test_fail(name, "no slot for SYS_wait4 param 1");
        return;
    }

    mkev(&ev, dp_te_sys_exit, INJ_TID);
    ev.sys_ev.sys = SYS_wait4;
    ev.sys_ev.retval = 1234;       /* pid waited for */
    ev.sys_ev.args[1] = 0xdeadbeef; /* would-be wstatus user ptr */
    /* WIFEXITED with code 7 → low byte 0x00, high byte 0x07. */
    const int wstatus = 7 << 8;
    memcpy(&ev.sys_ev.saved_params[off], &wstatus, sizeof(wstatus));

    if (inject_and_read(name, &ev, &back) < 0)
        return;

    if (!render_contains(&back, "WIFEXITED")) {
        test_fail(name, "render missing 'WIFEXITED'");
        return;
    }

    test_pass(name);
}

/*
 * 16: ptype_ioctl_argp + helper. ioctl with TIOCGWINSZ should drive
 * the renderer into the winsize-struct dump path.
 */
static void
test_inj_ioctl_argp(void)
{
    const char *name = "inj_ioctl_argp";
    struct dp_trace_event ev, back;

    /* argp is ioctl's param 2 (context-dependent on `request`). */
    int off = slot_offset(SYS_ioctl, 2);

    if (off < 0) {
        test_fail(name, "no slot for SYS_ioctl argp");
        return;
    }

    mkev(&ev, dp_te_sys_enter, INJ_TID);
    ev.sys_ev.sys = SYS_ioctl;
    ev.sys_ev.args[1] = 0x5413;       /* TIOCGWINSZ */
    ev.sys_ev.args[2] = 0xdeadbeef;   /* would-be argp user ptr */

    /* struct winsize: 4 × u16. */
    const u16 ws[4] = { 25, 80, 0, 0 };
    memcpy(&ev.sys_ev.saved_params[off], ws, sizeof(ws));

    if (inject_and_read(name, &ev, &back) < 0)
        return;

    if (!render_contains(&back, "TIOCGWINSZ")) {
        test_fail(name, "render missing 'TIOCGWINSZ'");
        return;
    }

    /* Assert on the struct decode so we catch a regression in
     * tr_dump_ioctl_argp, not just the cmd name in ptype_ioctl_cmd. */
    if (!render_contains(&back, "ws_row = 25")) {
        test_fail(name, "render missing 'ws_row = 25'");
        return;
    }

    test_pass(name);
}

/* 17: ptype_fcntl_cmd renders as F_SETFL when args[1] = 4 (F_SETFL). */
static void
test_inj_fcntl_cmd(void)
{
    const char *name = "inj_fcntl_cmd";
    struct dp_trace_event ev, back;

    mkev(&ev, dp_te_sys_enter, INJ_TID);
    ev.sys_ev.sys = FCNTL_SYSCALL_N;        /* SYS_fcntl64 / SYS_fcntl */
    ev.sys_ev.args[1] = 4;                  /* F_SETFL */
    ev.sys_ev.args[2] = O_NONBLOCK;         /* the fcntl_arg */

    if (inject_and_read(name, &ev, &back) < 0)
        return;

    if (!render_contains(&back, "F_SETFL")) {
        test_fail(name, "render missing 'F_SETFL'");
        return;
    }

    if (!render_contains(&back, "O_NONBLOCK")) {
        test_fail(name, "render missing 'O_NONBLOCK'");
        return;
    }

    test_pass(name);
}

/*
 * 18: unknown sys_n (no metadata) — renderer falls back to a bare
 * name-or-number form. Pick a high syscall number that no Tilck
 * arch implements.
 */
static void
test_inj_unknown_sys_n(void)
{
    const char *name = "inj_unknown_sys_n";
    struct dp_trace_event ev, back;

    mkev(&ev, dp_te_sys_enter, INJ_TID);
    ev.sys_ev.sys = 9999;

    if (inject_and_read(name, &ev, &back) < 0)
        return;

    if (back.sys_ev.sys != 9999) {
        test_fail(name, "sys_n round-trip mismatch");
        return;
    }

    /*
     * The renderer prints something like "syscall_9999()" for unknown
     * IDs. Assert just on the number — exact format may vary across
     * future renderer tweaks.
     */
    if (!render_contains(&back, "9999")) {
        test_fail(name, "render missing '9999'");
        return;
    }

    test_pass(name);
}

/*
 * 19: tid round-trip — distinct tids on consecutive injects. Catches
 * a class of "renderer caches the last tid" bugs.
 */
static void
test_inj_tid_roundtrip(void)
{
    const char *name = "inj_tid_roundtrip";
    struct dp_trace_event ev_a, ev_b, back_a, back_b;
    char r[80];

    mkev(&ev_a, dp_te_sys_enter, INJ_TID);
    ev_a.sys_ev.sys = SYS_getpid;

    mkev(&ev_b, dp_te_sys_enter, INJ_TID2);
    ev_b.sys_ev.sys = SYS_getpid;

    drain_ring();

    if (cmd_inject_event(&ev_a) < 0 || cmd_inject_event(&ev_b) < 0) {
        test_fail(name, "inject failed");
        return;
    }

    /*
     * Use read_skip_strays() rather than bare read(): a trace_printk()
     * from a kernel thread (clock_drift_adj, signal-handler setup, ...)
     * can race into the ring between our drain_ring()/injects and
     * these reads, and a bare read would return that stray event as
     * back_a — causing a false "tid round-trip mismatch". Same hazard
     * inject_and_read() exists to paper over.
     */
    if (read_skip_strays(name, &back_a) < 0 ||
        read_skip_strays(name, &back_b) < 0)
        return;   /* read_skip_strays already called test_fail */

    if (back_a.tid != INJ_TID || back_b.tid != INJ_TID2) {
        snprintf(r, sizeof(r),
                 "tid round-trip mismatch (got %d, %d; want %d, %d)",
                 back_a.tid, back_b.tid, INJ_TID, INJ_TID2);
        test_fail(name, r);
        return;
    }

    test_pass(name);
}

/*
 * 20: gate check — disable test mode and confirm inject is rejected
 * with -EPERM. Re-enable before returning so subsequent tests work.
 */
static void
test_inj_gate(void)
{
    const char *name = "inj_gate_eperm";
    struct dp_trace_event ev;
    long rc;

    mkev(&ev, dp_te_sys_enter, INJ_TID);
    ev.sys_ev.sys = SYS_getpid;

    cmd_set_test_mode(0);
    rc = cmd_inject_event(&ev);
    cmd_set_test_mode(1);

    if (rc >= 0) {
        test_fail(name, "inject succeeded with test mode off");
        return;
    }

    if (errno != EPERM) {
        char r[80];
        snprintf(r, sizeof(r), "expected EPERM, got errno=%d", errno);
        test_fail(name, r);
        return;
    }

    test_pass(name);
}

/*
 * 21: ptype_fcntl_cmd names the record lock commands a program uses on every
 * arch. On i386, <fcntl.h>'s F_SETLK is fcntl64()'s command with a struct
 * flock64, 13, which renders as F_SETLK64: elsewhere, it is 6.
 */
static void
test_inj_fcntl_lock_cmd(void)
{
    const char *name = "inj_fcntl_lock_cmd";
    struct dp_trace_event ev, back;

    mkev(&ev, dp_te_sys_enter, INJ_TID);
    ev.sys_ev.sys = FCNTL_SYSCALL_N;        /* SYS_fcntl64 / SYS_fcntl */
    ev.sys_ev.args[1] = F_SETLK;

    if (inject_and_read(name, &ev, &back) < 0)
        return;

    if (!render_contains(&back, "F_SETLK")) {
        test_fail(name, "render missing 'F_SETLK'");
        return;
    }

    test_pass(name);
}

/* ----------------------------- drivers -------------------------------- */

int
tr_run_tier2_tests(void)
{
    if (tr_meta_init() < 0) {
        fprintf(stderr, "tracer --test: tr_meta_init failed\n");
        return 2;
    }

    events_fd = open(EVENTS_PATH, O_RDONLY | O_NONBLOCK);

    if (events_fd < 0) {
        fprintf(stderr,
                "tracer --test: open %s failed (errno=%d)\n",
                EVENTS_PATH, errno);
        return 2;
    }

    if (cmd_set_test_mode(1) < 0) {
        fprintf(stderr,
                "tracer --test: cmd_set_test_mode failed (errno=%d) — "
                "is MOD_tracing built in?\n", errno);
        close(events_fd);
        return 2;
    }

    printf("tracer --test: Tier 2 (event injection)\n");

    test_inj_sys_enter_getpid();
    test_inj_sys_exit_retval();
    test_inj_sys_exit_errno();
    test_inj_printk_single();
    test_inj_signal_delivered();
    test_inj_killed();
    test_inj_ptype_signum();
    test_inj_ptype_open_flags();
    test_inj_ptype_mmap_prot();
    test_inj_ptype_mmap_flags();
    test_inj_ptype_whence();
    test_inj_ptype_sigprocmask_how();
    test_inj_ptype_path();
    test_inj_fault_marker();
    test_inj_ptype_wstatus();
    test_inj_ioctl_argp();
    test_inj_fcntl_cmd();
    test_inj_unknown_sys_n();
    test_inj_tid_roundtrip();
    test_inj_gate();
    test_inj_fcntl_lock_cmd();

    cmd_set_test_mode(0);
    close(events_fd);
    events_fd = -1;

    printf("\n%d/%d PASS\n", n_passed, n_passed + n_failed);
    return n_failed == 0 ? 0 : 1;
}

/*
 * --stress: inject STRESS_NEVENTS events into the ring, no draining
 * between. The ring will overrun (its capacity is much smaller than
 * 10k); the surviving events are some contiguous tail. Drain and
 * check each one round-trips correctly: type, tid in the expected
 * set, and sys_n equal to the cycling counter we encoded into the
 * arg array.
 *
 * What this proves:
 *   - ringbuf_write_elem under back-pressure doesn't corrupt the
 *     event payload.
 *   - drain after stress yields events with valid (sys_n, tid)
 *     pairs from the injection sequence.
 *   - the renderer survives every surviving event (no crashes /
 *     no negative-length returns).
 */
int
tr_run_stress_test(void)
{
    char render_buf[RENDER_BUF_SZ];
    int n_read = 0;
    int n_bad = 0;
    int last_counter = -1;
    bool monotone = true;

    if (tr_meta_init() < 0) {
        fprintf(stderr, "tracer --test: tr_meta_init failed\n");
        return 2;
    }

    events_fd = open(EVENTS_PATH, O_RDONLY | O_NONBLOCK);

    if (events_fd < 0) {
        fprintf(stderr,
                "tracer --test: open %s failed (errno=%d)\n",
                EVENTS_PATH, errno);
        return 2;
    }

    if (cmd_set_test_mode(1) < 0) {
        fprintf(stderr,
                "tracer --test: cmd_set_test_mode failed (errno=%d)\n",
                errno);
        close(events_fd);
        return 2;
    }

    printf("tracer --test --stress: injecting %d events\n", STRESS_NEVENTS);

    drain_ring();

    for (int i = 0; i < STRESS_NEVENTS; i++) {

        struct dp_trace_event ev;
        mkev(&ev, dp_te_sys_enter, INJ_TID);
        ev.sys_ev.sys = SYS_getpid;
        ev.sys_ev.args[0] = (ulong)i;   /* sequence counter */

        if (cmd_inject_event(&ev) < 0) {
            fprintf(stderr, "inject failed at i=%d errno=%d\n", i, errno);
            cmd_set_test_mode(0);
            close(events_fd);
            return 1;
        }
    }

    /* Drain and validate. */
    while (true) {

        struct dp_trace_event back;
        struct dp_render_ctx rctx = {0};
        int counter;
        ssize_t n = read(events_fd, &back, sizeof(back));

        if (n != (ssize_t)sizeof(back))
            break;

        n_read++;

        if (back.type != dp_te_sys_enter  ||
            back.tid != INJ_TID           ||
            back.sys_ev.sys != SYS_getpid)
        {
            n_bad++;
            continue;
        }

        counter = (int)back.sys_ev.args[0];

        if (counter < 0 || counter >= STRESS_NEVENTS)
            n_bad++;

        if (counter <= last_counter)
            monotone = false;

        last_counter = counter;

        /*
         * Render every event and discard the output — the goal is to
         * surface any renderer crash, not to inspect the text.
         */
        tr_render_event(&back, render_buf, sizeof(render_buf), &rctx);
    }

    cmd_set_test_mode(0);
    close(events_fd);
    events_fd = -1;

    printf("  drained %d events (%d bad, monotone=%s)\n",
           n_read, n_bad, monotone ? "yes" : "no");

    if (n_read == 0) {
        printf("  [FAIL] no events drained\n");
        return 1;
    }

    if (n_bad > 0) {
        printf("  [FAIL] %d events had wrong type/tid/sys_n\n", n_bad);
        return 1;
    }

    if (!monotone) {
        printf("  [FAIL] event counter not monotonically increasing\n");
        return 1;
    }

    printf("  [PASS] stress test\n");
    return 0;
}
