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
#include <sys/select.h>
#include <linux/kd.h>

#include <tilck/common/dp_abi.h>

#include "devshell.h"
#include "test_common.h"

static void tty_pgrp_check(int fd, int expected_pgid)
{
    int rc, pgid = -1;

    rc = ioctl(fd, TIOCGPGRP, &pgid);
    printf("TIOCGPGRP: %d, group: %d, expected: %d\n",
           rc, pgid, expected_pgid);

    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(pgid == expected_pgid);
    DEVSHELL_CMD_ASSERT(tcgetpgrp(fd) == expected_pgid);
}

static void tty_pgrp_check_bad_pointer(int fd, int *ptr)
{
    const int rc = ioctl(fd, TIOCGPGRP, ptr);
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EFAULT);
}

/* A process can use these ioctls only on its own controlling terminal */
static void tty_pgrp_check_no_ctty(int fd)
{
    int pid, rc, wstatus;
    int pgid = -1;

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        rc = setsid();
        DEVSHELL_CMD_ASSERT(rc == getpid());

        rc = ioctl(fd, TIOCGPGRP, &pgid);
        DEVSHELL_CMD_ASSERT(rc == -1 && errno == ENOTTY);
        DEVSHELL_CMD_ASSERT(pgid == -1);

        rc = ioctl(fd, TIOCGPGRP, NULL);
        DEVSHELL_CMD_ASSERT(rc == -1 && errno == ENOTTY);

        rc = tcsetpgrp(fd, getpid());
        DEVSHELL_CMD_ASSERT(rc == -1 && errno == ENOTTY);
        exit(0);
    }

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
}

/*
 * Test that TIOCGPGRP writes the terminal's foreground process group where the
 * caller wants it, and that tcgetpgrp() returns the one set by tcsetpgrp().
 */
int cmd_tty_pgrp(int argc, char **argv)
{
    /* Not a single int: on riscv64, that would be in a writable section */
    static const int read_only_mem[16] = {1};

    const int my_pgid = getpgid(0);
    int fd, pid, rc;
    pid_t saved_pgid;

    fd = open("/dev/tty", O_RDWR);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    saved_pgid = tcgetpgrp(fd);
    DEVSHELL_CMD_ASSERT(saved_pgid > 0);

    /* On Linux, a background process that sets the group gets this signal */
    signal(SIGTTOU, SIG_IGN);

    rc = tcsetpgrp(fd, my_pgid);
    DEVSHELL_CMD_ASSERT(rc == 0);
    tty_pgrp_check(fd, my_pgid);

    /* Make another process group be the foreground one, and then ours again */
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    while (!pid)
        pause();

    rc = setpgid(pid, pid);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = tcsetpgrp(fd, pid);
    DEVSHELL_CMD_ASSERT(rc == 0);
    tty_pgrp_check(fd, pid);

    rc = tcsetpgrp(fd, my_pgid);
    DEVSHELL_CMD_ASSERT(rc == 0);
    tty_pgrp_check(fd, my_pgid);

    kill(pid, SIGKILL);
    rc = waitpid(pid, NULL, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);

    /* Pointers that the kernel cannot write to */
    tty_pgrp_check_bad_pointer(fd, NULL);
    tty_pgrp_check_bad_pointer(fd, (int *)read_only_mem);

    tty_pgrp_check_no_ctty(fd);

    /* Our group ends with us: the terminal goes back to the one that had it */
    rc = tcsetpgrp(fd, saved_pgid);
    DEVSHELL_CMD_ASSERT(rc == 0);
    close(fd);
    return 0;
}

/*
 * Not a test, but a program that a test runs from the shell: it makes its own
 * group the foreground one of the terminal, and ends without giving it back.
 * See the interactive test `tty_respawn`.
 */
