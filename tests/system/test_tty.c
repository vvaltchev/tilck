/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_debug.h>

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <time.h>
#include <termios.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/mman.h>
#include <linux/kd.h>
#include <linux/fb.h>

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
               cases[i].who, WEXITSTATUS(wstatus), cases[i].err);

        failed = failed || WEXITSTATUS(wstatus) != cases[i].err;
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

/*
 * How long a process that sleeps can take to go on, when it has a reason for
 * that: it should be woken up at once. That's for the best of some rounds, as
 * any of them can take longer on a machine with a lot to do.
 */
#define TTY_WAKEUP_MAX_MS                                 100
#define TTY_WAKEUP_ROUNDS                                   5

/* The time of something that does not happen */
#define TTY_WAKEUP_NEVER                             999999l

static long tty_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void tty_sigttin_handler(int sig)
{
    /* do nothing */
}

/* Starts a process that reads `fd`, in the group `pgid` (0: one of its own) */
static int tty_sigttin_start_reader(int fd, int pgid)
{
    int pid, rc;
    char c;

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        if (setpgid(0, pgid) < 0)
            exit(0);

        rc = read(fd, &c, 1);
        exit(rc < 0 ? errno : 0);
    }

    /* As the child does: the caller needs the group right away */
    setpgid(pid, pgid);
    return pid;
}

static void tty_sigttin_wait_stop(const char *who, int pid, int sig)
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

static void tty_sigttin_wait_exit(const char *who, int pid, int err)
{
    int rc, wstatus;

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus));
    printf("    %s: errno: %d, expected: %d\n",
           who, WEXITSTATUS(wstatus), err);

    DEVSHELL_CMD_ASSERT(WEXITSTATUS(wstatus) == err);
}

static void tty_sigttin_kill(int pid)
{
    int rc, wstatus;

    kill(pid, SIGKILL);
    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFSIGNALED(wstatus) && WTERMSIG(wstatus) == SIGKILL);
}

/*
 * A reader that waits for input in the foreground is stopped, and it's in the
 * background when it's continued: SIGTTIN has to stop it. Returns how long that
 * took, since SIGCONT. `other` leads the group of the reader.
 */
static long tty_sigttin_move_to_background(int fd, int other)
{
    long start_ms;
    int pid, rc;

    rc = tcsetpgrp(fd, other);
    DEVSHELL_CMD_ASSERT(rc == 0);
    pid = tty_sigttin_start_reader(fd, other);
    usleep(50 * 1000);
    kill(pid, SIGSTOP);
    tty_sigttin_wait_stop("waiting for input", pid, SIGSTOP);

    rc = tcsetpgrp(fd, getpgid(0));
    DEVSHELL_CMD_ASSERT(rc == 0);
    start_ms = tty_now_ms();
    kill(pid, SIGCONT);
    tty_sigttin_wait_stop("moved to the background", pid, SIGTTIN);
    tty_sigttin_kill(pid);
    return tty_now_ms() - start_ms;
}

/* The parent of the reader dies: nobody would continue it, if it stopped */
static void tty_sigttin_orphaned(int fd)
{
    int pipefd[2];
    int pid, ppid, rc, err;
    char c;

    rc = pipe(pipefd);
    DEVSHELL_CMD_ASSERT(rc == 0);

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        setpgid(0, 0);
        ppid = getpid();

        if (fork())
            exit(0);

        while (getppid() == ppid)
            usleep(1000);

        rc = read(fd, &c, 1);
        err = rc < 0 ? errno : 0;
        rc = write(pipefd[1], &err, sizeof(err));
        exit(rc != sizeof(err));
    }

    rc = waitpid(pid, NULL, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    rc = read(pipefd[0], &err, sizeof(err));
    DEVSHELL_CMD_ASSERT(rc == sizeof(err));
    printf("    orphaned group: errno: %d, expected: %d\n", err, EIO);
    DEVSHELL_CMD_ASSERT(err == EIO);
    close(pipefd[0]);
    close(pipefd[1]);
}

/*
 * Test what happens to a process that reads its terminal from the background:
 * SIGTTIN stops it, with its whole group, until it's continued in the
 * foreground. If it handles the signal, read() is interrupted. If it blocks the
 * signal or its group is orphaned, read() fails. See tty_read for the rest.
 */
