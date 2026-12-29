/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <termios.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/ioctl.h>

#include "devshell.h"
#include "test_common.h"

/*
 * The job control of the terminal: what a shell and its jobs rely on. The
 * expected values are the ones of Linux, unless a comment says otherwise. The
 * tests need a controlling terminal: on Linux, they can run only from one.
 *
 * The test is the shell here. It ignores SIGTTOU, as a shell does, in order to
 * give the terminal to a job, in another group, and to take it back.
 */
static int jobs_tty = -1;
static pid_t jobs_saved_pgid;

/* The only two ways to send a signal here: never to a pid that is not valid */
static void jobs_kill(int pid, int sig)
{
    DEVSHELL_CMD_ASSERT(pid > 0);
    kill(pid, sig);
}

static void jobs_kill_group(int pgid, int sig)
{
    DEVSHELL_CMD_ASSERT(pgid > 1);
    kill(-pgid, sig);
}

static void jobs_set_foreground(int pgid)
{
    const int rc = tcsetpgrp(jobs_tty, pgid);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

/* Opens the terminal and takes the foreground */
static void jobs_begin(void)
{
    signal(SIGTTOU, SIG_IGN);
    jobs_tty = open("/dev/tty", O_RDWR);
    DEVSHELL_CMD_ASSERT(jobs_tty >= 0);
    jobs_saved_pgid = tcgetpgrp(jobs_tty);
    DEVSHELL_CMD_ASSERT(jobs_saved_pgid > 0);
    jobs_set_foreground(getpgid(0));
}

/* Our group ends with us: the terminal goes back to the one that had it */
static void jobs_end(void)
{
    jobs_set_foreground(jobs_saved_pgid);
    close(jobs_tty);
}

/*
 * Runs `func` in a child, in the group `pgid` or, if that's 0, in one of its
 * own. The child exits with the value returned by `func`.
 */
static int jobs_start(int (*func)(void), int pgid)
{
    int pid;

    /* A signal for its group can come before the child runs: be ready before */
    signal(SIGTTOU, SIG_DFL);
    pid = fork();
    signal(SIGTTOU, pid ? SIG_IGN : SIG_DFL);
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        setpgid(0, pgid);
        exit(func());
    }

    /* As the child does: the caller needs the group right away */
    setpgid(pid, pgid);
    return pid;
}

static void jobs_wait_stop(const char *who, int pid, int sig)
{
    int rc, wstatus;
    int stop_sig = 0;

    rc = waitpid(pid, &wstatus, WUNTRACED);
    DEVSHELL_CMD_ASSERT(rc == pid);

    if (WIFSTOPPED(wstatus))
        stop_sig = WSTOPSIG(wstatus);

    printf("    %s: stopped by: %d, expected: %d\n", who, stop_sig, sig);
    DEVSHELL_CMD_ASSERT(stop_sig == sig);
}

static void jobs_wait_exit(const char *who, int pid, int code)
{
    int rc, wstatus;

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus));
    printf("    %s: exit code: %d, expected: %d\n",
           who, WEXITSTATUS(wstatus), code);

    DEVSHELL_CMD_ASSERT(WEXITSTATUS(wstatus) == code);
}