int cmd_tty_take_fg(int argc, char **argv)
{
    int rc;

    signal(SIGTTOU, SIG_IGN);

    rc = setpgid(0, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = tcsetpgrp(0, getpid());
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/* The child of tty_setsid: it has no controlling terminal any more */
static void tty_setsid_child(const char *path, int fd)
{
    static const char msg[] = "Hello from a process with no terminal\n";
    struct pollfd pfd = { .fd = fd, .events = POLLIN | POLLOUT };
    struct timeval tv = {0};
    struct termios tio;
    struct winsize ws;
    fd_set readfds;
    char buf[8];
    int rc;

    rc = setsid();
    DEVSHELL_CMD_ASSERT(rc == getpid());

    /* The file opened before setsid() is still the same terminal */
    rc = write(fd, msg, sizeof(msg) - 1);
    DEVSHELL_CMD_ASSERT(rc == sizeof(msg) - 1);

    rc = ioctl(fd, TCGETS, &tio);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = ioctl(fd, TIOCGWINSZ, &ws);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = poll(&pfd, 1, 0);
    DEVSHELL_CMD_ASSERT(rc == 1 && pfd.revents == POLLOUT);

    FD_ZERO(&readfds);
    FD_SET(fd, &readfds);
    rc = select(fd + 1, &readfds, NULL, NULL, &tv);
    DEVSHELL_CMD_ASSERT(rc == 0);

    /* It can be read too, but there is nothing to read */
    rc = fcntl(fd, F_SETFL, O_NONBLOCK);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = read(fd, buf, sizeof(buf));
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EAGAIN);

    /* But there is no terminal to open now */
    if (running_on_tilck() || !strcmp(path, "/dev/tty")) {
        rc = open(path, O_RDWR);
        DEVSHELL_CMD_ASSERT(rc == -1 && errno == ENXIO);
    }

    exit(0);
}

/*
 * Test the use of /dev/tty and of /dev/console, which on Tilck is another name
 * for it, by a process that has lost its controlling terminal.
 */
int cmd_tty_setsid(int argc, char **argv)
{
    static const char *const paths[] = { "/dev/tty", "/dev/console" };
    int fd, pid, rc, wstatus;

    for (int i = 0; i < ARRAY_SIZE(paths); i++) {

        fd = open(paths[i], O_RDWR);

        if (fd < 0 && !running_on_tilck()) {
            printf("%s: %s, skip\n", paths[i], strerror(errno));
            continue;
        }

        DEVSHELL_CMD_ASSERT(fd >= 0);
        pid = fork();
        DEVSHELL_CMD_ASSERT(pid >= 0);

        if (!pid)
            tty_setsid_child(paths[i], fd);

        rc = waitpid(pid, &wstatus, 0);
        DEVSHELL_CMD_ASSERT(rc == pid);
        DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
        close(fd);
    }

    return 0;
}

/*
 * Test that a session leader that takes a terminal (TIOCSCTTY) has its group in
 * the foreground there, and can read right away: here, it finds nothing. The
 * terminal is the second serial port, as nobody uses it.
 */
int cmd_tty_sctty(int argc, char **argv)
{
    const char *const path = "/dev/ttyS1";
    int fd, pid, pgid, rc, wstatus;
    char c;

    fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);

    if (fd < 0) {
        printf("No terminal %s: skipping the test\n", path);
        return 0;
    }

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        rc = setsid();
        DEVSHELL_CMD_ASSERT(rc == getpid());

        rc = tcgetpgrp(fd);
        DEVSHELL_CMD_ASSERT(rc == -1 && errno == ENOTTY);
        rc = ioctl(fd, TIOCSCTTY, 0);
        DEVSHELL_CMD_ASSERT(rc == 0);

        pgid = tcgetpgrp(fd);
        rc = read(fd, &c, 1);
        printf("group: %d, expected: %d\n", pgid, getpid());
        printf("read: %d, errno: %d, expected: %d\n", rc, errno, EAGAIN);

        DEVSHELL_CMD_ASSERT(pgid == getpid());
        DEVSHELL_CMD_ASSERT(rc == -1 && errno == EAGAIN);
        exit(0);
    }

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
    close(fd);
    return 0;
}

/* Is the controlling terminal of this process the first serial port? */
static bool is_ctty_serial(void)
{
    const int fd = open("/dev/ttyS0", O_RDWR | O_NOCTTY);
    bool res;

    if (fd < 0)
        return false;

    /* Only a process that has the terminal as its own gets the group */
    res = tcgetpgrp(fd) >= 0;
    close(fd);
    return res;
}

/*
 * Test who can read a terminal: a process that belongs to it (the terminal is
 * its controlling one) only if its group is the foreground one, and any other
 * process that has a handle. The expected values are the ones of Linux for a
 * process that ignores SIGTTIN. A read() that is allowed finds nothing to read.
 */