int cmd_tty_sigttin(int argc, char **argv)
{
    const struct sigaction act = { .sa_handler = &tty_sigttin_handler };
    int fd, fd_nb, rc, pid, other;
    long best_ms = TTY_WAKEUP_NEVER;
    pid_t saved_pgid;
    sigset_t set;

    signal(SIGTTOU, SIG_IGN);
    fd = open("/dev/tty", O_RDWR);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    fd_nb = open("/dev/tty", O_RDWR | O_NONBLOCK);
    DEVSHELL_CMD_ASSERT(fd_nb >= 0);
    saved_pgid = tcgetpgrp(fd);
    DEVSHELL_CMD_ASSERT(saved_pgid > 0);
    rc = tcsetpgrp(fd, getpgid(0));
    DEVSHELL_CMD_ASSERT(rc == 0);

    /* A group in the background: `other` does not even use the terminal */
    other = fork();
    DEVSHELL_CMD_ASSERT(other >= 0);

    while (!other)
        pause();

    rc = setpgid(other, other);
    DEVSHELL_CMD_ASSERT(rc == 0);
    pid = tty_sigttin_start_reader(fd_nb, other);
    tty_sigttin_wait_stop("reader", pid, SIGTTIN);
    tty_sigttin_wait_stop("the other in its group", other, SIGTTIN);

    kill(pid, SIGCONT);
    tty_sigttin_wait_stop("continued in the background", pid, SIGTTIN);

    rc = tcsetpgrp(fd, other);
    DEVSHELL_CMD_ASSERT(rc == 0);
    kill(pid, SIGCONT);
    tty_sigttin_wait_exit("continued in the foreground", pid, EAGAIN);

    for (int i = 0; i < TTY_WAKEUP_ROUNDS; i++)
        best_ms = MIN(best_ms, tty_sigttin_move_to_background(fd, other));

    printf("    the best time: %ld ms, max: %d\n", best_ms, TTY_WAKEUP_MAX_MS);
    DEVSHELL_CMD_ASSERT(best_ms <= TTY_WAKEUP_MAX_MS);
    tty_sigttin_kill(other);

    /* The cases where the reader does not stop */
    sigaction(SIGTTIN, &act, NULL);
    pid = tty_sigttin_start_reader(fd, 0);
    tty_sigttin_wait_exit("handled", pid, EINTR);
    signal(SIGTTIN, SIG_DFL);

    sigemptyset(&set);
    sigaddset(&set, SIGTTIN);
    sigprocmask(SIG_BLOCK, &set, NULL);
    pid = tty_sigttin_start_reader(fd, 0);
    tty_sigttin_wait_exit("blocked", pid, EIO);
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    tty_sigttin_orphaned(fd);

    /* See the end of cmd_tty_read() */
    rc = tcsetpgrp(fd, saved_pgid);
    DEVSHELL_CMD_ASSERT(rc == 0);
    close(fd_nb);
    close(fd);
    return 0;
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

/*
 * Test that root can set the keyboard mode of any terminal, and not only of its
 * controlling one. Here that's a terminal with no program that reads the keys.
 */
int cmd_tty_kbmode(int argc, char **argv)
{
    const char *path = "/dev/tty2";
    int fd, rc, pid, wstatus;
    int saved_mode, mode = -1;

    if ((fd = open(path, O_RDWR | O_NOCTTY)) < 0) {
        path = "/dev/ttyS1";                /* the console is a serial port */
        fd = open(path, O_RDWR | O_NOCTTY);
    }

    if (fd < 0) {
        printf("There is just one terminal: skipping the test\n");
        return 0;
    }

    rc = ioctl(fd, KDGKBMODE, &saved_mode);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int no_ctty = 0; no_ctty <= 1; no_ctty++) {

        pid = fork();
        DEVSHELL_CMD_ASSERT(pid >= 0);

        if (!pid) {

            if (no_ctty && setsid() < 0)
                exit(255);

            rc = ioctl(fd, KDSKBMODE, K_MEDIUMRAW);
            exit(rc < 0 ? errno : 0);
        }

        rc = waitpid(pid, &wstatus, 0);
        DEVSHELL_CMD_ASSERT(rc == pid);
        rc = ioctl(fd, KDGKBMODE, &mode);
        DEVSHELL_CMD_ASSERT(rc == 0);

        printf("%s, process with %s controlling terminal: "
               "errno: %d, mode: %d, expected: %d\n",
               path, no_ctty ? "no" : "another",
               WEXITSTATUS(wstatus), mode, K_MEDIUMRAW);

        DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
        DEVSHELL_CMD_ASSERT(mode == K_MEDIUMRAW);

        rc = ioctl(fd, KDSKBMODE, saved_mode);
        DEVSHELL_CMD_ASSERT(rc == 0);
        rc = ioctl(fd, KDGKBMODE, &mode);
        DEVSHELL_CMD_ASSERT(rc == 0 && mode == saved_mode);
    }

    close(fd);
    return 0;
}

