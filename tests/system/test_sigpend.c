/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <poll.h>
#include <sys/select.h>
#include <sys/types.h>
#include <sys/wait.h>

#include "devshell.h"
#include "test_common.h"

/*
 * What a pending signal does, when the process unblocks it: that depends on the
 * action that the signal has then, not on the one it had when it was sent. The
 * expected values are the ones of Linux, where these tests pass too.
 *
 * In each test, the target is a child in a process group of its own. The parent
 * is in the same session, so the group is not orphaned: on Linux, the processes
 * of an orphaned group are not stopped by SIGTSTP, SIGTTIN and SIGTTOU.
 */

/* How the state of a child changes, or its exit code: see sp_wait() */
#define SP_NOTHING                  1000
#define SP_STOPPED(sig)     (2000 + (sig))
#define SP_KILLED(sig)      (3000 + (sig))

/* The child tells the parent that it's ready, the parent tells it to go on */
static int sp_ready_pipe[2];
static int sp_go_pipe[2];

static volatile int sp_count;

static void sp_count_handler(int sig)
{
    sp_count++;
}

static void sp_pipe_write(int *pipefd)
{
    const char c = 0;
    int rc;

    rc = write(pipefd[1], &c, 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
}

static void sp_pipe_read(int *pipefd)
{
    int rc;
    char c;

    do {
        rc = read(pipefd[0], &c, 1);
    } while (rc < 0 && errno == EINTR);

    DEVSHELL_CMD_ASSERT(rc == 1);
}

/* For the child: let the parent send some signals */
static void sp_let_parent_act(void)
{
    sp_pipe_write(sp_ready_pipe);
    sp_pipe_read(sp_go_pipe);
}

static bool sp_is_pending(int sig)
{
    sigset_t set;
    int rc;

    sigemptyset(&set);
    rc = sigpending(&set);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return sigismember(&set, sig);
}

static void sp_create_pipes(void)
{
    int rc;

    if (sp_ready_pipe[1])
        return;

    rc = pipe(sp_ready_pipe);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = pipe(sp_go_pipe);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

/* Creates the target and waits until it's ready */
static int sp_start(void (*func)(void))
{
    int pid;

    sp_create_pipes();
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        setpgid(0, 0);
        func();
        exit(0);
    }

    setpgid(pid, pid);
    sp_pipe_read(sp_ready_pipe);
    return pid;
}

/* Waits for a change of the child, up to `ms` milliseconds */
static int sp_wait(int pid, int ms)
{
    int rc, wstatus;

    for (int t = 0; ; t += 5) {

        rc = waitpid(pid, &wstatus, WUNTRACED | WNOHANG);
        DEVSHELL_CMD_ASSERT(rc == 0 || rc == pid);

        if (rc == pid) {

            if (WIFSTOPPED(wstatus))
                return SP_STOPPED(WSTOPSIG(wstatus));

            if (WIFSIGNALED(wstatus))
                return SP_KILLED(WTERMSIG(wstatus));

            return WEXITSTATUS(wstatus);
        }

        if (t >= ms)
            return SP_NOTHING;

        usleep(5 * 1000);
    }
}

/* Checks what the child does: if it's nothing, that takes some time */
static void sp_expect(const char *what, int pid, int expected)
{
    const int res = sp_wait(pid, expected == SP_NOTHING ? 100 : 2000);

    printf("    %s: %d, expected: %d\n", what, res, expected);

    if (res != expected) {
        kill(pid, SIGCONT);
        kill(pid, SIGKILL);
        DEVSHELL_CMD_ASSERT(res == expected);
    }
}

/*
 * The signal `sig` is sent while it's blocked and has the action `first`. Then
 * the child sets the action `second` and unblocks it.
 */
struct sigpend_act_case {

    int sig;
    void (*first)(int);
    void (*second)(int);

    bool pending;             /* still pending after the second action */
    int handled;              /* times that the handler has run at the end */
    int result;               /* 0, if the child just goes on and exits */
};

static const struct sigpend_act_case sigpend_act_cases[] = {

    /* The default action all the time */
    { SIGTSTP, SIG_DFL, SIG_DFL, true, 0, SP_STOPPED(SIGTSTP) },
    { SIGTTIN, SIG_DFL, SIG_DFL, true, 0, SP_STOPPED(SIGTTIN) },
    { SIGTTOU, SIG_DFL, SIG_DFL, true, 0, SP_STOPPED(SIGTTOU) },
    { SIGTERM, SIG_DFL, SIG_DFL, true, 0, SP_KILLED(SIGTERM)  },
    { SIGWINCH, SIG_DFL, SIG_DFL, true, 0, 0 },

    /* A handler set, or removed, while the signal is pending */
    { SIGTSTP, SIG_DFL, &sp_count_handler, true, 1, 0 },
    { SIGUSR1, SIG_DFL, &sp_count_handler, true, 1, 0 },
    { SIGTSTP, &sp_count_handler, SIG_DFL, true, 0, SP_STOPPED(SIGTSTP) },
    { SIGUSR1, &sp_count_handler, SIG_DFL, true, 0, SP_KILLED(SIGUSR1)  },

    /* Ignored when it's sent: it's pending anyway, because it's blocked */
    { SIGTSTP, SIG_IGN, SIG_DFL, true, 0, SP_STOPPED(SIGTSTP) },
    { SIGUSR1, SIG_IGN, SIG_DFL, true, 0, SP_KILLED(SIGUSR1)  },
    { SIGUSR1, SIG_IGN, &sp_count_handler, true, 1, 0 },
    { SIGCHLD, SIG_DFL, &sp_count_handler, true, 1, 0 },

    /* Ignored after that: it's not pending any more */
    { SIGTSTP, SIG_DFL, SIG_IGN, false, 0, 0 },
    { SIGUSR1, &sp_count_handler, SIG_IGN, false, 0, 0 },
    { SIGCHLD, &sp_count_handler, SIG_DFL, false, 0, 0 },
    { SIGURG, &sp_count_handler, SIG_DFL, false, 0, 0 },
    { SIGWINCH, &sp_count_handler, SIG_DFL, false, 0, 0 },
    { SIGCONT, &sp_count_handler, SIG_DFL, false, 0, 0 },
};

static const struct sigpend_act_case *sigpend_act_curr;

static void sigpend_act_child(void)
{
    const struct sigpend_act_case *const c = sigpend_act_curr;

    sigh_install(c->sig, c->first);
    sigh_set_mask(SIG_BIT(c->sig));
    sp_let_parent_act();

    DEVSHELL_CMD_ASSERT(sp_is_pending(c->sig));
    DEVSHELL_CMD_ASSERT(sp_count == 0);

    if (c->second != c->first)
        sigh_install(c->sig, c->second);

    DEVSHELL_CMD_ASSERT(sp_is_pending(c->sig) == c->pending);
    DEVSHELL_CMD_ASSERT(sp_count == 0);

    sigh_set_mask(0);
    DEVSHELL_CMD_ASSERT(!sp_is_pending(c->sig));
    DEVSHELL_CMD_ASSERT(sp_count == c->handled);
}

static const char *sp_action_name(void (*action)(int))
{
    if (action == SIG_DFL)
        return "default";

    return action == SIG_IGN ? "ignored" : "handled";
}

/* Test that the action of a signal is the one it has when it's unblocked */
int cmd_sigpend_act(int argc, char **argv)
{
    int pid;

    for (int i = 0; i < ARRAY_SIZE(sigpend_act_cases); i++) {

        const struct sigpend_act_case *const c = &sigpend_act_cases[i];

        printf("Signal %d, sent: %s, unblocked: %s\n",
               c->sig, sp_action_name(c->first), sp_action_name(c->second));

        sigpend_act_curr = c;
        pid = sp_start(&sigpend_act_child);
        kill(pid, c->sig);

        if (c->sig != SIGCONT)
            sp_expect("sent", pid, SP_NOTHING);

        sp_pipe_write(sp_go_pipe);
        sp_expect("unblocked", pid, c->result);

        if (c->result >= SP_STOPPED(0) && c->result < SP_KILLED(0)) {
            kill(pid, SIGCONT);
            sp_expect("after SIGCONT", pid, 0);
        }
    }

    return 0;
}

static void sigpend_exec_run_devshell(void)
{
    char *argv[] = { "devshell", "-c", "sigpend_exec", "child", NULL };

    execve(get_devshell_path(), argv, shell_env);
    exit(1);
}

static void sigpend_exec_child(void)
{
    const unsigned mask =
        SIG_BIT(SIGTSTP) | SIG_BIT(SIGUSR1) | SIG_BIT(SIGURG);

    bool pending;
    int pid;

    sigh_install(SIGTSTP, &sp_count_handler);
    sigh_install(SIGUSR1, &sp_count_handler);
    sigh_install(SIGURG,  &sp_count_handler);
    sigh_set_mask(mask);
    sp_let_parent_act();
    DEVSHELL_CMD_ASSERT(sp_is_pending(SIGTSTP));
    DEVSHELL_CMD_ASSERT(sp_is_pending(SIGURG));

    /* A child has the same mask, but no pending signals */
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        pending = sp_is_pending(SIGTSTP) || sp_is_pending(SIGURG);
        exit(pending || sigh_get_mask() != mask);
    }

    DEVSHELL_CMD_ASSERT(sp_wait(pid, 2000) == 0);
    sigpend_exec_run_devshell();
}