int cmd_tty_read(int argc, char **argv)
{
    static const struct {
        const char *who;
        bool background;     /* in a group that is not the foreground one */
        bool no_ctty;        /* the process gave up the terminal */
        int err;
    } cases[] = {
        { "foreground group",              false, false, EAGAIN },
        { "foreground group, no terminal", false, true,  EAGAIN },
        { "background group",              true,  false, EIO    },
        { "background group, no terminal", true,  true,  EAGAIN },
    };

    /* On Tilck, a serial terminal can be read by the background groups too */
    const bool no_job_control = running_on_tilck() && is_ctty_serial();
    int fd, pid, rc, wstatus;
    pid_t saved_pgid;
    bool failed = false;
    char c;

    signal(SIGTTIN, SIG_IGN);
    signal(SIGTTOU, SIG_IGN);

    fd = open("/dev/tty", O_RDWR | O_NONBLOCK);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    saved_pgid = tcgetpgrp(fd);
    DEVSHELL_CMD_ASSERT(saved_pgid > 0);
    rc = tcsetpgrp(fd, getpgid(0));
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {

        const int err = no_job_control ? EAGAIN : cases[i].err;
        pid = fork();
        DEVSHELL_CMD_ASSERT(pid >= 0);

        if (!pid) {

            if (cases[i].background && setpgid(0, 0) < 0)
                exit(0);

            if (cases[i].no_ctty && ioctl(fd, TIOCNOTTY) < 0)
                exit(0);

            rc = read(fd, &c, 1);
            exit(rc < 0 ? errno : 0);
        }

        rc = waitpid(pid, &wstatus, 0);
        DEVSHELL_CMD_ASSERT(rc == pid);
        DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus));
        printf("    %s: errno: %d, expected: %d\n",
               cases[i].who, WEXITSTATUS(wstatus), err);

        failed = failed || WEXITSTATUS(wstatus) != err;
    }

    /*
     * Give the terminal back to the group that had it. Ours ends with us, and
     * whoever reads the terminal after that, as the shell that runs the next
     * test, would be in the background.
     */
    rc = tcsetpgrp(fd, saved_pgid);
    DEVSHELL_CMD_ASSERT(rc == 0);
    close(fd);
    return failed;
}

/* Test that KDGKBTYPE writes just a char: what is around it must not change */
int cmd_tty_kbtype(int argc, char **argv)
{
    static const char expected[] = { 77, 77, 77, 77, KB_101, 77, 77, 77, 77 };
    char buf[sizeof(expected)];
    int fd, rc;

    memset(buf, 77, sizeof(buf));
    fd = open("/dev/tty", O_RDWR);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    rc = ioctl(fd, KDGKBTYPE, &buf[4]);

    if (rc < 0 && errno == ENOTTY && !running_on_tilck()) {
        printf("The terminal is not a Linux console: skip\n");
        close(fd);
        return 0;
    }

    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int i = 0; i < ARRAY_SIZE(buf); i++)
        printf("%d ", buf[i]);

    printf("\n");
    DEVSHELL_CMD_ASSERT(!memcmp(buf, expected, sizeof(buf)));
    close(fd);
    return 0;
}

static struct dp_task_info dp_tasks[256];

/* Gets the list of the tasks, as the debug panel does. Returns their number */
static int get_dp_tasks(void)
{
    const int n = syscall(TILCK_CMD_SYSCALL, TILCK_CMD_DP_GET_TASKS,
                          (long)dp_tasks, (long)ARRAY_SIZE(dp_tasks));

    DEVSHELL_CMD_ASSERT(n > 0);
    return n;
}

/* The entry of a process in the list of the tasks */
static struct dp_task_info get_dp_task_info(int pid)
{
    const int n = get_dp_tasks();
    int i;

    for (i = 0; i < n; i++) {
        if (dp_tasks[i].pid == pid)
            break;
    }

    DEVSHELL_CMD_ASSERT(i < n);
    printf("pid: %d, sid: %d, tty: %d\n",
           pid, dp_tasks[i].sid, dp_tasks[i].tty);

    return dp_tasks[i];
}

/*
 * Test that the tasks can be listed, as the debug panel does, while a process
 * has no controlling terminal: its tty is 0, a number that no terminal has. A
 * kernel thread never has one.
 */
int cmd_tty_dp_tasks(int argc, char **argv)
{
    struct dp_task_info parent, child;
    int pid, rc, n, fds[2];
    int kthreads = 0, kthreads_with_tty = 0;
    char c = 0;

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    rc = pipe(fds);
    DEVSHELL_CMD_ASSERT(rc == 0);
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        rc = setsid();
        DEVSHELL_CMD_ASSERT(rc == getpid());
        rc = write(fds[1], &c, 1);
        DEVSHELL_CMD_ASSERT(rc == 1);

        while (true)
            pause();
    }

    /* Wait for the child to have no terminal, or to fail */
    close(fds[1]);
    rc = read(fds[0], &c, 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
    close(fds[0]);

    parent = get_dp_task_info(getpid());
    child = get_dp_task_info(pid);
    n = get_dp_tasks();

    for (int i = 0; i < n; i++) {

        if (!dp_tasks[i].is_kthread)
            continue;

        printf("%s: tty: %d\n", dp_tasks[i].name, dp_tasks[i].tty);
        kthreads++;
        kthreads_with_tty += dp_tasks[i].tty != 0;
    }

    kill(pid, SIGKILL);
    rc = waitpid(pid, NULL, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);

    DEVSHELL_CMD_ASSERT(parent.tty > 0);
    DEVSHELL_CMD_ASSERT(child.sid == pid);
    DEVSHELL_CMD_ASSERT(child.tty == 0);
    DEVSHELL_CMD_ASSERT(kthreads > 0);
    DEVSHELL_CMD_ASSERT(kthreads_with_tty == 0);
    return 0;
}