static void tty_kbflush_set_raw(int fd)
{
    struct termios tio;
    int rc;

    rc = tcgetattr(fd, &tio);
    DEVSHELL_CMD_ASSERT(rc == 0);

    tio.c_lflag &= ~(ICANON | ECHO);
    rc = tcsetattr(fd, TCSANOW, &tio);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

/*
 * Put something in the input of a terminal in raw mode, without a keyboard: the
 * console answers to this request (DSR) as if somebody typed the answer.
 * Returns false if the terminal does not do that, as the serial ones.
 */
static bool tty_kbflush_make_input(int fd)
{
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    int rc;

    rc = write(fd, "\033[5n", 4);
    DEVSHELL_CMD_ASSERT(rc == 4);
    return poll(&pfd, 1, 200) == 1;
}

static bool tty_kbflush_check(const char *what, int fd)
{
    char buf[16];
    const int rc = read(fd, buf, sizeof(buf));

    printf("%s: unread: %d, expected: 0\n", what, MAX(rc, 0));
    return rc < 0 && errno == EAGAIN;
}

/*
 * Test that the input that nobody has read is lost when the keyboard mode of a
 * terminal changes: the scancodes of the medium raw mode are not characters.
 * On Tilck, that happens also when the kernel puts in order the terminal of a
 * killed process: see tty_rawkill. It runs only on a video terminal, as in the
 * interactive test `tty`: the serial ones have no keyboard.
 */
int cmd_tty_kbflush(int argc, char **argv)
{
    int fd, pid, rc, saved_mode;
    struct termios saved;
    pid_t saved_pgid;
    bool ok = true;

    signal(SIGTTOU, SIG_IGN);
    fd = open("/dev/tty", O_RDWR | O_NONBLOCK);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    rc = tcgetattr(fd, &saved);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = ioctl(fd, KDGKBMODE, &saved_mode);
    DEVSHELL_CMD_ASSERT(rc == 0);
    saved_pgid = tcgetpgrp(fd);
    DEVSHELL_CMD_ASSERT(saved_pgid > 0);

    rc = tcsetpgrp(fd, getpgid(0));
    DEVSHELL_CMD_ASSERT(rc == 0);
    tty_kbflush_set_raw(fd);

    if (!tty_kbflush_make_input(fd)) {
        printf("Not a video terminal: skipping the test\n");
        goto out;
    }

    ioctl(fd, KDSKBMODE, K_MEDIUMRAW);
    ok &= tty_kbflush_check("to medium raw", fd);

    tty_kbflush_make_input(fd);
    ioctl(fd, KDSKBMODE, saved_mode);
    ok &= tty_kbflush_check("back from medium raw", fd);

    if (running_on_tilck()) {

        if (!(pid = fork())) {
            ioctl(fd, KDSKBMODE, K_MEDIUMRAW);
            tty_kbflush_make_input(fd);
            raise(SIGKILL);
        }

        DEVSHELL_CMD_ASSERT(pid > 0);
        rc = waitpid(pid, NULL, 0);
        DEVSHELL_CMD_ASSERT(rc == pid);

        tty_kbflush_set_raw(fd); /* the kernel has reset the termios too */
        ok &= tty_kbflush_check("killed in medium raw", fd);
    }

out:
    /* Leave the terminal as it was, before failing */
    tcsetattr(fd, TCSAFLUSH, &saved);
    rc = tcsetpgrp(fd, saved_pgid);
    DEVSHELL_CMD_ASSERT(rc == 0);
    close(fd);
    DEVSHELL_CMD_ASSERT(ok);
    return 0;
}

static struct termios tty_unread_saved_tio;
static pid_t tty_unread_saved_pgid;

/*
 * Makes the terminal give a line without a keyboard: the answer to a request is
 * "\033[0n", as in tty_kbflush_make_input(), and here an 'n' is the end of a
 * line. Returns false if the terminal does not answer, as the serial ones: then
 * there is no test to do. Otherwise, there is a line to read.
 */
static bool tty_unread_begin(int fd, struct termios *tio)
{
    int rc;

    signal(SIGTTOU, SIG_IGN);
    rc = tcgetattr(fd, &tty_unread_saved_tio);
    DEVSHELL_CMD_ASSERT(rc == 0);
    tty_unread_saved_pgid = tcgetpgrp(fd);
    DEVSHELL_CMD_ASSERT(tty_unread_saved_pgid > 0);
    rc = tcsetpgrp(fd, getpgid(0));
    DEVSHELL_CMD_ASSERT(rc == 0);

    *tio = tty_unread_saved_tio;
    tio->c_lflag &= ~ECHO;
    tio->c_lflag |= ICANON;
    tio->c_cc[VEOL] = 'n';
    rc = tcsetattr(fd, TCSAFLUSH, tio);
    DEVSHELL_CMD_ASSERT(rc == 0);

    if (tty_kbflush_make_input(fd))
        return true;

    printf("Not a video terminal: skipping the test\n");
    return false;
}

/* Leaves the terminal as it was: to be called before failing */
static void tty_unread_end(int fd)
{
    int rc;

    tcsetattr(fd, TCSAFLUSH, &tty_unread_saved_tio);
    rc = tcsetpgrp(fd, tty_unread_saved_pgid);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

/* With a '^' for the escape character: the terminal must not see a request */
static void tty_unread_print(const char *str)
{
    putchar('\'');

    for (const char *p = str; *p; p++)
        putchar(*p == '\033' ? '^' : *p);

    putchar('\'');
}

static bool
tty_unread_compare(const char *what, const char *buf, const char *expected)
{
    printf("    %s: ", what);
    tty_unread_print(buf);
    printf(", expected: ");
    tty_unread_print(expected);
    printf("\n");
    return !strcmp(buf, expected);
}

/* Reads up to `n` bytes, with a non-blocking handle. "" is for nothing there */
static bool
tty_unread_check(const char *what, int fd, size_t n, const char *expected)
{
    char buf[16] = {0};
    const int rc = read(fd, buf, n);
    const bool ok = rc > 0 || (rc < 0 && errno == EAGAIN);

    return tty_unread_compare(what, buf, expected) && ok;
}

/* Makes a line, and reads the first two of its four characters */
static bool tty_unread_make_rest(int fd)
{
    return tty_kbflush_make_input(fd) &&
           tty_unread_check("first part", fd, 2, "\033[");
}

/*
 * Test who gets the rest of a line that a program has read in part. It is of
 * the terminal, and not of the handle: it's for the next read of anybody, and
 * a flush discards it. The expected values are the ones of Linux, measured with
 * a pseudo terminal. As tty_kbflush, it runs only on a video terminal.
 */
int cmd_tty_unread(int argc, char **argv)
{
    struct termios tio, raw, no_eol, eof;
    int fd, fd2, pid, rc, wstatus;
    char buf[16] = {0};
    bool ok = true;

    fd = open("/dev/tty", O_RDWR | O_NONBLOCK);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    fd2 = open("/dev/tty", O_RDWR | O_NONBLOCK);
    DEVSHELL_CMD_ASSERT(fd2 >= 0);

    if (!tty_unread_begin(fd, &tio))
        goto out;

    raw = tio;
    raw.c_lflag &= ~ICANON;

    printf("TCSANOW, and TCSAFLUSH\n");
    ok &= tty_unread_check("first part", fd, 2, "\033[");
    tcsetattr(fd, TCSANOW, &tio);
    ok &= tty_unread_check("after TCSANOW", fd, 1, "0");
    tcsetattr(fd, TCSAFLUSH, &tio);
    ok &= tty_unread_check("after TCSAFLUSH", fd, 10, "");

    printf("Raw mode, and back\n");
    ok &= tty_unread_make_rest(fd);
    tcsetattr(fd, TCSANOW, &raw);
    tcsetattr(fd, TCSANOW, &tio);
    ok &= tty_unread_check("the rest", fd, 10, "0n");

    printf("A line with no end, and a switch of ICANON\n");
    no_eol = tio;
    no_eol.c_cc[VEOL] = 0;
    tcsetattr(fd, TCSANOW, &no_eol);
    rc = write(fd, "\033[5n", 4);
    ok &= tty_unread_check("before the switch", fd, 10, "") && rc == 4;
    tcsetattr(fd, TCSANOW, &raw);
    tcsetattr(fd, TCSANOW, &no_eol);
    ok &= tty_unread_check("off and on again", fd, 10, "\033[0n");
    tcsetattr(fd, TCSANOW, &raw);
    ok &= tty_kbflush_make_input(fd);
    tcsetattr(fd, TCSANOW, &no_eol);
    ok &= tty_unread_check("typed without it", fd, 10, "\033[0n");
    ok &= tty_unread_check("nothing else", fd, 10, "");
    tcsetattr(fd, TCSANOW, &tio);

    printf("Two lines, and a switch of ICANON\n");
    ok &= tty_kbflush_make_input(fd);
    ok &= tty_kbflush_make_input(fd);
    tcsetattr(fd, TCSANOW, &raw);
    tcsetattr(fd, TCSANOW, &tio);
    ok &= tty_unread_check("one line", fd, 10, "\033[0n\033[0n");

    printf("An end of file, read without ICANON\n");
    eof = no_eol;
    eof.c_cc[VEOF] = 'n';
    tcsetattr(fd, TCSANOW, &eof);
    ok &= tty_kbflush_make_input(fd);
    raw.c_cc[VMIN] = 4;
    tcsetattr(fd, TCSANOW, &raw);
    rc = read(fd, buf, sizeof(buf));
    printf("    rc: %d, expected: 4, the last byte: %d, expected: 0\n",
           rc, buf[3]);
    ok &= rc == 4 && !memcmp(buf, "\033[0", 4);
    tcsetattr(fd, TCSANOW, &tio);

    printf("Two handles\n");
    ok &= tty_unread_make_rest(fd);
    ok &= tty_unread_check("the other one", fd2, 1, "0");
    ok &= tty_unread_check("the first one", fd, 10, "n");
    ok &= tty_unread_check("the other one", fd2, 10, "");

    printf("A child\n");
    ok &= tty_unread_make_rest(fd);
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid)
        exit(!tty_unread_check("child", fd, 1, "0"));

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    ok &= WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0;
    ok &= tty_unread_check("parent", fd, 10, "n");
    ok &= tty_unread_check("parent", fd, 10, "");

out:
    tty_unread_end(fd);
    close(fd2);
    close(fd);
    DEVSHELL_CMD_ASSERT(ok);
    return 0;
}

static bool tty_poll_is_ready(int fd, bool use_select)
{
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    struct timeval tv = {0};
    fd_set readfds;

    if (!use_select)
        return poll(&pfd, 1, 0) == 1;

    FD_ZERO(&readfds);
    FD_SET(fd, &readfds);
    return select(fd + 1, &readfds, NULL, NULL, &tv) == 1;
}

/* Reads up to `n` bytes, one by one, as long as there is something to read */
static bool
tty_poll_check(const char *who, int fd, bool sel, int n, const char *expected)
{
    char buf[16] = {0};

    for (int i = 0; i < n && tty_poll_is_ready(fd, sel); i++) {
        if (read(fd, &buf[i], 1) != 1)
            break;
    }

    return tty_unread_compare(who, buf, expected);
}

/*
 * Test that poll() and select() see what is left of a line, for a program that
 * calls one of them before each read() of just one byte, as the `read` of a
 * shell does. The handles are blocking: with the wrong answer, that program
 * waits forever. The expected values are the ones of Linux, measured with a
 * pseudo terminal. As tty_kbflush, it runs only on a video terminal.
 */
int cmd_tty_poll(int argc, char **argv)
{
    static const char line[] = "\033[0n";
    struct termios tio;
    int fd, fd2, pid, rc, wstatus;
    bool ok = true;

    fd = open("/dev/tty", O_RDWR);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    fd2 = open("/dev/tty", O_RDWR);
    DEVSHELL_CMD_ASSERT(fd2 >= 0);

    if (!tty_unread_begin(fd, &tio))
        goto out;

    ok &= tty_poll_check("a line", fd, false, 10, line);

    for (int sel = 0; sel <= 1; sel++) {

        printf("%s\n", sel ? "select()" : "poll()");
        ok &= tty_kbflush_make_input(fd);
        ok &= tty_poll_check("a line", fd, sel, 10, line);

        ok &= tty_kbflush_make_input(fd);
        ok &= tty_kbflush_make_input(fd);
        ok &= tty_poll_check("two lines", fd, sel, 10, "\033[0n\033[0n");

        ok &= tty_kbflush_make_input(fd);
        ok &= tty_poll_check("handle 1", fd, sel, 2, "\033[");
        ok &= tty_poll_check("handle 2", fd2, sel, 1, "0");
        ok &= tty_poll_check("handle 1", fd, sel, 10, "n");

        ok &= tty_kbflush_make_input(fd);
        ok &= tty_poll_check("parent", fd, sel, 2, "\033[");
        pid = fork();
        DEVSHELL_CMD_ASSERT(pid >= 0);

        if (!pid)
            exit(!tty_poll_check("child", fd, sel, 1, "0"));

        rc = waitpid(pid, &wstatus, 0);
        DEVSHELL_CMD_ASSERT(rc == pid);
        ok &= WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0;
        ok &= tty_poll_check("parent", fd, sel, 10, "n");
        ok &= !tty_poll_is_ready(fd, sel) && !tty_poll_is_ready(fd2, sel);
    }

out:
    tty_unread_end(fd);
    close(fd2);
    close(fd);
    DEVSHELL_CMD_ASSERT(ok);
    return 0;
}

/*
 * A blocking read(), by another process, that has to wait: the input is just
 * `requests` answers of the terminal, 4 bytes each. Then the termios become the
 * ones in `after`, and it still has to wait. One more answer ends it, and it
 * must have got `expected`.
 */
static bool
tty_vmin_waiting_read(const char *what,
                      int fd,
                      const struct termios *before,
                      int requests,
                      const struct termios *after,
                      const char *expected)
{
    struct pollfd pfd = { .events = POLLIN };
    char buf[16] = {0};
    bool waits, returned;
    int pid, rc, fds[2];

    tcsetattr(fd, TCSAFLUSH, before);

    for (int i = 0; i < requests; i++) {
        rc = write(fd, "\033[5n", 4);
        DEVSHELL_CMD_ASSERT(rc == 4);
    }

    rc = pipe(fds);
    DEVSHELL_CMD_ASSERT(rc == 0);
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        rc = read(fd, buf, sizeof(buf) - 1);
        exit(write(fds[1], buf, sizeof(buf)) != sizeof(buf));
    }

    usleep(20 * 1000);
    tcsetattr(fd, TCSANOW, after);
    pfd.fd = fds[0];
    waits = poll(&pfd, 1, 100) == 0;

    rc = write(fd, "\033[5n", 4);
    DEVSHELL_CMD_ASSERT(rc == 4);
    returned = poll(&pfd, 1, 2000) == 1;

    if (returned) {
        rc = read(fds[0], buf, sizeof(buf));
        DEVSHELL_CMD_ASSERT(rc == sizeof(buf));
    }

    kill(pid, SIGKILL);
    rc = waitpid(pid, NULL, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    close(fds[0]);
    close(fds[1]);

    if (!waits)
        printf("    %s: it does not wait\n", what);

    return tty_unread_compare(what, buf, expected) && waits && returned;
}

/*
 * Test VMIN, without ICANON: what poll() and select() say, how much a read()
 * gets, and that one that waits already does not care about a new VMIN. Without
 * that, a program that waits for a line would find the end of the file, when
 * another one sets VMIN to 0. The expected values are the ones of Linux,
 * measured with a pseudo terminal. As tty_kbflush, it runs only on a video
 * terminal.
 */
int cmd_tty_vmin(int argc, char **argv)
{
    struct termios tio, min0, min1, min5;
    char buf[16] = {0};
    bool ok = true;
    int fd, rc;

    fd = open("/dev/tty", O_RDWR);
    DEVSHELL_CMD_ASSERT(fd >= 0);

    if (!tty_unread_begin(fd, &tio))
        goto out;

    min0 = tio;
    min0.c_lflag &= ~ICANON;
    min1 = min0;
    min5 = min0;
    min0.c_cc[VMIN] = 0;
    min1.c_cc[VMIN] = 1;
    min5.c_cc[VMIN] = 5;

    tcsetattr(fd, TCSAFLUSH, &min0);
    ok &= !tty_poll_is_ready(fd, false) && !tty_poll_is_ready(fd, true);
    rc = read(fd, buf, sizeof(buf));
    printf("VMIN 0, no input: ok: %d, read(): %d, expected: 0\n", ok, rc);
    ok &= rc == 0;

    ok &= tty_kbflush_make_input(fd);
    ok &= tty_poll_is_ready(fd, false) && tty_poll_is_ready(fd, true);
    rc = read(fd, buf, sizeof(buf));
    printf("VMIN 0, 4 bytes: ok: %d, read(): %d, expected: 4\n", ok, rc);
    ok &= rc == 4;

    tcsetattr(fd, TCSAFLUSH, &min5);
    ok &= !tty_kbflush_make_input(fd) && !tty_poll_is_ready(fd, true);
    rc = read(fd, buf, 4);
    printf("VMIN 5, read() of 4: ok: %d, read(): %d, expected: 4\n", ok, rc);
    ok &= rc == 4;

    ok &= !tty_kbflush_make_input(fd);
    ok &= tty_kbflush_make_input(fd);
    rc = read(fd, buf, sizeof(buf));
    printf("VMIN 5, 8 bytes: ok: %d, read(): %d, expected: 8\n", ok, rc);
    ok &= rc == 8;

    printf("A read() that waits, and new termios\n");
    ok &= tty_vmin_waiting_read("VMIN 5, then 1", fd,
                                &min5, 1, &min1, "\033[0n\033[0n");
    ok &= tty_vmin_waiting_read("VMIN 1, then 0", fd,
                                &min1, 0, &min0, "\033[0n");
    ok &= tty_vmin_waiting_read("ICANON, then VMIN 0", fd,
                                &tio, 0, &min0, "\033[0n");
    ok &= tty_vmin_waiting_read("VMIN 1, then ICANON", fd,
                                &min1, 0, &tio, "\033[0n");

out:
    tty_unread_end(fd);
    close(fd);
    DEVSHELL_CMD_ASSERT(ok);
    return 0;
}

/* What a process that waits for a line says, when it gets one */
struct tty_wakeup_msg {
    long when_ms;
    char buf[16];
};

/*
 * Starts a process that waits for a line, and gives it time to be there. The
 * kind is 'r' for one that calls read(), and tells on `out` when it returns and
 * with what, 's' for the same, but it's stopped while it waits, and 'p' for one
 * that calls poll(), and does nothing more.
 */
static int tty_wakeup_start(int fd, int out, char kind)
{
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    struct tty_wakeup_msg msg = {0};
    int pid, rc;

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        if (kind == 'p') {
            poll(&pfd, 1, -1);
            exit(0);
        }

        rc = read(fd, msg.buf, sizeof(msg.buf) - 1);
        msg.when_ms = tty_now_ms();

        if (rc > 0)
            rc = write(out, &msg, sizeof(msg));

        exit(rc != sizeof(msg));
    }

    usleep(20 * 1000);

    if (kind == 's')
        kill(pid, SIGSTOP);

    return pid;
}