static void sigpend_exec_child2(void)
{
    sigh_install(SIGURG, &sp_count_handler);
    sp_pipe_write(sp_ready_pipe);
    sigpend_exec_run_devshell();
}

/*
 * Test that the pending signals survive execve(), but not their handlers. The
 * devshell unblocks all the signals when it starts: it takes them there.
 */
int cmd_sigpend_exec(int argc, char **argv)
{
    int pid, res;

    if (argc > 0 && !strcmp(argv[0], "child"))
        return 0;

    printf("SIGURG and SIGTSTP\n");
    pid = sp_start(&sigpend_exec_child);
    kill(pid, SIGTSTP);
    kill(pid, SIGURG);
    sp_expect("sent", pid, SP_NOTHING);
    sp_pipe_write(sp_go_pipe);
    sp_expect("after execve()", pid, SP_STOPPED(SIGTSTP));
    kill(pid, SIGCONT);
    sp_expect("after SIGCONT", pid, 0);

    printf("SIGURG, SIGTSTP and SIGUSR1\n");
    pid = sp_start(&sigpend_exec_child);
    kill(pid, SIGTSTP);
    kill(pid, SIGURG);
    kill(pid, SIGUSR1);
    sp_expect("sent", pid, SP_NOTHING);
    sp_pipe_write(sp_go_pipe);
    sp_expect("after execve()", pid, SP_KILLED(SIGUSR1));

    printf("SIGURG all the time, during execve(), not blocked\n");

    for (int i = 0; i < 20; i++) {

        pid = sp_start(&sigpend_exec_child2);

        do {
            kill(pid, SIGURG);
        } while ((res = sp_wait(pid, 0)) == SP_NOTHING);

        DEVSHELL_CMD_ASSERT(res == 0);
    }

    return 0;
}

static unsigned sigpend_wait_mask;     /* the mask of the process */
static unsigned sigpend_wait_susp;     /* the mask of sigsuspend() */
static bool sigpend_wait_pause;        /* pause(), instead of sigsuspend() */

static void sigpend_wait_child(void)
{
    sigset_t set;
    int rc;

    sigh_install(SIGUSR1, &sp_count_handler);
    sigemptyset(&set);

    for (int i = 1; i < 32; i++) {
        if (sigpend_wait_susp & SIG_BIT(i))
            sigaddset(&set, i);
    }

    sigh_set_mask(sigpend_wait_mask);
    sp_let_parent_act();

    rc = sigpend_wait_pause ? pause() : sigsuspend(&set);
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EINTR);
    DEVSHELL_CMD_ASSERT(sp_count == 1);
    sigh_check_mask("After the wait", sigpend_wait_mask);

    /* Leave with a code that tells if SIGTSTP is still pending */
    exit(sp_is_pending(SIGTSTP) ? 42 : 0);
}

static int sigpend_wait_start(unsigned mask, unsigned susp_mask, bool pause)
{
    sigpend_wait_mask = mask;
    sigpend_wait_susp = susp_mask;
    sigpend_wait_pause = pause;
    return sp_start(&sigpend_wait_child);
}

