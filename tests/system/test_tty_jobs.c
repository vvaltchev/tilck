/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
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
    usleep(500 * 1000); /* on Tilck, a waiting task takes a while to stop */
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