/* After how long, since `start_ms`, one of those processes got a line */
static long tty_wakeup_get_line(int in, long start_ms)
{
    struct pollfd pfd = { .fd = in, .events = POLLIN };
    struct tty_wakeup_msg msg;
    int rc;

    if (poll(&pfd, 1, 5000) != 1)
        return TTY_WAKEUP_NEVER;

    rc = read(in, &msg, sizeof(msg));
    DEVSHELL_CMD_ASSERT(rc == sizeof(msg));

    /* The whole line: see tty_unread_begin() */
    return strcmp(msg.buf, "\033[0n")
        ? TTY_WAKEUP_NEVER
        : msg.when_ms - start_ms;
}

/*
 * Starts those processes, in the order of `kinds`, and types a line for each of
 * the 'r' ones. Returns after how long the last one got its line.
 */
static long tty_wakeup_round(int fd, const char *kinds)
{
    const int count = strlen(kinds);
    long start_ms, res = 0;
    int pids[4], fds[2];
    int rc;

    DEVSHELL_CMD_ASSERT(count <= ARRAY_SIZE(pids));
    rc = pipe(fds);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int i = 0; i < count; i++)
        pids[i] = tty_wakeup_start(fd, fds[1], kinds[i]);

    start_ms = tty_now_ms();

    for (int i = 0; i < count; i++) {
        if (kinds[i] == 'r') {
            rc = write(fd, "\033[5n", 4);
            DEVSHELL_CMD_ASSERT(rc == 4);
        }
    }

    for (int i = 0; i < count; i++) {
        if (kinds[i] == 'r')
            res = MAX(res, tty_wakeup_get_line(fds[0], start_ms));
    }

    for (int i = 0; i < count; i++) {
        kill(pids[i], SIGKILL);
        rc = waitpid(pids[i], NULL, 0);
        DEVSHELL_CMD_ASSERT(rc == pids[i]);
    }

    close(fds[0]);
    close(fds[1]);
    return res;
}