static void sigpend_wait_stop_and_go(int pid)
{
    sp_expect("stopped", pid, SP_STOPPED(SIGTSTP));
    kill(pid, SIGCONT);
    sp_expect("after SIGCONT, it waits", pid, SP_NOTHING);
}

/*
 * Test the signals that come to a process in pause() and sigsuspend(). A stop
 * and SIGCONT don't end the wait, and nor does a signal that is ignored.
 */
int cmd_sigpend_wait(int argc, char **argv)
{
    const unsigned both = SIG_BIT(SIGTSTP) | SIG_BIT(SIGUSR1);
    int pid;

    printf("SIGTSTP pending, unblocked by sigsuspend()\n");
    pid = sigpend_wait_start(both, 0, false);
    kill(pid, SIGTSTP);
    sp_expect("blocked", pid, SP_NOTHING);
    sp_pipe_write(sp_go_pipe);
    sigpend_wait_stop_and_go(pid);
    kill(pid, SIGUSR1);
    sp_expect("SIGUSR1", pid, 0);

    printf("SIGCHLD, SIGURG and SIGWINCH, ignored by default\n");
    pid = sigpend_wait_start(both | SIG_BIT(SIGCHLD) | SIG_BIT(SIGURG),0,false);
    kill(pid, SIGCHLD);
    kill(pid, SIGURG);
    sp_pipe_write(sp_go_pipe);
    sp_expect("it waits", pid, SP_NOTHING);
    kill(pid, SIGURG);
    kill(pid, SIGWINCH);
    sp_expect("sent while it waits", pid, SP_NOTHING);
    kill(pid, SIGUSR1);
    sp_expect("SIGUSR1", pid, 0);

    printf("SIGTSTP during sigsuspend(), not blocked\n");
    pid = sigpend_wait_start(both, 0, false);
    sp_pipe_write(sp_go_pipe);
    usleep(50 * 1000);
    kill(pid, SIGTSTP);
    sigpend_wait_stop_and_go(pid);
    kill(pid, SIGTSTP);
    sp_expect("stopped again", pid, SP_STOPPED(SIGTSTP));
    kill(pid, SIGUSR1);
    sp_expect("SIGUSR1, while stopped", pid, SP_NOTHING);
    kill(pid, SIGCONT);
    sp_expect("SIGCONT", pid, 0);

    printf("SIGTSTP during sigsuspend(), blocked by its mask\n");
    pid = sigpend_wait_start(both, SIG_BIT(SIGTSTP), false);
    sp_pipe_write(sp_go_pipe);
    usleep(50 * 1000);
    kill(pid, SIGTSTP);
    sp_expect("blocked", pid, SP_NOTHING);
    kill(pid, SIGUSR1);
    sp_expect("SIGUSR1", pid, 42);

    printf("SIGTSTP during pause()\n");
    pid = sigpend_wait_start(0, 0, true);
    sp_pipe_write(sp_go_pipe);
    usleep(50 * 1000);
    kill(pid, SIGTSTP);
    sigpend_wait_stop_and_go(pid);
    kill(pid, SIGTSTP);
    sigpend_wait_stop_and_go(pid);
    kill(pid, SIGUSR1);
    sp_expect("SIGUSR1", pid, 0);
    return 0;
}

static void sigpend_cont_child(void)
{
    sigset_t set;
    int rc;

    sigh_install(SIGCONT, &sp_count_handler);
    sigh_set_mask(SIG_BIT(SIGTSTP));
    sp_let_parent_act();

    sigemptyset(&set);
    rc = sigsuspend(&set);
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EINTR);
    DEVSHELL_CMD_ASSERT(sp_count == 1);
    sigh_check_mask("After sigsuspend()", SIG_BIT(SIGTSTP));
}

/* Test that SIGCONT, with a handler, ends the wait after a stop */
int cmd_sigpend_cont(int argc, char **argv)
{
    int pid;

    pid = sp_start(&sigpend_cont_child);
    kill(pid, SIGTSTP);
    sp_expect("blocked", pid, SP_NOTHING);
    sp_pipe_write(sp_go_pipe);
    sp_expect("unblocked by sigsuspend()", pid, SP_STOPPED(SIGTSTP));
    kill(pid, SIGCONT);
    sp_expect("after SIGCONT", pid, 0);
    return 0;
}

static int sigpend_ord_sig;

static void sigpend_ord_handler(int sig)
{
    sp_count++;
    sp_pipe_write(sp_ready_pipe);
}

static void sigpend_ord_child(void)
{
    if (sigpend_ord_sig == SIGUSR1)
        sigh_install(SIGUSR1, &sigpend_ord_handler);

    sigh_set_mask(SIG_BIT(SIGTSTP) | SIG_BIT(sigpend_ord_sig));
    sp_let_parent_act();
    sigh_set_mask(0);
}

/* Test that the signals unblocked together are taken from the lowest number */
int cmd_sigpend_ord(int argc, char **argv)
{
    static const struct {

        int sig;                    /* sent together with SIGTSTP, 20 */
        int result;                 /* the first thing that happens */
        int after_cont;

    } cases[] = {

        { SIGTERM, SP_KILLED(SIGTERM),  -1                  },     /* 15 */
        { SIGPROF, SP_STOPPED(SIGTSTP), SP_KILLED(SIGPROF)  },     /* 27 */
        { SIGUSR1, SP_STOPPED(SIGTSTP), 0                   },     /* 10 */
    };

    int pid;

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {

        printf("SIGTSTP and signal %d\n", cases[i].sig);
        sigpend_ord_sig = cases[i].sig;

        pid = sp_start(&sigpend_ord_child);
        kill(pid, SIGTSTP);
        kill(pid, cases[i].sig);
        sp_expect("blocked", pid, SP_NOTHING);

        sp_pipe_write(sp_go_pipe);
        sp_expect("unblocked", pid, cases[i].result);

        /* The handler has a full sa_mask: it runs before the stop */
        if (cases[i].sig == SIGUSR1)
            sp_pipe_read(sp_ready_pipe);

        if (cases[i].after_cont >= 0) {
            kill(pid, SIGCONT);
            sp_expect("after SIGCONT", pid, cases[i].after_cont);
        }
    }

    return 0;
}

static void sigstop_hand_handler(int sig)
{
    sp_let_parent_act();
    sp_count++;
}