/*
 * Test that the debug panel says that the console is on the framebuffer, and
 * gives its details, only when it is there. The console is on the screen if
 * there is a tty1, and the framebuffer is there if there is an fb0. A machine
 * with a framebuffer can have the console on the serial port: the test runner
 * does not do that (its QEMU has no display), a run with -sercon does.
 */
int cmd_tty_dp_fb(int argc, char **argv)
{
    const bool has_fb = !access("/dev/fb0", F_OK);
    const bool on_fb = has_fb && !access("/dev/tty1", F_OK);
    struct dp_runtime_info ri = {0};
    int rc;

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    rc = syscall(TILCK_CMD_SYSCALL, TILCK_CMD_DP_GET_RUNTIME_INFO, (long)&ri);
    DEVSHELL_CMD_ASSERT(rc == 0);

    printf("framebuffer: %d, console on it: %d\n", has_fb, on_fb);
    printf("use_framebuffer: %u, screen: %u x %u x %u, font: %u x %u\n",
           ri.use_framebuffer, ri.fb_res_x, ri.fb_res_y, ri.fb_bpp,
           ri.fb_font_w, ri.fb_font_h);

    DEVSHELL_CMD_ASSERT(ri.use_framebuffer == on_fb);
    DEVSHELL_CMD_ASSERT((ri.fb_res_x && ri.fb_res_y && ri.fb_bpp) == on_fb);
    DEVSHELL_CMD_ASSERT((ri.fb_font_w && ri.fb_font_h) == on_fb);
    return 0;
}

/* What a program that wants to read the keys themselves does */
static void tty_rawkill_set_raw(int fd)
{
    struct termios tio;
    int rc;

    rc = ioctl(fd, KDSKBMODE, K_MEDIUMRAW);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = tcgetattr(fd, &tio);
    DEVSHELL_CMD_ASSERT(rc == 0);

    tio.c_lflag &= ~(ICANON | ECHO | ISIG);
    rc = tcsetattr(fd, TCSANOW, &tio);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

/*
 * When a signal kills a process that has put its terminal in medium raw mode,
 * the kernel puts the terminal back in order, or nobody could use its keyboard
 * any more. That's the terminal where the process set the mode, even if the
 * process has no controlling terminal when it dies; and it's only the doing of
 * that process, not of its children. Only on Tilck: on Linux, the terminal
 * stays in medium raw mode in all the cases.
 */
int cmd_tty_rawkill(int argc, char **argv)
{
    static const struct {
        bool by_child;       /* the child sets the mode, and not its parent */
        bool new_session;    /* the child calls setsid() before it dies */
        bool raw;            /* the terminal is in raw mode after that */
    } cases[] = {
        { true,  false, false },
        { true,  true,  false },
        { false, false, true  },
        { false, true,  true  },
    };

    struct termios saved, tio;
    int fd, pid, rc, wstatus, mode;
    bool raw, cooked, failed = false;

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    fd = open("/dev/tty", O_RDWR);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    rc = tcgetattr(fd, &saved);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {

        printf("    set by the child: %d, new session: %d, raw: ",
               cases[i].by_child, cases[i].new_session);
        fflush(stdout);

        if (!cases[i].by_child)
            tty_rawkill_set_raw(fd);

        if (!(pid = fork())) {

            if (cases[i].by_child)
                tty_rawkill_set_raw(fd);

            if (cases[i].new_session && setsid() < 0)
                exit(1);

            raise(SIGKILL);
        }

        DEVSHELL_CMD_ASSERT(pid > 0);
        rc = waitpid(pid, &wstatus, 0);
        DEVSHELL_CMD_ASSERT(rc == pid);

        rc = ioctl(fd, KDGKBMODE, &mode);
        DEVSHELL_CMD_ASSERT(rc == 0);
        rc = tcgetattr(fd, &tio);
        DEVSHELL_CMD_ASSERT(rc == 0);

        /* Leave the terminal as it was, before any check that can fail */
        rc = ioctl(fd, KDSKBMODE, K_XLATE);
        DEVSHELL_CMD_ASSERT(rc == 0);
        rc = tcsetattr(fd, TCSANOW, &saved);
        DEVSHELL_CMD_ASSERT(rc == 0);

        raw = mode == K_MEDIUMRAW && !(tio.c_lflag & (ICANON | ECHO | ISIG));
        cooked = mode == K_XLATE && (tio.c_lflag & ICANON);
        printf("%d, expected: %d\n", raw, cases[i].raw);

        DEVSHELL_CMD_ASSERT(WIFSIGNALED(wstatus));
        DEVSHELL_CMD_ASSERT(WTERMSIG(wstatus) == SIGKILL);
        failed = failed || !(cases[i].raw ? raw : cooked);
    }

    close(fd);
    return failed;
}