/*
 * Test that a process that is blocked in read() gets its line as soon as it has
 * been typed, also when it's not the only one that waits for it: another one is
 * there before it, in poll() or in read(), or stopped. It must get it in all of
 * the rounds: a wake-up that is lost would be so forever. As tty_kbflush, it
 * runs only on a video terminal.
 */
int cmd_tty_wakeup(int argc, char **argv)
{
    static const struct {
        const char *kinds;
        const char *what;
    } cases[] = {
        { "r",   "a reader"                    },
        { "pr",  "a poll(), then a reader"     },
        { "rr",  "two readers, two lines"      },
        { "sr",  "a stopped reader, then one"  },
        { "prr", "a poll(), then two readers"  },
    };

    long ms, best, worst;
    struct termios tio;
    bool ok = true;
    int fd;

    fd = open("/dev/tty", O_RDWR);
    DEVSHELL_CMD_ASSERT(fd >= 0);

    if (!tty_unread_begin(fd, &tio))
        goto out;

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {

        best = TTY_WAKEUP_NEVER;
        worst = 0;

        for (int round = 0; round < TTY_WAKEUP_ROUNDS; round++) {
            tcsetattr(fd, TCSAFLUSH, &tio);
            ms = tty_wakeup_round(fd, cases[i].kinds);
            best = MIN(best, ms);
            worst = MAX(worst, ms);

            if (ms == TTY_WAKEUP_NEVER)
                break;
        }

        printf("    %s: from %ld to %ld ms\n", cases[i].what, best, worst);
        ok = ok && best <= TTY_WAKEUP_MAX_MS && worst < TTY_WAKEUP_NEVER;
    }

out:
    tty_unread_end(fd);
    close(fd);
    DEVSHELL_CMD_ASSERT(ok);
    return 0;
}