/* SIGTSTP comes during the handler of SIGUSR1, that blocks all the signals */
static void sigstop_hand_child(void)
{
    sigh_install(SIGUSR1, &sigstop_hand_handler);
    kill(getpid(), SIGUSR1);
    exit(sp_count == 1 ? 0 : 1);
}

/* As an editor does: put the terminal in order, stop, and take it again */
static void sigstop_hand_vi_handler(int sig)
{
    sigset_t set;

    sp_count++;
    signal(SIGTSTP, SIG_DFL);
    kill(getpid(), SIGTSTP);
    DEVSHELL_CMD_ASSERT(sp_is_pending(SIGTSTP));

    sigemptyset(&set);
    sigaddset(&set, SIGTSTP);
    sigprocmask(SIG_UNBLOCK, &set, NULL);     /* it stops here */

    DEVSHELL_CMD_ASSERT(!sp_is_pending(SIGTSTP));
    sigh_install(SIGTSTP, &sigstop_hand_vi_handler);
    sp_count++;
}

static void sigstop_hand_vi_child(void)
{
    sigh_install(SIGTSTP, &sigstop_hand_vi_handler);
    sp_let_parent_act();
    DEVSHELL_CMD_ASSERT(sp_count == 2);
}

/* Test the stop of a process that is running a signal handler */
int cmd_sigstop_hand(int argc, char **argv)
{
    int pid;

    printf("SIGTSTP while a handler runs\n");
    pid = sp_start(&sigstop_hand_child);
    kill(pid, SIGTSTP);
    sp_expect("in the handler", pid, SP_NOTHING);
    sp_pipe_write(sp_go_pipe);
    sp_expect("after the handler", pid, SP_STOPPED(SIGTSTP));
    kill(pid, SIGCONT);
    sp_expect("after SIGCONT", pid, 0);

    printf("A handler of SIGTSTP that stops the process\n");
    pid = sp_start(&sigstop_hand_vi_child);
    kill(pid, SIGTSTP);
    sp_expect("stopped by the handler", pid, SP_STOPPED(SIGTSTP));
    kill(pid, SIGCONT);
    sp_pipe_write(sp_go_pipe);
    sp_expect("after SIGCONT", pid, 0);
    return 0;
}

static int sigstop_self_way;

static void sigstop_self_child(void)
{
    int rc;

    sp_pipe_write(sp_ready_pipe);

    switch (sigstop_self_way) {

        case 0:
            rc = kill(getpid(), SIGTSTP);
            break;

        case 1:
            rc = kill(0, SIGTSTP);
            break;

        default:
            rc = raise(SIGTSTP); /* it blocks the signals for a while */
            break;
    }

    exit(rc);
}

/* Test that a process can stop itself with SIGTSTP */
int cmd_sigstop_self(int argc, char **argv)
{
    static const char *const ways[] = { "kill(pid)", "kill(0)", "raise()" };
    int pid;

    for (int i = 0; i < ARRAY_SIZE(ways); i++) {

        sigstop_self_way = i;
        pid = sp_start(&sigstop_self_child);
        sp_expect(ways[i], pid, SP_STOPPED(SIGTSTP));
        kill(pid, SIGCONT);
        sp_expect("after SIGCONT", pid, 0);
    }

    return 0;
}

static int sigkill_stop_pipe[2];

static void sigkill_stop_in_user_mode(void)
{
    while (true) { }
}

static void sigkill_stop_in_syscalls(void)
{
    while (true)
        getppid();
}

static void sigkill_stop_in_pause(void)
{
    pause();
}

static void sigkill_stop_in_sigsuspend(void)
{
    sigset_t set;
    sigemptyset(&set);
    sigsuspend(&set);
}

static void sigkill_stop_in_nanosleep(void)
{
    const struct timespec ts = { .tv_sec = 100 };
    nanosleep(&ts, NULL);
}

static void sigkill_stop_in_read(void)
{
    char c;
    read(sigkill_stop_pipe[0], &c, 1);
}

static void sigkill_stop_in_write(void)
{
    static char buf[256 * 1024];                    /* more than any pipe */
    write(sigkill_stop_pipe[1], buf, sizeof(buf));
}

static void sigkill_stop_in_poll(void)
{
    struct pollfd p = { .fd = sigkill_stop_pipe[0], .events = POLLIN };
    poll(&p, 1, -1);
}

static void sigkill_stop_in_select(void)
{
    struct timeval tv = { .tv_sec = 100 };
    select(0, NULL, NULL, NULL, &tv);
}

static const struct {

    const char *name;
    void (*func)(void);

} sigkill_stop_cases[] = {

    { "in user mode",                &sigkill_stop_in_user_mode  },
    { "in a loop of system calls",   &sigkill_stop_in_syscalls   },
    { "in pause()",                  &sigkill_stop_in_pause      },
    { "in sigsuspend()",             &sigkill_stop_in_sigsuspend },
    { "in nanosleep()",              &sigkill_stop_in_nanosleep  },
    { "in read() of a pipe",         &sigkill_stop_in_read       },
    { "in write() to a full pipe",   &sigkill_stop_in_write      },
    { "in poll()",                   &sigkill_stop_in_poll       },
    { "in select()",                 &sigkill_stop_in_select     },
};

static int sigkill_stop_curr;

static void sigkill_stop_child(void)
{
    const int rc = pipe(sigkill_stop_pipe);
    DEVSHELL_CMD_ASSERT(rc == 0);

    sp_pipe_write(sp_ready_pipe);
    sigkill_stop_cases[sigkill_stop_curr].func();
}

/* Test that nothing stops a process after SIGKILL */
int cmd_sigkill_stop(int argc, char **argv)
{
    static const int stop_signals[] = { SIGSTOP, SIGTSTP, SIGTTIN };
    int pid;

    for (int i = 0; i < ARRAY_SIZE(sigkill_stop_cases); i++) {

        sigkill_stop_curr = i;

        for (int j = 0; j < ARRAY_SIZE(stop_signals); j++) {

            pid = sp_start(&sigkill_stop_child);
            usleep(20 * 1000);

            /* Without a stop in the middle, the first time only */
            if (j > 0) {
                kill(pid, SIGSTOP);
                sp_expect("stopped", pid, SP_STOPPED(SIGSTOP));
            }

            kill(pid, SIGKILL);
            kill(pid, stop_signals[j]);
            sp_expect(sigkill_stop_cases[i].name, pid, SP_KILLED(SIGKILL));
        }
    }

    return 0;
}

