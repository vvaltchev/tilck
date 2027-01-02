/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_debug.h>
#include <tilck/common/basic_defs.h>
#include <tilck/common/string_util.h>

#include <tilck/kernel/process.h>
#include <tilck/kernel/process_mm.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/user.h>
#include <tilck/kernel/elf_loader.h>
#include <tilck/kernel/syscalls.h>
#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/interrupts.h>

static const char *const default_env[] =
{
    "OSTYPE=linux-gnu",
    "TERM=linux",
    "LANG=C",
    "LC_ALL=C",
    "CONSOLE=/dev/console",
    "TILCK=1",
    "HOME=/",
    "PS1=\\[\\e[01;32m\\]\\u@\\h\\[\\e[00m\\]:$PWD# ",
    NULL,
};

struct execve_ctx {

    struct task *curr_user_task;
    const char *const *env;
    int reclvl;

    char hdr_stack[MAX_SCRIPT_REC + 1][ELF_RAW_HEADER_SIZE] ALIGNED_AT(8);
    const char *argv_stack[MAX_SCRIPT_REC][USERAPP_MAX_ARGS_COUNT];
};

static int
execve_get_path(const char *user_path, char **path_ref)
{
    int rc = 0;
    size_t written = 0;
    struct task *curr = get_curr_task();
    char *path = curr->misc_buf->path_buf;

    if (!(rc = duplicate_user_path(path, user_path, MAX_PATH, &written)))
        *path_ref = path;

    return rc;
}


static int
execve_get_args(const char *const *user_argv,
                const char *const *user_env,
                char *const **argv_ref,
                char *const **env_ref)
{
    int rc = 0;
    char *const *argv = NULL;
    char *const *env = NULL;
    struct task *curr = get_curr_task();

    char *dest = (char *)curr->args_copybuf;
    size_t written = 0;

    if (user_argv) {
        argv = (char *const *)(void *)(dest + written);
        rc = duplicate_user_argv(dest,
                                 user_argv,
                                 ARGS_COPYBUF_SIZE,
                                 &written);
        if (rc != 0)
            goto out;
    }

    if (user_env) {
        env = (char *const *)(void *)(dest + written);
        rc = duplicate_user_argv(dest,
                                 user_env,
                                 ARGS_COPYBUF_SIZE,
                                 &written);
        if (rc != 0)
            goto out;
    }

    *argv_ref = argv;
    *env_ref = env;

out:
    return rc;
}

static void
save_cmdline(struct process *pi, const char *const *argv)
{

    char *p = pi->debug_cmdline;
    char *const end = p + PROCESS_CMDLINE_BUF_SIZE;

    for (int i = 0; argv[i]; i++) {

        for (const char *s = argv[i]; *s && p < end; s++)
            *p++ = *s;

        if (p == end)
            break;

        *p++ = ' ';
    }

    if (p < end)
        *p = 0;
    else
        memcpy(p - 4, "...", 4);
}

static void
execve_final_steps(struct task *ti,
                   const char *const *argv,
                   regs_t *user_regs)
{
    struct process *pi = ti->pi;
    ASSERT(!is_preemption_enabled());

    finalize_usermode_task_setup(ti, user_regs);

    /* Final steps */
    ti->timer_ready = false;

    if (pi->debug_cmdline)
        save_cmdline(pi, argv);

    if (pi->vforked) {
        unblock_parent_of_vforked_child(pi);
        pi->vforked = false;
    }
}

/*
 * Replaces the path and the arguments of a script with the ones of its
 * interpreter, which get the path of the script and its arguments at the end.
 */