/* What a program draws on the screen: a few pixels, in the middle */
#define TTY_FB_PIXELS                                  0x5a

static int tty_fb_fd = -1;
static off_t tty_fb_off;

/* Returns false if the console is not on a framebuffer */
static bool tty_fb_open(void)
{
    struct fb_fix_screeninfo fix;
    struct fb_var_screeninfo var;
    int rc;

    if (access("/dev/tty2", F_OK) < 0)
        return false;

    if ((tty_fb_fd = open("/dev/fb0", O_RDWR)) < 0)
        return false;

    rc = ioctl(tty_fb_fd, FBIOGET_FSCREENINFO, &fix);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = ioctl(tty_fb_fd, FBIOGET_VSCREENINFO, &var);
    DEVSHELL_CMD_ASSERT(rc == 0);

    tty_fb_off = (off_t)fix.line_length * (var.yres / 2) + fix.line_length / 2;
    return true;
}

static void tty_fb_draw(void)
{
    char buf[256];
    int rc;

    memset(buf, TTY_FB_PIXELS, sizeof(buf));
    rc = pwrite(tty_fb_fd, buf, sizeof(buf), tty_fb_off);
    DEVSHELL_CMD_ASSERT(rc == sizeof(buf));
}

/* Did the console draw the screen again, over what tty_fb_draw() left there? */
static bool tty_fb_is_redrawn(void)
{
    char pixels[256], buf[256];
    int rc;

    memset(pixels, TTY_FB_PIXELS, sizeof(pixels));
    rc = pread(tty_fb_fd, buf, sizeof(buf), tty_fb_off);
    DEVSHELL_CMD_ASSERT(rc == sizeof(buf));
    return memcmp(buf, pixels, sizeof(buf)) != 0;
}