#define TTY_STOPS    (SIG_BIT(SIGTSTP) | SIG_BIT(SIGTTIN) | SIG_BIT(SIGTTOU))

struct sigcont_canc_case {

    const char *name;
    unsigned blocked;
    unsigned ignored;
    unsigned handled;

    int sent[4];              /* the signals sent by the parent, in order */
    unsigned pending;         /* the pending ones, after that */
    int handler_runs;         /* how many times, when all is unblocked */
    int result;               /* what happens then: 0, if the child exits */
};

static const struct sigcont_canc_case sigcont_canc_cases[] = {

    {
        .name = "SIGCONT, default",
        .blocked = TTY_STOPS,
        .sent = { SIGTSTP, SIGTTIN, SIGTTOU, SIGCONT },
    },
    {
        .name = "SIGCONT, ignored",
        .blocked = TTY_STOPS,
        .ignored = SIG_BIT(SIGCONT),
        .sent = { SIGTSTP, SIGTTIN, SIGTTOU, SIGCONT },
    },
    {
        .name = "SIGCONT, handled",
        .blocked = TTY_STOPS,
        .handled = SIG_BIT(SIGCONT),
        .sent = { SIGTSTP, SIGTTIN, SIGTTOU, SIGCONT },
        .handler_runs = 1,
    },
    {
        .name = "SIGCONT, blocked and handled",
        .blocked = TTY_STOPS | SIG_BIT(SIGCONT),
        .handled = SIG_BIT(SIGCONT),
        .sent = { SIGTSTP, SIGTTIN, SIGTTOU, SIGCONT },
        .pending = SIG_BIT(SIGCONT),
        .handler_runs = 1,
    },
    {
        .name = "SIGCONT, after stop signals with a handler",
        .blocked = TTY_STOPS,
        .handled = TTY_STOPS,
        .sent = { SIGTSTP, SIGTTIN, SIGTTOU, SIGCONT },
    },
    {
        .name = "SIGTSTP, blocked, after SIGCONT",
        .blocked = SIG_BIT(SIGCONT) | SIG_BIT(SIGTSTP),
        .handled = SIG_BIT(SIGCONT),
        .sent = { SIGCONT, SIGTSTP },
        .pending = SIG_BIT(SIGTSTP),
        .handler_runs = 1,    /* for the SIGCONT that comes after the stop */
        .result = SP_STOPPED(SIGTSTP),
    },
    {
        .name = "SIGTSTP, ignored, after SIGCONT",
        .blocked = SIG_BIT(SIGCONT),
        .ignored = SIG_BIT(SIGTSTP),
        .handled = SIG_BIT(SIGCONT),
        .sent = { SIGCONT, SIGTSTP },
    },
    {
        .name = "SIGTTIN, ignored, after SIGCONT",
        .blocked = SIG_BIT(SIGCONT),
        .ignored = SIG_BIT(SIGTTIN),
        .handled = SIG_BIT(SIGCONT),
        .sent = { SIGCONT, SIGTTIN },
    },
    {
        .name = "SIGTTOU, handled, after SIGCONT",
        .blocked = SIG_BIT(SIGCONT),
        .handled = SIG_BIT(SIGCONT) | SIG_BIT(SIGTTOU),
        .sent = { SIGCONT, SIGTTOU },
        .handler_runs = 1,
    },
    {
        .name = "SIGTSTP, while stopped by SIGSTOP",
        .sent = { SIGSTOP, SIGTSTP, SIGCONT },
    },
    {
        .name = "SIGTSTP, handled, while stopped by SIGSTOP",
        .handled = SIG_BIT(SIGTSTP),
        .sent = { SIGSTOP, SIGTSTP, SIGCONT },
    },
    {
        .name = "SIGTSTP, blocked, and then SIGSTOP",
        .blocked = SIG_BIT(SIGTSTP),
        .sent = { SIGTSTP, SIGSTOP, SIGCONT },
    },
    {
        .name = "Three stop signals unblocked together: one stop",
        .blocked = TTY_STOPS,
        .sent = { SIGTTOU, SIGTTIN, SIGTSTP },
        .pending = TTY_STOPS,
        .result = SP_STOPPED(SIGTSTP),
    },
};

static const struct sigcont_canc_case *sigcont_canc_curr;

static void sigcont_canc_child(void)
{
    const struct sigcont_canc_case *const c = sigcont_canc_curr;
    unsigned pending = 0;

    for (int i = 1; i < 32; i++) {

        if (c->ignored & SIG_BIT(i))
            sigh_install(i, SIG_IGN);

        if (c->handled & SIG_BIT(i))
            sigh_install(i, &sp_count_handler);
    }

    sigh_set_mask(c->blocked);
    sp_let_parent_act();

    for (int i = 1; i < 32; i++) {
        if (sp_is_pending(i))
            pending |= SIG_BIT(i);
    }

    if (pending != c->pending)
        printf("Pending: %#x, expected: %#x\n", pending, c->pending);

    DEVSHELL_CMD_ASSERT(pending == c->pending);
    sigh_set_mask(0);

    if (sp_count != c->handler_runs)
        printf("Handled: %d, expected: %d\n", sp_count, c->handler_runs);

    DEVSHELL_CMD_ASSERT(sp_count == c->handler_runs);
}

/* Test that SIGCONT and the stop signals discard each other, if pending */
int cmd_sigcont_canc(int argc, char **argv)
{
    int pid;

    for (int i = 0; i < ARRAY_SIZE(sigcont_canc_cases); i++) {

        const struct sigcont_canc_case *const c = &sigcont_canc_cases[i];

        printf("%s\n", c->name);
        sigcont_canc_curr = c;
        pid = sp_start(&sigcont_canc_child);

        for (int j = 0; j < ARRAY_SIZE(c->sent) && c->sent[j]; j++)
            kill(pid, c->sent[j]);

        sp_pipe_write(sp_go_pipe);
        sp_expect("unblocked", pid, c->result);

        if (c->result) {
            kill(pid, SIGCONT);
            sp_expect("after SIGCONT", pid, 0);
        }
    }

    return 0;
}