static inline int
execve_handle_script(struct execve_ctx *ctx,
                     const char **path_ref,
                     const char *const **argv_ref)
{
    int i;
    const char *const *argv = *argv_ref;
    const char **new_argv = ctx->argv_stack[ctx->reclvl];
    char *hdr = ctx->hdr_stack[ctx->reclvl];
    char *const hdr_end = hdr + ELF_RAW_HEADER_SIZE;
    const char **na = new_argv;

    hdr[ELF_RAW_HEADER_SIZE - 1] = 0;

    for (i = 0; argv[i]; i++) {
        if (i >= USERAPP_MAX_ARGS_COUNT - 2)
            return -E2BIG; /* too many args */
    }

    hdr += 2; /* skip the shebang sequence ("#!") */

    /* skip the spaces between #! and the beginning of the path */
    while (*hdr == ' ') hdr++;

    /* if nothing is left, that's a bad executable */
    if (!*hdr)
        return -ENOEXEC;

    for (char *l = NULL, *p = hdr; p < hdr_end && *p; p++) {

        if (*p == ' ' && !l) {
            *p++ = 0;
            l = p;
            *na++ = hdr;
        }

        if (*p == '\n') {

            *p = 0;
            *na++ = l ? l : hdr;

            for (i = 0; argv[i]; i++)
                na[i] = argv[i];

            na[i] = NULL;
            ctx->reclvl++;
            new_argv[l ? 2 : 1] = *path_ref;
            *path_ref = new_argv[0];
            *argv_ref = new_argv;
            return 0;
        }
    }

    /* We did not hit '\n': this cannot be accepted as a valid script */
    return -ENOEXEC;
}

static inline void
execve_do_task_switch(struct execve_ctx *ctx, struct task *ti)
{
    if (LIKELY(ctx->curr_user_task != NULL)) {

        ASSERT(ti == ctx->curr_user_task);

        /*
         * Handling the difference between the first execve() and all the
         * others. In case of a regular execve(), `curr_user_task` will always
         * be != NULL and we can switch again to its 'new image' with
         * switch_to_task().
         */

        if (KRN_TRACK_NESTED_INTERR)
            pop_nested_interrupt();

        switch_to_task(ti);

    } else {

        /*
         * In case of curr_user_task == NULL (meaning first_execve()), we just
         * have to return. Yes, that's weird for execve(), but it makes perfect
         * sense in our context because we'll calling it from a pretty regular
         * kernel thread (do_async_init): we CANNOT just switch to another task
         * without saving the current state etc. We just have to return 0.
         */
    }
}

/*
 * Loads the program at `*path_ref`. If that's a script, loads its interpreter
 * instead, which can be a script too, and updates the path and the arguments.
 */
static int
execve_load_elf(struct execve_ctx *ctx,
                const char **path_ref,
                const char *const **argv_ref,
                struct elf_program_info *pinfo)
{
    char *hdr;
    int rc;

    while (true) {

        hdr = ctx->hdr_stack[ctx->reclvl];
        bzero(hdr, ELF_RAW_HEADER_SIZE);
        rc = load_elf_program(*path_ref, hdr, pinfo);

        if (rc != -ENOEXEC || hdr[0] != '#' || hdr[1] != '!')
            return rc;

        if (ctx->reclvl == MAX_SCRIPT_REC)
            return -ELOOP;

        if ((rc = execve_handle_script(ctx, path_ref, argv_ref)))
            return rc;
    }
}

static void
handle_noexec(struct execve_ctx *ctx,
              struct elf_program_info *pinfo,
              const char *path)
{
    int term_sig = 0;

    if (pinfo->wrong_arch) {

        /*
         * [BE_NICE]
         *
         * Tilck has no problem to just return -ENOEXEC in this case, but
         * ASH's implementation in busybox does not behave as it should: it
         * tries to interpret ELF's content AS IF it were a shell script: that
         * causes weird failures, not affecting Tilck's kernel but still, it
         * makes harder to realize that the ELF had just the wrong arch (e.g.
         * compiled for x86_64 instead of i686).
         */

        printk("ERROR: Pid %d tried to execute wrong arch ELF: %s\n",
               get_curr_pid(), path);

        term_sig = SIGKILL;

    } else if (pinfo->dyn_exec) {

        /*
         * [BE_NICE]
         *
         * Since Tilck has no support for dynamic executables, in this case it
         * will ignore the INTERP segment and it will jump directly to ELF's
         * entry point, instead of jumping to dynamic linker's entry point.
         * Therefore, at the first access to a symbol not in the ELF file itself
         * we'll get a SIGSEGV.
         *
         * In order to avoid wasting people's time debugging why a given program
         * crashes on Tilck, but not on Linux, it's nice to fail early, and
         * display a meaningful message.
         */

        printk("ERROR: Pid %d tried to execute a dynamic executable: %s\n",
               get_curr_pid(), path);

        term_sig = SIGKILL;

    } else {

        /*
         * Not a special error case, just do nothing. The caller will return
         * the -ENOEXEC error to userspace.
         */
    }

    /*
     * For the first program there is no process yet, just the kernel thread
     * that calls first_execve(): it gets the error, and that's a panic.
     */
    if (term_sig && ctx->curr_user_task)
        terminate_process(0, term_sig);
}