static void jobs_check_not_stopped(const char *who, int pid)
{
    const int rc = waitpid(pid, NULL, WUNTRACED | WNOHANG);

    printf("    %s: stopped: %d, expected: 0\n", who, rc != 0);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

static void jobs_end_child(int pid)
{
    int rc;

    jobs_kill(pid, SIGKILL);
    rc = waitpid(pid, NULL, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
}

static int jobs_just_wait(void)
{
    while (true)
        pause();

    return 0;
}

static int jobs_go_pipe[2];

static int jobs_read_def(void)
{
    char buf[16] = {0};

    if (read(jobs_go_pipe[0], buf, 1) != 1)
        return 254;

    if (read(jobs_tty, buf, sizeof(buf) - 1) < 0)
        return errno;

    return strcmp(buf, "def\n") ? 255 : 0;
}

/* Starts a job that reads the terminal, but only when it's in the foreground */
static int jobs_start_reader(void)
{
    const int pid = jobs_start(&jobs_read_def, 0);
    int rc;

    jobs_set_foreground(pid);
    rc = write(jobs_go_pipe[1], "", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
    return pid;
}

/*
 * Not a test for all the runners, as it needs someone that types: the
 * interactive test `tty_ctrl_z` does. Ctrl+Z stops the foreground group, even
 * if one of its processes is waiting for input, and nobody else. What was typed
 * before it is lost. After that, a shell can continue the job in the foreground
 * or in the background, where it stops again as soon as it reads.
 */
int cmd_tty_ctrl_z(int argc, char **argv)
{
    int reader, other, background, rc;

    jobs_begin();
    rc = pipe(jobs_go_pipe);
    DEVSHELL_CMD_ASSERT(rc == 0);
    background = jobs_start(&jobs_just_wait, 0);
    reader = jobs_start_reader();
    other = jobs_start(&jobs_just_wait, reader);

    printf("Type abc and Ctrl+Z\n");
    jobs_wait_stop("the reader", reader, SIGTSTP);
    jobs_wait_stop("the other in its group", other, SIGTSTP);
    jobs_check_not_stopped("a job in the background", background);

    jobs_kill_group(reader, SIGCONT);
    printf("Type def and Enter\n");
    jobs_wait_exit("continued in the foreground", reader, 0);
    jobs_end_child(other);

    reader = jobs_start_reader();
    printf("Type Ctrl+Z again\n");
    jobs_wait_stop("the reader", reader, SIGTSTP);
    jobs_set_foreground(getpgid(0));
    jobs_kill_group(reader, SIGCONT);
    jobs_wait_stop("continued in the background", reader, SIGTTIN);

    jobs_end_child(reader);
    jobs_end_child(background);
    close(jobs_go_pipe[0]);
    close(jobs_go_pipe[1]);
    jobs_end();
    printf("tty_ctrl_z: OK\n");
    return 0;
}

static struct termios jobs_termios;        /* what the terminal has already */
static int jobs_result_pipe[2];

static int jobs_result(int rc)
{
    return rc < 0 ? errno : 0;
}

static int jobs_tcsetpgrp(void)
{
    return jobs_result(tcsetpgrp(jobs_tty, getpgid(0)));
}

static int jobs_tcsetpgrp_bad_group(void)
{
    return jobs_result(tcsetpgrp(jobs_tty, -5));
}

static int jobs_tcsanow(void)
{
    return jobs_result(tcsetattr(jobs_tty, TCSANOW, &jobs_termios));
}

static int jobs_tcsadrain(void)
{
    return jobs_result(tcsetattr(jobs_tty, TCSADRAIN, &jobs_termios));
}

static int jobs_tcsaflush(void)
{
    return jobs_result(tcsetattr(jobs_tty, TCSAFLUSH, &jobs_termios));
}

static int jobs_tcsets_bad_pointer(void)
{
    return jobs_result(ioctl(jobs_tty, TCSETS, (void *)8));
}

static int jobs_write(void)
{
    const int rc = write(jobs_tty, "\r", 1);
    return rc >= 0 ? rc != 1 : errno;
}

static int jobs_write_nothing(void)
{
    return jobs_result(write(jobs_tty, "", 0));
}

/* What a process can do in the background as well */
static int jobs_queries(void)
{
    struct pollfd p = { .fd = jobs_tty, .events = POLLOUT };
    struct termios tio;
    struct winsize ws;

    if (tcgetattr(jobs_tty, &tio) < 0)
        return errno;

    if (ioctl(jobs_tty, TIOCGWINSZ, &ws) < 0)
        return errno;

    if (tcgetpgrp(jobs_tty) <= 0)
        return errno;

    return poll(&p, 1, 0) != 1;
}

static const struct jobs_change {

    const char *name;
    int (*func)(void);
    bool tostop;           /* with TOSTOP set in the terminal */
    int fg_err;            /* in the foreground */
    int orphaned_err;      /* in the background, in an orphaned group */

} jobs_changes[] = {

    { "tcsetpgrp()",         &jobs_tcsetpgrp,           false, 0,      ENOTTY },
    { "tcsetpgrp(-5)",       &jobs_tcsetpgrp_bad_group, false, EINVAL, ENOTTY },
    { "TCSANOW",             &jobs_tcsanow,             false, 0,      EIO    },
    { "TCSADRAIN",           &jobs_tcsadrain,           false, 0,      EIO    },
    { "TCSAFLUSH",           &jobs_tcsaflush,           false, 0,      EIO    },
    { "TCSETS, bad pointer", &jobs_tcsets_bad_pointer,  false, EFAULT, EIO    },
    { "write(), TOSTOP",     &jobs_write,               true,  0,      EIO    },
    { "write(0), TOSTOP",    &jobs_write_nothing,       true,  0,      EIO    },
};

enum jobs_sigttou {
    jobs_sigttou_default,
    jobs_sigttou_blocked,
    jobs_sigttou_ignored,
    jobs_sigttou_handled,
};

static const struct jobs_change *jobs_curr_change;
static enum jobs_sigttou jobs_curr_sigttou;

static void jobs_sigttou_handler(int sig)
{
    /* do nothing */
}

static int jobs_run_change(void)
{
    switch (jobs_curr_sigttou) {

        case jobs_sigttou_default:
            break;

        case jobs_sigttou_blocked:
            sigh_set_mask(SIG_BIT(SIGTTOU));
            break;

        case jobs_sigttou_ignored:
            signal(SIGTTOU, SIG_IGN);
            break;

        case jobs_sigttou_handled:
            sigh_install(SIGTTOU, &jobs_sigttou_handler);
            break;
    }

    return jobs_curr_change->func();
}

/* Its parent dies: after that, the group is orphaned. The result is written */
static int jobs_run_change_orphaned(void)
{
    const int parent = getpid();
    const int pid = fork();
    int res;

    if (pid < 0)
        return 1;

    if (pid)
        return 0;

    while (getppid() == parent)
        usleep(1000);

    res = jobs_run_change();
    write(jobs_result_pipe[1], &res, sizeof(res));
    exit(0);
}

static void
jobs_check_orphaned(const char *name, enum jobs_sigttou sigttou, int err)
{
    struct pollfd p = { .fd = jobs_result_pipe[0], .events = POLLIN };
    int pid, rc;
    int res = -1;

    jobs_curr_sigttou = sigttou;
    pid = jobs_start(&jobs_run_change_orphaned, 0);
    rc = waitpid(pid, NULL, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);

    if (poll(&p, 1, 2000) == 1)
        read(jobs_result_pipe[0], &res, sizeof(res));

    printf("    %s: errno: %d, expected: %d\n", name, res, err);

    if (res < 0)
        jobs_kill_group(pid, SIGKILL);         /* is it stopped? */

    DEVSHELL_CMD_ASSERT(res == err);
}

static void
jobs_check_no_stop(const char *name, enum jobs_sigttou sigttou, int err)
{
    int pid;

    jobs_curr_sigttou = sigttou;
    pid = jobs_start(&jobs_run_change, 0);
    jobs_wait_exit(name, pid, err);
    jobs_set_foreground(getpgid(0));
}

static void jobs_check_change(const struct jobs_change *c)
{
    struct termios tio = jobs_termios;
    int pid, other;

    printf("%s\n", c->name);
    jobs_curr_change = c;

    if (c->tostop)
        tio.c_lflag |= TOSTOP;

    tcsetattr(jobs_tty, TCSANOW, &tio);

    /* With the default action, the whole group stops */
    jobs_curr_sigttou = jobs_sigttou_default;
    other = jobs_start(&jobs_just_wait, 0);
    pid = jobs_start(&jobs_run_change, other);
    jobs_wait_stop("default", pid, SIGTTOU);
    jobs_wait_stop("the other in its group", other, SIGTTOU);
    jobs_kill(pid, SIGCONT);
    jobs_wait_stop("continued in the background", pid, SIGTTOU);
    jobs_set_foreground(other);
    jobs_kill(pid, SIGCONT);
    jobs_wait_exit("continued in the foreground", pid, c->fg_err);
    jobs_end_child(other);
    jobs_set_foreground(getpgid(0));

    /* A process that cannot be stopped goes on */
    jobs_check_no_stop("blocked", jobs_sigttou_blocked, c->fg_err);
    jobs_check_no_stop("ignored", jobs_sigttou_ignored, c->fg_err);

    jobs_check_no_stop("handled", jobs_sigttou_handled, EINTR);

    jobs_check_orphaned("orphaned", jobs_sigttou_default, c->orphaned_err);
    jobs_check_orphaned("orphaned, handled",
                        jobs_sigttou_handled, c->orphaned_err);
    jobs_check_orphaned("orphaned, ignored", jobs_sigttou_ignored, c->fg_err);
    jobs_set_foreground(getpgid(0));
    tcsetattr(jobs_tty, TCSANOW, &jobs_termios);
}

static int jobs_no_ctty_changes(void)
{
    if (ioctl(jobs_tty, TIOCNOTTY) < 0)
        return errno;

    return jobs_tcsanow();
}

/*
 * Test what happens to a process that changes its terminal from the background:
 * SIGTTOU stops it, with its whole group, until it's continued in the
 * foreground. A process that blocks or ignores the signal goes on.
 */
int cmd_tty_sigttou(int argc, char **argv)
{
    int pid, rc;

    jobs_begin();
    rc = pipe(jobs_result_pipe);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = tcgetattr(jobs_tty, &jobs_termios);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int i = 0; i < ARRAY_SIZE(jobs_changes); i++)
        jobs_check_change(&jobs_changes[i]);

    printf("What is allowed in the background\n");
    pid = jobs_start(&jobs_queries, 0);
    jobs_wait_exit("queries", pid, 0);
    pid = jobs_start(&jobs_write, 0);
    jobs_wait_exit("write(), no TOSTOP", pid, 0);
    pid = jobs_start(&jobs_no_ctty_changes, 0);
    jobs_wait_exit("changes, not its terminal", pid, 0);

    close(jobs_result_pipe[0]);
    close(jobs_result_pipe[1]);
    jobs_end();
    return 0;
}

static void jobs_check_tcsetpgrp(const char *what, int pgid, int err)
{
    const int res = jobs_result(tcsetpgrp(jobs_tty, pgid));

    printf("    %s: errno: %d, expected: %d\n", what, res, err);
    DEVSHELL_CMD_ASSERT(res == err);
}

static int jobs_new_session(void)
{
    int pid = fork(); /* we lead a group: only a child can call setsid() */

    if (pid < 0)
        return 1;

    if (!pid) {
        setsid();
        pid = getpid();
        write(jobs_result_pipe[1], &pid, sizeof(pid));
        return jobs_just_wait();
    }

    return waitpid(pid, NULL, 0) != pid;
}

/* Test which process groups can be put in the foreground */
int cmd_tty_setpgrp(int argc, char **argv)
{
    int pid, rc, other_session;

    jobs_begin();
    rc = pipe(jobs_result_pipe);
    DEVSHELL_CMD_ASSERT(rc == 0);

    pid = jobs_start(&jobs_new_session, 0);
    rc = read(jobs_result_pipe[0], &other_session, sizeof(other_session));
    DEVSHELL_CMD_ASSERT(rc == sizeof(other_session));
    jobs_check_tcsetpgrp("a group of another session", other_session, EPERM);
    jobs_kill(other_session, SIGKILL);
    jobs_wait_exit("the parent of its leader", pid, 0);
    jobs_check_tcsetpgrp("no such process", other_session, ESRCH);
    jobs_check_tcsetpgrp("0", 0, ESRCH);
    jobs_check_tcsetpgrp("-5", -5, EINVAL);

    /* Here Linux says yes, but POSIX says EPERM */
    pid = jobs_start(&jobs_just_wait, getpgid(0));
    jobs_check_tcsetpgrp("a process that leads no group", pid,
                         running_on_tilck() ? EPERM : 0);
    jobs_end_child(pid);

    /* A group is there as long as somebody has to wait for its processes */
    pid = jobs_start(&jobs_just_wait, 0);
    jobs_kill(pid, SIGKILL);
    usleep(100 * 1000);
    jobs_check_tcsetpgrp("a group with just a dead process", pid, 0);
    rc = waitpid(pid, NULL, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    rc = tcgetpgrp(jobs_tty);
    printf("    after its end, tcgetpgrp(): %d, expected: %d\n", rc, pid);
    DEVSHELL_CMD_ASSERT(rc == pid);
    jobs_check_tcsetpgrp("the same group again", pid, ESRCH);

    close(jobs_result_pipe[0]);
    close(jobs_result_pipe[1]);
    jobs_end();
    return 0;
}

/* Tilck can take all of it in one write(): the limit there is a bit higher */
static char jobs_text[60 * 1024];

static void jobs_sigusr1_handler(int sig)
{
    /* do nothing */
}

/* Always writes, up to when a write() is cut: 0, or fails: its error */
static int jobs_write_until_cut(size_t len)
{
    ssize_t rc;

    do {
        rc = write(jobs_tty, jobs_text, len);
    } while (rc == (ssize_t)len);

    return rc > 0 ? 0 : (rc < 0 ? errno : 255);
}

/* On a serial line, it can take more than a second */
static int jobs_write_long(void)
{
    return jobs_write_until_cut(sizeof(jobs_text));
}

/* Who waits for the end of this one, does it for a few ms */
static int jobs_write_medium(void)
{
    return jobs_write_until_cut(1024);
}

/* There is nothing to cut here: it can only fail */
static int jobs_write_short(void)
{
    return jobs_write_until_cut(1);
}

/* First, the writer has the time to be in write(). A stop is a short one */
static void jobs_signal_writer(int pid, int sig)
{
    usleep(20 * 1000);
    jobs_kill(pid, sig);

    if (sig == SIGSTOP) {
        usleep(20 * 1000);
        jobs_kill(pid, SIGCONT);
    }
}

/*
 * Sends signals to a process that always does long writes, until one is cut.
 * The first signal should be enough, if it does not come between two writes.
 */
static void jobs_cut_a_write(const char *what, int sig)
{
    const int pid = jobs_start(&jobs_write_long, 0);
    int rc, wstatus;

    for (int i = 0; i < 50; i++) {

        jobs_signal_writer(pid, sig);
        rc = waitpid(pid, &wstatus, WNOHANG);
        DEVSHELL_CMD_ASSERT(rc == 0 || rc == pid);

        if (!rc)
            continue;

        DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus));
        rc = WEXITSTATUS(wstatus);
        printf("\n    %s: signals: %d, errno: %d, expected: 0\n",
               what, i + 1, rc);

        DEVSHELL_CMD_ASSERT(rc == 0);
        return;
    }

    jobs_end_child(pid);
    printf("\n    %s: the write() goes on after each signal\n", what);
    DEVSHELL_CMD_ASSERT(false);
}

/*
 * Test that a long write() on the terminal ends early for a signal and for a
 * stop, and returns how much it has written. It never fails for that, not even
 * when they come while it still waits for its turn.
 */
int cmd_tty_wrsig(int argc, char **argv)
{
    int other, writer, rc;

    /* It moves nothing on the screen, and nothing is to see in the logs */
    memset(jobs_text, '\r', sizeof(jobs_text));

    signal(SIGUSR1, &jobs_sigusr1_handler);
    jobs_begin();

    /* Without a signal, nothing cuts it */
    rc = write(jobs_tty, jobs_text, sizeof(jobs_text));
    DEVSHELL_CMD_ASSERT(rc == sizeof(jobs_text));

    jobs_cut_a_write("a signal", SIGUSR1);
    jobs_cut_a_write("a stop", SIGSTOP);

    /* With another one that always writes, a short write mostly waits */
    other = jobs_start(&jobs_write_medium, 0);
    writer = jobs_start(&jobs_write_short, 0);

    for (int i = 0; i < 10; i++) {
        jobs_signal_writer(writer, SIGUSR1);
        jobs_signal_writer(writer, SIGSTOP);
    }

    rc = waitpid(writer, NULL, WNOHANG);
    printf("\n    signals for a short write: it fails: %d, expected: 0\n",
           rc != 0);
    DEVSHELL_CMD_ASSERT(rc == 0);

    jobs_end_child(writer);
    jobs_end_child(other);
    jobs_end();
    return 0;
}