static const int tty_stops[] = { SIGTSTP, SIGTTIN, SIGTTOU };
static int sig_orphan_other_group;

static void sig_orphan_send_all(void)
{
    for (int i = 0; i < ARRAY_SIZE(tty_stops); i++)
        kill(getpid(), tty_stops[i]);
}

static void sig_orphan_check_pending(bool expected)
{
    for (int i = 0; i < ARRAY_SIZE(tty_stops); i++)
        DEVSHELL_CMD_ASSERT(sp_is_pending(tty_stops[i]) == expected);
}

static void sig_orphan_block_and_send(void)
{
    sigh_set_mask(TTY_STOPS);
    sig_orphan_send_all();
    sig_orphan_check_pending(true);
}

/* They are discarded when they are unblocked, not before */
static void sig_orphan_unblock(void)
{
    sig_orphan_check_pending(true);

    for (int i = 0; i < ARRAY_SIZE(tty_stops); i++)
        sigh_install(tty_stops[i], SIG_DFL);

    sig_orphan_check_pending(true);
    sigh_set_mask(0);
    sig_orphan_check_pending(false);
}

static void sig_orphan_blocked(void)
{
    sig_orphan_block_and_send();
    sig_orphan_unblock();
}

static void sig_orphan_handled(void)
{
    for (int i = 0; i < ARRAY_SIZE(tty_stops); i++)
        sigh_install(tty_stops[i], &sp_count_handler);

    sig_orphan_send_all();
    DEVSHELL_CMD_ASSERT(sp_count == ARRAY_SIZE(tty_stops));
}

/* What counts is the group that the process has when it takes the signal */
static void sig_orphan_move_and_unblock(void)
{
    int rc;

    sig_orphan_block_and_send();
    rc = setpgid(0, sig_orphan_other_group);
    DEVSHELL_CMD_ASSERT(rc == 0);
    sigh_set_mask(0);
}

static void sig_orphan_sigstop(void)
{
    kill(getpid(), SIGSTOP);
}

static const struct sig_orphan_case {

    const char *name;
    void (*before)(void);     /* called before the group is orphaned */
    void (*after)(void);
    bool stop;                /* the process stops, in after() */

} sig_orphan_cases[] = {

    { "Default action",          NULL, &sig_orphan_send_all,         false },
    { "Handled",                 NULL, &sig_orphan_handled,          false },
    { "Blocked",                 NULL, &sig_orphan_blocked,          false },
    { "Pending before that",
      &sig_orphan_block_and_send,      &sig_orphan_unblock,          false },
    { "Unblocked in a group that is not orphaned",
                                 NULL, &sig_orphan_move_and_unblock, true  },
    { "SIGSTOP",                 NULL, &sig_orphan_sigstop,          true  },
};

/*
 * Creates a process in a group of its own, whose parent dies. It says when it
 * has completed the test case.
 */
static int sig_orphan_start(const struct sig_orphan_case *c)
{
    int pid, parent, rc;
    int pid_pipe[2];

    rc = pipe(pid_pipe);
    DEVSHELL_CMD_ASSERT(rc == 0);
    parent = fork();
    DEVSHELL_CMD_ASSERT(parent >= 0);

    if (!parent) {

        parent = getpid();
        pid = fork();
        DEVSHELL_CMD_ASSERT(pid >= 0);

        if (!pid) {

            setpgid(0, 0);

            if (c->before)
                c->before();

            sp_pipe_write(sp_go_pipe);

            while (getppid() == parent)
                usleep(1000);

            c->after();
            sp_pipe_write(sp_ready_pipe);
            exit(0);
        }

        sp_pipe_read(sp_go_pipe);
        write(pid_pipe[1], &pid, sizeof(pid));
        exit(0);
    }

    rc = waitpid(parent, NULL, 0);
    DEVSHELL_CMD_ASSERT(rc == parent);
    rc = read(pid_pipe[0], &pid, sizeof(pid));
    DEVSHELL_CMD_ASSERT(rc == sizeof(pid));
    close(pid_pipe[0]);
    close(pid_pipe[1]);
    return pid;
}

/* Has the process completed the test case? Wait for that up to `ms` */
static void sig_orphan_expect(int pid, int ms, bool expected)
{
    struct pollfd p = { .fd = sp_ready_pipe[0], .events = POLLIN };
    const bool done = poll(&p, 1, ms) == 1;

    printf("    completed: %d, expected: %d\n", done, expected);

    if (done != expected) {
        kill(pid, SIGKILL);
        kill(sig_orphan_other_group, SIGKILL);
    }

    DEVSHELL_CMD_ASSERT(done == expected);

    if (done)
        sp_pipe_read(sp_ready_pipe);
}

static void sig_orphan_wait_forever(void)
{
    sp_pipe_write(sp_ready_pipe);

    while (true)
        pause();
}

/* The group of the leader of a session is orphaned, with its children in it */
static void sig_orphan_session_leader(void)
{
    int pid;

    setsid();
    sig_orphan_send_all();
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        sig_orphan_send_all();
        exit(0);
    }

    sp_expect("its child", pid, 0);
}

/* Test that SIGTSTP, SIGTTIN and SIGTTOU don't stop an orphaned group */
int cmd_sig_orphan(int argc, char **argv)
{
    int pid;

    sp_create_pipes();
    sig_orphan_other_group = sp_start(&sig_orphan_wait_forever);

    for (int i = 0; i < ARRAY_SIZE(sig_orphan_cases); i++) {

        const struct sig_orphan_case *const c = &sig_orphan_cases[i];

        printf("%s\n", c->name);
        pid = sig_orphan_start(c);

        if (c->stop) {
            sig_orphan_expect(pid, 100, false);
            kill(pid, SIGCONT);
        }

        sig_orphan_expect(pid, 2000, true);
    }

    kill(sig_orphan_other_group, SIGKILL);
    sp_expect("the other group", sig_orphan_other_group, SP_KILLED(SIGKILL));

    printf("The leader of a session\n");
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        sig_orphan_session_leader();
        exit(0);
    }

    sp_expect("the leader", pid, 0);
    return 0;
}