/*
 * Test that the console draws a terminal only when it's on the screen and in
 * text mode: here, a hidden terminal goes to graphics mode and back, and the
 * one on the screen is put in graphics mode twice, and then in text mode. In
 * graphics mode, a reset of the terminal (ESC c) does not change that. The
 * hidden one is tty2: the test has to run on another terminal.
 */
int cmd_tty_gfxmode(int argc, char **argv)
{
    bool by_hidden, in_gfx, in_text, reset_in_gfx, reset_in_text;
    int tty, hidden, rc;

    if (!tty_fb_open()) {
        printf("No console on a framebuffer: skipping the test\n");
        return 0;
    }

    signal(SIGTTOU, SIG_IGN); /* we change the terminal from the background */
    tty = open("/dev/tty0", O_RDWR | O_NOCTTY);  /* the one on the screen */
    DEVSHELL_CMD_ASSERT(tty >= 0);
    hidden = open("/dev/tty2", O_RDWR | O_NOCTTY);
    DEVSHELL_CMD_ASSERT(hidden >= 0);

    tty_fb_draw();
    ioctl(hidden, KDSETMODE, KD_GRAPHICS);
    ioctl(hidden, KDSETMODE, KD_TEXT);
    by_hidden = tty_fb_is_redrawn();

    ioctl(tty, KDSETMODE, KD_GRAPHICS);
    tty_fb_draw();
    ioctl(tty, KDSETMODE, KD_GRAPHICS);
    in_gfx = tty_fb_is_redrawn();
    ioctl(tty, KDSETMODE, KD_TEXT);
    in_text = tty_fb_is_redrawn();

    ioctl(tty, KDSETMODE, KD_GRAPHICS);
    tty_fb_draw();
    rc = write(tty, "\033c", 2);
    DEVSHELL_CMD_ASSERT(rc == 2);
    reset_in_gfx = tty_fb_is_redrawn();
    ioctl(tty, KDSETMODE, KD_TEXT);
    reset_in_text = tty_fb_is_redrawn();

    printf("hidden terminal: redrawn: %d, expected: 0\n", by_hidden);
    printf("graphics mode, twice: redrawn: %d, expected: 0\n", in_gfx);
    printf("text mode: redrawn: %d, expected: 1\n", in_text);
    printf("graphics mode, ESC c: redrawn: %d, expected: 0\n", reset_in_gfx);
    printf("text mode: redrawn: %d, expected: 1\n", reset_in_text);

    close(hidden);
    close(tty);
    close(tty_fb_fd);
    DEVSHELL_CMD_ASSERT(!by_hidden && !in_gfx && in_text);
    DEVSHELL_CMD_ASSERT(!reset_in_gfx && reset_in_text);
    return 0;
}

/* What a program does after putting the terminal in graphics mode */
enum tty_gfx_end {
    GFX_END_EXIT,        /* draws and exits */
    GFX_END_KILLED,      /* draws and gets killed */
    GFX_END_NO_TTY,      /* as the first, but it has no controlling terminal */
    GFX_END_EXEC,        /* draws and becomes another program, which exits */
    GFX_END_HELPER,      /* draws, runs a child that exits, and then exits */
    GFX_END_CHILD_DRAWS, /* exits, while a child of it still draws */
};

static void tty_gfxdeath_run(int tty, enum tty_gfx_end end)
{
    int pid, fds[2];
    char c;

    if (end == GFX_END_NO_TTY && setsid() < 0)
        exit(1);

    if (pipe(fds) < 0 || ioctl(tty, KDSETMODE, KD_GRAPHICS) < 0)
        exit(1);

    tty_fb_draw();

    switch (end) {

        case GFX_END_KILLED:
            raise(SIGKILL);
            break;

        case GFX_END_EXEC:
            close(1); /* not to write its help on the terminal */
            execl(get_devshell_path(), "devshell", "-h", NULL);
            exit(1);

        case GFX_END_HELPER:

            if (!(pid = fork()))
                exit(0);

            if (pid < 0 || waitpid(pid, NULL, 0) != pid)
                exit(1);

            /* The mode is not of that child: nothing has changed */
            exit(tty_fb_is_redrawn());

        case GFX_END_CHILD_DRAWS:

            if ((pid = fork()) < 0)
                exit(1);

            if (!pid) {
                close(fds[1]);
                read(fds[0], &c, 1);  /* until the end of our parent */
                exit(0);
            }

            break;

        default:
            break;
    }

    exit(0);
}