static int
do_execve_int(struct execve_ctx *ctx, const char *path, const char *const *argv)
{
    struct elf_program_info pinfo = {0};
    struct task *ti = NULL;
    regs_t user_regs;
    int rc;

    ASSERT(is_preemption_enabled());

    if ((rc = execve_load_elf(ctx, &path, &argv, &pinfo))) {

        /* load failed */

        if (rc == -ENOEXEC)
            handle_noexec(ctx, &pinfo, path);

        return rc;
    }

    disable_preemption();
    {
        rc = setup_process(&pinfo,
                           ctx->curr_user_task,
                           argv,
                           ctx->env,
                           &ti,
                           &user_regs);
    }
    enable_preemption();

    if (UNLIKELY(rc)) {
        free_elf_program(&pinfo);  /* setup_process() failed */
        return rc;
    }

    /*
     * From now on, we cannot fail. The flag comes first: who waits for the end
     * of a close-on-exec pipe, to know that execve() is done, has to find it.
     */
    ti->pi->did_call_execve = true;

    if (pinfo.mi)
        destroy_address_space(pinfo.mi);   /* the one of the old program */

    close_cloexec_handles(ti->pi);

    disable_preemption();
    {
        /*
         * From sigpending(2):
         *    A child created via fork(2) initially has an empty pending signal
         *    set; the pending signal set is preserved across an execve(2).
         *
         * From sigsuspend(2):
         *    A child created via fork(2) inherits a copy of its parent's
         *    signal mask; the signal mask is preserved across execve(2).
         */
        reset_all_custom_signal_handlers(ti);

        /*
         * The way back to user mode is a task switch here, and the task cannot
         * stop there: it has to do that now. It has to look at the pending
         * signals too: the ones that had a handler until now can be ignored,
         * or stop it.
         */
        if (UNLIKELY(ti->stop_pending))
            stop_curr_task();

        take_ignored_and_stop_signals(ti);
        execve_final_steps(ti, argv, &user_regs);
        execve_do_task_switch(ctx, ti); /* this might NOT return */
    }
    enable_preemption();
    return rc;
}

static int
do_execve(struct task *curr_user_task,
          const char *path,
          const char *const *argv,
          const char *const *env)
{
    const char *const default_argv[] = { path, NULL };
    struct task *ti = get_curr_task();

    struct execve_ctx *ctx = (void *) ti->misc_buf->execve_ctx;
    STATIC_ASSERT(sizeof(*ctx) <= sizeof(ti->misc_buf->execve_ctx));

    ctx->curr_user_task = curr_user_task;
    ctx->env = env ? env : default_env;
    ctx->reclvl = 0;

    return do_execve_int(ctx, path, argv ? argv : default_argv);
}

int first_execve(const char *path, const char *const *argv)
{
    return do_execve(NULL, path, argv, NULL);
}

int sys_execve(const char *user_filename,
               const char *const *user_argv,
               const char *const *user_env)
{
    int rc;
    char *path;
    char *const *argv = NULL;
    char *const *env = NULL;

    struct task *curr = get_curr_task();

    ASSERT(curr != NULL);

    if ((rc = execve_get_path(user_filename, &path)))
        return rc;

    if ((rc = execve_get_args(user_argv, user_env, &argv, &env)))
        return rc;

    return do_execve(curr,
                     path,
                     (const char *const *)argv,
                     (const char *const *)env);
}