static void nocldstop_install(int sig, void (*handler)(int), int flags)
{
    struct sigaction sa;
    int rc;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler;
    sa.sa_flags = flags;
    rc = sigaction(sig, &sa, NULL);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

static bool nocldstop_get_flag(int sig)
{
    struct sigaction sa;
    int rc;

    memset(&sa, 0, sizeof(sa));
    rc = sigaction(sig, NULL, &sa);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return !!(sa.sa_flags & SA_NOCLDSTOP);
}

/*
 * Sends a signal to the child, waits for its effect and checks how many times
 * the handler of SIGCHLD has run.
 */
static void nocldstop_step(const char *name, int pid, int sig, int expected)
{
    int rc, wstatus;
    bool ok;

    sp_count = 0;
    kill(pid, sig);

    do {
        rc = waitpid(pid, &wstatus, WUNTRACED | WCONTINUED);
    } while (rc < 0 && errno == EINTR);

    usleep(20 * 1000);
    printf("    %s: SIGCHLD: %d, expected: %d\n", name, sp_count, expected);

    ok = rc == pid && sp_count == expected;

    if (sig == SIGSTOP)
        ok = ok && WIFSTOPPED(wstatus) && WSTOPSIG(wstatus) == SIGSTOP;
    else if (sig == SIGCONT)
        ok = ok && WIFCONTINUED(wstatus);
    else
        ok = ok && WIFSIGNALED(wstatus) && WTERMSIG(wstatus) == sig;

    if (!ok)
        kill(pid, SIGKILL);

    DEVSHELL_CMD_ASSERT(ok);
}

static void nocldstop_run(const char *name, int flags, int expected)
{
    int pid;

    printf("%s\n", name);
    nocldstop_install(SIGCHLD, &sp_count_handler, flags);
    DEVSHELL_CMD_ASSERT(nocldstop_get_flag(SIGCHLD) == !!flags);

    pid = sp_start(&sig_orphan_wait_forever);
    nocldstop_step("stop", pid, SIGSTOP, expected);
    nocldstop_step("continue", pid, SIGCONT, expected);
    nocldstop_step("death", pid, SIGKILL, 1);
}

/* The flag goes to the children, but not across execve() */
static void nocldstop_check_fork_and_exec(void)
{
    char *argv[] = { "devshell", "-c", "nocldstop", "child", NULL };
    int pid;

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        if (!nocldstop_get_flag(SIGCHLD) || !nocldstop_get_flag(SIGWINCH))
            exit(1);

        execve(get_devshell_path(), argv, shell_env);
        exit(1);
    }

    sp_expect("fork() and execve()", pid, 0);
}

/* Test SA_NOCLDSTOP: SIGCHLD only for the death of a child */
int cmd_nocldstop(int argc, char **argv)
{
    if (argc > 0 && !strcmp(argv[0], "child"))
        return nocldstop_get_flag(SIGCHLD) || nocldstop_get_flag(SIGWINCH);

    nocldstop_run("Without the flag", 0, 1);
    nocldstop_run("With SA_NOCLDSTOP", SA_NOCLDSTOP, 0);

    /* Any signal can have the flag, and any action: it does nothing there */
    nocldstop_install(SIGCHLD, SIG_DFL, SA_NOCLDSTOP);
    nocldstop_install(SIGWINCH, SIG_IGN, SA_NOCLDSTOP);
    DEVSHELL_CMD_ASSERT(nocldstop_get_flag(SIGCHLD));
    DEVSHELL_CMD_ASSERT(nocldstop_get_flag(SIGWINCH));
    DEVSHELL_CMD_ASSERT(!nocldstop_get_flag(SIGURG));
    nocldstop_check_fork_and_exec();

    nocldstop_install(SIGCHLD, SIG_DFL, 0);
    nocldstop_install(SIGWINCH, SIG_DFL, 0);
    DEVSHELL_CMD_ASSERT(!nocldstop_get_flag(SIGCHLD));
    DEVSHELL_CMD_ASSERT(!nocldstop_get_flag(SIGWINCH));
    return 0;
}

#define SIGCONT_WAIT_MS             400

static int sigcont_wait_pipe[2];

static int sigcont_wait_nanosleep(void)
{
    const struct timespec ts = { .tv_nsec = SIGCONT_WAIT_MS * 1000000 };
    return nanosleep(&ts, NULL);
}

static int sigcont_wait_poll(void)
{
    struct pollfd unused;
    return poll(&unused, 0, SIGCONT_WAIT_MS);
}

static int sigcont_wait_select(void)
{
    struct timeval tv = { .tv_usec = SIGCONT_WAIT_MS * 1000 };
    return select(0, NULL, NULL, NULL, &tv);
}

static int sigcont_wait_poll_pipe(void)
{
    struct pollfd p = { .fd = sigcont_wait_pipe[0], .events = POLLIN };
    return poll(&p, 1, SIGCONT_WAIT_MS);
}

static int sigcont_wait_select_pipe(void)
{
    struct timeval tv = { .tv_usec = SIGCONT_WAIT_MS * 1000 };
    fd_set set;

    FD_ZERO(&set);
    FD_SET(sigcont_wait_pipe[0], &set);
    return select(sigcont_wait_pipe[0] + 1, &set, NULL, NULL, &tv);
}

static const struct {

    const char *name;
    int (*func)(void);

} sigcont_wait_cases[] = {

    { "nanosleep()",                 &sigcont_wait_nanosleep   },
    { "poll(), no files",            &sigcont_wait_poll        },
    { "select(), no files",          &sigcont_wait_select      },
    { "poll() of a pipe",            &sigcont_wait_poll_pipe   },
    { "select() of a pipe",          &sigcont_wait_select_pipe },
};

static int sigcont_wait_curr;
static int sigcont_wait_handled;

static int sigcont_wait_get_ms(void)
{
    struct timespec tp;
    int rc = clock_gettime(CLOCK_MONOTONIC, &tp);

    DEVSHELL_CMD_ASSERT(rc == 0);
    return (int)(tp.tv_sec * 1000 + tp.tv_nsec / 1000000);
}