/*
 * When a process that has put a terminal in graphics mode terminates, in any
 * way, the kernel puts that terminal back in text mode, and the console draws
 * the screen again, over what the process left there. Otherwise, the terminal
 * would have no output, and nobody could switch to another one. It does not
 * matter how the process draws, nor who else has the framebuffer mapped. Only
 * on Tilck: on Linux, the terminal stays in graphics mode.
 */
int cmd_tty_gfxdeath(int argc, char **argv)
{
    static const struct {
        enum tty_gfx_end end;
        const char *what;
    } cases[] = {
        { GFX_END_EXIT,        "exits"                      },
        { GFX_END_KILLED,      "gets killed"                },
        { GFX_END_NO_TTY,      "exits, with no terminal"    },
        { GFX_END_EXEC,        "exits, after an execve()"   },
        { GFX_END_HELPER,      "exits, after a child"       },
        { GFX_END_CHILD_DRAWS, "exits, and a child remains" },
    };

    const size_t page_size = getpagesize();
    bool redrawn, ok, failed = false;
    int tty, pid, rc, wstatus;
    void *map;

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    if (!tty_fb_open()) {
        printf("No console on a framebuffer: skipping the test\n");
        return 0;
    }

    tty = open("/dev/tty0", O_RDWR | O_NOCTTY);  /* the one on the screen */
    DEVSHELL_CMD_ASSERT(tty >= 0);
    map = mmap(NULL, page_size, PROT_READ, MAP_SHARED, tty_fb_fd, 0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {

        fflush(stdout);

        if (!(pid = fork()))
            tty_gfxdeath_run(tty, cases[i].end);

        DEVSHELL_CMD_ASSERT(pid > 0);
        rc = waitpid(pid, &wstatus, 0);
        redrawn = tty_fb_is_redrawn();
        ioctl(tty, KDSETMODE, KD_TEXT);
        DEVSHELL_CMD_ASSERT(rc == pid);

        ok = cases[i].end == GFX_END_KILLED
            ? WIFSIGNALED(wstatus)
            : WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0;

        printf("    it %s: ok: %d, redrawn: %d, expected: 1, 1\n",
               cases[i].what, ok, redrawn);

        failed = failed || !ok || !redrawn;
    }

    munmap(map, page_size);
    close(tty);
    close(tty_fb_fd);
    return failed;
}

/*
 * Not a test for all the runners, as it needs someone that presses ALT + F2:
 * the interactive test `tty_gfx` does. A hidden terminal, tty2, goes on the
 * screen while it's in graphics mode: the console draws it only later, when it
 * goes back to text mode.
 */
int cmd_tty_gfx_alt(int argc, char **argv)
{
    struct termios saved, tio;
    bool in_gfx, in_text;
    int curr, tty2, rc;

    if (!tty_fb_open()) {
        printf("No console on a framebuffer: skipping the test\n");
        return 0;
    }

    curr = open("/dev/tty0", O_RDWR | O_NOCTTY); /* follows ALT + Fn */
    DEVSHELL_CMD_ASSERT(curr >= 0);
    tty2 = open("/dev/tty2", O_RDWR | O_NOCTTY);
    DEVSHELL_CMD_ASSERT(tty2 >= 0);

    /* A value that nobody uses, to see when tty2 is the one on the screen */
    rc = tcgetattr(tty2, &saved);
    DEVSHELL_CMD_ASSERT(rc == 0);
    tio = saved;
    tio.c_cc[VTIME] = 77;
    rc = tcsetattr(tty2, TCSANOW, &tio);
    DEVSHELL_CMD_ASSERT(rc == 0);

    ioctl(tty2, KDSETMODE, KD_GRAPHICS);
    printf("\033[H\033[2J");
    fflush(stdout);
    tty_fb_draw();
    printf("Press ALT + F2\n");

    do {

        usleep(10 * 1000);
        rc = tcgetattr(curr, &tio);
        DEVSHELL_CMD_ASSERT(rc == 0);

    } while (tio.c_cc[VTIME] != 77);

    dprintf(tty2, "\r\nHello from tty2\r\n");
    in_gfx = tty_fb_is_redrawn();
    ioctl(tty2, KDSETMODE, KD_TEXT);
    in_text = tty_fb_is_redrawn();
    tcsetattr(tty2, TCSANOW, &saved);

    printf("graphics mode: redrawn: %d, expected: 0\n", in_gfx);
    printf("text mode: redrawn: %d, expected: 1\n", in_text);
    DEVSHELL_CMD_ASSERT(!in_gfx && in_text);
    printf("tty_gfx_alt: OK\n");

    close(tty2);
    close(curr);
    close(tty_fb_fd);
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

    signal(SIGTTOU, SIG_IGN); /* we change the terminal from the background */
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

/*
 * The debugger of the kernel runs on the controlling terminal of the program
 * that starts it. If there is none, that's an error: the debugger does not take
 * the one that is on the screen. A kernel without that debugger has nothing to
 * start, and the error is another one.
 */
int cmd_tty_debugger(int argc, char **argv)
{
    const int expected_err = KERNEL_RUNTIME_DEBUGGER ? ENXIO : EINVAL;
    int rc, err, wstatus;
    pid_t pid;

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        if (setsid() < 0)
            _exit(1);

        rc = syscall(TILCK_CMD_SYSCALL, TILCK_CMD_DEBUGGER_TOOL, 0, 0, 0, 0);
        err = errno;
        printf("rc: %d, errno: %d, expected: %d\n", rc, err, expected_err);
        exit(rc != -1 || err != expected_err);
    }

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && !WEXITSTATUS(wstatus));
    return 0;
}