static void sigcont_wait_child(void)
{
    int rc, saved_errno, start, elapsed;

    rc = pipe(sigcont_wait_pipe);
    DEVSHELL_CMD_ASSERT(rc == 0);

    sigh_install(sigcont_wait_handled, &sp_count_handler);
    sp_pipe_write(sp_ready_pipe);

    start = sigcont_wait_get_ms();
    rc = sigcont_wait_cases[sigcont_wait_curr].func();
    saved_errno = errno;
    elapsed = sigcont_wait_get_ms() - start;

    printf("    rc: %d, errno: %d, elapsed: %d ms, handler runs: %d\n",
           rc, rc < 0 ? saved_errno : 0, elapsed, sp_count);

    /*
     * Either the process ran before the signal was discarded, and so it has
     * handled it, or it knows nothing about that signal.
     */
    if (rc < 0)
        DEVSHELL_CMD_ASSERT(saved_errno == EINTR && sp_count > 0);
    else
        DEVSHELL_CMD_ASSERT(rc == 0 && elapsed >= SIGCONT_WAIT_MS - 20);
}

/*
 * Test that a wait with a timeout goes on until its time, if the signal that
 * woke up the process is discarded by another signal before the process runs:
 * a handled SIGTSTP by SIGCONT and a handled SIGCONT by SIGTSTP.
 */
int cmd_sigcont_wait(int argc, char **argv)
{
    int pid, res;

    for (int i = 0; i < ARRAY_SIZE(sigcont_wait_cases); i++) {

        printf("%s\n", sigcont_wait_cases[i].name);
        sigcont_wait_curr = i;

        sigcont_wait_handled = SIGTSTP;
        pid = sp_start(&sigcont_wait_child);
        usleep(50 * 1000);

        kill(pid, SIGTSTP);
        kill(pid, SIGCONT);
        sp_expect("SIGTSTP handled, then SIGCONT", pid, 0);

        sigcont_wait_handled = SIGCONT;
        pid = sp_start(&sigcont_wait_child);
        usleep(50 * 1000);

        kill(pid, SIGCONT);
        kill(pid, SIGTSTP);
        res = sp_wait(pid, 2000);

        if (res == SP_STOPPED(SIGTSTP)) {

            /* The handler of this SIGCONT ends the wait, if it's not over */
            kill(pid, SIGCONT);
            res = sp_wait(pid, 2000);
        }

        printf("    SIGCONT handled, then SIGTSTP: %d, expected: 0\n", res);

        if (res)
            kill(pid, SIGKILL);

        DEVSHELL_CMD_ASSERT(res == 0);
    }

    return 0;
}

#define SIGPEND_POLL_MS             300

static bool sigpend_poll_select;       /* pselect(), instead of ppoll() */
static bool sigpend_poll_blocks;       /* SIGTSTP blocked just by the call */
static int sigpend_poll_rc;            /* what the call has to return */

static void sigpend_poll_child(void)
{
    const struct timespec limit = { .tv_nsec = SIGPEND_POLL_MS * 1000000 };
    const unsigned mask = sigpend_poll_blocks ? 0 : SIG_BIT(SIGTSTP);
    int rc, saved_errno, start, elapsed;
    sigset_t set;

    sigh_install(SIGUSR1, &sp_count_handler);
    sigh_set_mask(mask);
    sp_let_parent_act();

    sigemptyset(&set);

    if (sigpend_poll_blocks)
        sigaddset(&set, SIGTSTP);

    start = sigcont_wait_get_ms();

    if (sigpend_poll_select)
        rc = pselect(0, NULL, NULL, NULL, &limit, &set);
    else
        rc = ppoll(NULL, 0, &limit, &set);

    saved_errno = rc < 0 ? errno : 0;
    elapsed = sigcont_wait_get_ms() - start;
    printf("    rc: %d, errno: %d, elapsed: %d ms, handler runs: %d\n",
           rc, saved_errno, elapsed, sp_count);

    DEVSHELL_CMD_ASSERT(rc == sigpend_poll_rc);
    DEVSHELL_CMD_ASSERT(sp_count == (rc < 0));
    DEVSHELL_CMD_ASSERT(saved_errno == (rc < 0 ? EINTR : 0));
    DEVSHELL_CMD_ASSERT(rc < 0 || elapsed >= SIGPEND_POLL_MS - 20);
    DEVSHELL_CMD_ASSERT(!sp_is_pending(SIGTSTP));
    sigh_check_mask("After the call", mask);
}

static int sigpend_poll_start(bool blocks, int rc)
{
    sigpend_poll_blocks = blocks;
    sigpend_poll_rc = rc;
    return sp_start(&sigpend_poll_child);
}

/*
 * Test SIGTSTP with the signal mask of ppoll() and pselect(). If that unblocks
 * it, the process stops inside the call, and then it goes on waiting. If that
 * blocks it, the process stops when the call is over.
 */
int cmd_sigpend_poll(int argc, char **argv)
{
    int pid;

    for (int i = 0; i < 2; i++) {

        sigpend_poll_select = i == 1;
        printf("%s\n", i == 1 ? "pselect()" : "ppoll()");

        printf("  SIGTSTP pending, unblocked by the call\n");
        pid = sigpend_poll_start(false, 0);
        kill(pid, SIGTSTP);
        sp_expect("sent", pid, SP_NOTHING);
        sp_pipe_write(sp_go_pipe);
        sp_expect("in the call", pid, SP_STOPPED(SIGTSTP));
        kill(pid, SIGCONT);
        sp_expect("after SIGCONT, it waits", pid, SP_NOTHING);
        sp_expect("at the end", pid, 0);

        printf("  SIGTSTP during the call, blocked by it\n");
        pid = sigpend_poll_start(true, 0);
        sp_pipe_write(sp_go_pipe);
        usleep(50 * 1000);
        kill(pid, SIGTSTP);
        sp_expect("in the call", pid, SP_NOTHING);
        sp_expect("at the end", pid, SP_STOPPED(SIGTSTP));
        kill(pid, SIGCONT);
        sp_expect("after SIGCONT", pid, 0);

        printf("  SIGTSTP during the call, blocked by it, then SIGUSR1\n");
        pid = sigpend_poll_start(true, -1);
        sp_pipe_write(sp_go_pipe);
        usleep(50 * 1000);
        kill(pid, SIGTSTP);
        kill(pid, SIGUSR1);
        sp_expect("at the end", pid, SP_STOPPED(SIGTSTP));
        kill(pid, SIGCONT);
        sp_expect("after SIGCONT", pid, 0);
    }

    return 0;
}
