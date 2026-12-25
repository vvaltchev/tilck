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
 * How a session gets a terminal and how it loses it. The expected values are
 * the ones of Linux. The terminals are the second and the third serial ports,
 * as nobody uses them.
 */
#define SESS_TTY                   "/dev/ttyS1"
#define SESS_TTY2                  "/dev/ttyS2"

/* The processes of the session that owns the terminal */
enum sess_proc {
    SESS_L,                /* its leader */
    SESS_J,                /* a job in the foreground */
    SESS_K,                /* another process of the same job */
    SESS_B,                /* a job in the background */
    SESS_PROCS_COUNT,
};

struct sess_msg {
    enum sess_proc from;
    char what;             /* see sess_read_msg() */
    int val;
};

static enum sess_proc sess_self;
static int sess_msg_pipe[2];
static int sess_cmd_pipe[2];           /* what L has to do: see sess_run_l() */

/* What the test knows about the four processes */
static int sess_pids[SESS_PROCS_COUNT];
static char sess_got[SESS_PROCS_COUNT][16];         /* the signals, in order */
static int sess_errors[SESS_PROCS_COUNT];           /* of open("/dev/tty") */

static bool sess_have_terminals(void)
{
    if (!access(SESS_TTY, F_OK) && !access(SESS_TTY2, F_OK))
        return true;

    printf("No terminals %s and %s: skipping the test\n", SESS_TTY, SESS_TTY2);
    return false;
}

static int sess_open(const char *path, int fl)
{
    const int fd = open(path, fl | O_NONBLOCK);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    return fd;
}

static int sess_result(int rc)
{
    return rc < 0 ? errno : 0;
}

static void sess_check(const char *what, int res, int expected)
{
    printf("    %s: %d, expected: %d\n", what, res, expected);
    DEVSHELL_CMD_ASSERT(res == expected);
}

/* Runs `func` in the leader of a new session, and checks that it succeeds */
static void sess_run(const char *name, void (*func)(void))
{
    int pid, rc, wstatus;

    printf("%s\n", name);
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        rc = setsid();
        DEVSHELL_CMD_ASSERT(rc == getpid());
        func();
        exit(0);
    }

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
}

static void sess_send_msg(char what, int val)
{
    const struct sess_msg m = { .from = sess_self, .what = what, .val = val };
    write(sess_msg_pipe[1], &m, sizeof(m));
}

/* SIGUSR1 asks a process if it has a controlling terminal */
static void sess_handler(int sig)
{
    int fd;

    if (sig != SIGUSR1) {
        sess_send_msg(sig == SIGHUP ? 'H' : 'C', 0);
        return;
    }

    fd = open("/dev/tty", O_RDWR | O_NONBLOCK);
    sess_send_msg('T', sess_result(fd));

    if (fd >= 0)
        close(fd);
}

static void sess_setup_proc(enum sess_proc who)
{
    sess_self = who;
    sigh_install(SIGHUP, &sess_handler);
    sigh_install(SIGCONT, &sess_handler);
    sigh_install(SIGUSR1, &sess_handler);
    sess_send_msg('P', getpid());
}

/* In L: creates one of the others, in the group `pgid` or, if 0, in its own */
static int sess_start(enum sess_proc who, int pgid)
{
    const int pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        setpgid(0, pgid);
        sess_setup_proc(who);

        while (true)
            pause();
    }

    setpgid(pid, pgid);
    return pid;
}

/*
 * What L does: it takes the terminal, creates the others and waits for a
 * command: 'n' to give up the terminal, 'x' to exit.
 */
static void sess_run_l(bool l_in_foreground)
{
    int fd, rc, j;
    char cmd = 0;

    rc = setsid();
    DEVSHELL_CMD_ASSERT(rc == getpid());
    signal(SIGTTOU, SIG_IGN);
    fd = sess_open(SESS_TTY, O_RDWR | O_NOCTTY);
    rc = ioctl(fd, TIOCSCTTY, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);

    j = sess_start(SESS_J, l_in_foreground ? getpgid(0) : 0);
    sess_start(SESS_K, l_in_foreground ? getpgid(0) : j);
    sess_start(SESS_B, 0);

    if (!l_in_foreground) {
        rc = tcsetpgrp(fd, j);
        DEVSHELL_CMD_ASSERT(rc == 0);
    }

    sess_setup_proc(SESS_L);

    do {
        rc = read(sess_cmd_pipe[0], &cmd, 1);
    } while (rc < 0 && errno == EINTR);

    if (cmd != 'n')
        exit(0);

    rc = ioctl(fd, TIOCNOTTY);
    DEVSHELL_CMD_ASSERT(rc == 0);

    while (true)
        pause();
}

/* From here on, the code runs in the process of the test */

/* The only way to send a signal here: never to a pid that is not a process */
static void sess_kill(enum sess_proc who, int sig)
{
    DEVSHELL_CMD_ASSERT(sess_pids[who] > 0);
    kill(sess_pids[who], sig);
}

static bool sess_read_msg(int ms)
{
    struct pollfd p = { .fd = sess_msg_pipe[0], .events = POLLIN };
    struct sess_msg m;
    char *got;
    int rc;

    if (poll(&p, 1, ms) <= 0)
        return false;

    rc = read(sess_msg_pipe[0], &m, sizeof(m));
    DEVSHELL_CMD_ASSERT(rc == sizeof(m));

    switch (m.what) {

        case 'P':             /* the process is ready: its pid */
            sess_pids[m.from] = m.val;
            break;

        case 'T':             /* the error of open("/dev/tty") */
            sess_errors[m.from] = m.val;
            break;

        default:              /* it has handled a signal */
            got = sess_got[m.from];
            DEVSHELL_CMD_ASSERT(strlen(got) + 1 < sizeof(sess_got[0]));
            got[strlen(got)] = m.what;
            break;
    }

    return true;
}

static void sess_begin(bool l_in_foreground)
{
    int pid, rc;

    memset(sess_pids, 0, sizeof(sess_pids));
    memset(sess_got, 0, sizeof(sess_got));
    rc = pipe(sess_msg_pipe);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = pipe(sess_cmd_pipe);
    DEVSHELL_CMD_ASSERT(rc == 0);

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid)
        sess_run_l(l_in_foreground);

    for (int i = 0; i < SESS_PROCS_COUNT; i++) {
        rc = sess_read_msg(2000);
        DEVSHELL_CMD_ASSERT(rc);
    }
}

static void sess_end(void)
{
    for (int i = 0; i < SESS_PROCS_COUNT; i++) {
        if (sess_pids[i] > 0)
            kill(sess_pids[i], SIGKILL);
    }

    waitpid(sess_pids[SESS_L], NULL, 0);
    usleep(50 * 1000); /* the others are children of init, or of L */
    close(sess_msg_pipe[0]);
    close(sess_msg_pipe[1]);
    close(sess_cmd_pipe[0]);
    close(sess_cmd_pipe[1]);
}

/* Checks the signals that the four processes have got since the last time */
static void sess_check_signals(const char *const *expected)
{
    static const char *const names[] = { "L", "J", "K", "B" };
    bool ok = true;

    while (sess_read_msg(100)) { }

    for (int i = 0; i < SESS_PROCS_COUNT; i++) {
        printf("    %s: signals: \"%s\", expected: \"%s\"\n",
               names[i], sess_got[i], expected[i]);
        ok = ok && !strcmp(sess_got[i], expected[i]);
    }

    memset(sess_got, 0, sizeof(sess_got));

    if (!ok)
        sess_end();

    DEVSHELL_CMD_ASSERT(ok);
}

/* Does nobody have a terminal? All of them have to run, but L can be dead */
static void sess_check_no_terminal(bool l_is_alive)
{
    bool ok = true;

    for (int i = l_is_alive ? SESS_L : SESS_J; i < SESS_PROCS_COUNT; i++) {

        sess_errors[i] = -1;
        sess_kill(i, SIGUSR1);

        while (sess_errors[i] < 0) {
            if (!sess_read_msg(2000))
                break;
        }

        ok = ok && sess_errors[i] == ENXIO;
    }

    printf("    open(\"/dev/tty\"): L: %d, J: %d, K: %d, B: %d, expected: %d\n",
           sess_errors[SESS_L], sess_errors[SESS_J],
           sess_errors[SESS_K], sess_errors[SESS_B], ENXIO);

    if (!ok)
        sess_end();

    DEVSHELL_CMD_ASSERT(ok);
}

static void sess_take_free_terminal(void)
{
    const int fd = sess_open(SESS_TTY, O_RDWR | O_NOCTTY);

    sess_check("TIOCSCTTY(0)", sess_result(ioctl(fd, TIOCSCTTY, 0)), 0);
    sess_check("tcgetpgrp()", tcgetpgrp(fd), getpid());
}

static void sess_take_other_terminal(void)
{
    const int fd = sess_open(SESS_TTY, O_RDWR | O_NOCTTY);
    const int fd2 = sess_open(SESS_TTY2, O_RDWR | O_NOCTTY);
    int pid;

    sess_check("TIOCSCTTY(0)", sess_result(ioctl(fd, TIOCSCTTY, 0)), EPERM);
    sess_check("TIOCSCTTY(2)", sess_result(ioctl(fd, TIOCSCTTY, 2)), EPERM);
    sess_check("tcgetpgrp()", sess_result(tcgetpgrp(fd)), ENOTTY);
    sess_check("TIOCSCTTY(1)", sess_result(ioctl(fd, TIOCSCTTY, 1)), 0);
    sess_check("tcgetpgrp()", tcgetpgrp(fd), getpid());

    printf("  Now it has a terminal\n");
    sess_check("another one", sess_result(ioctl(fd2, TIOCSCTTY, 0)), EPERM);
    sess_check("another one, 1", sess_result(ioctl(fd2, TIOCSCTTY, 1)), EPERM);

    /* On its own terminal nothing changes, not even the foreground group */
    signal(SIGTTOU, SIG_IGN);
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        setpgid(0, 0);
        exit(sess_result(ioctl(fd, TIOCSCTTY, 1)));  /* it's not the leader */
    }

    setpgid(pid, pid);
    tcsetpgrp(fd, pid);
    sess_check("the same one", sess_result(ioctl(fd, TIOCSCTTY, 0)), 0);
    sess_check("the same one, 1", sess_result(ioctl(fd, TIOCSCTTY, 1)), 0);
    sess_check("tcgetpgrp()", tcgetpgrp(fd), pid);

    {
        int rc, wstatus;

        rc = waitpid(pid, &wstatus, 0);
        DEVSHELL_CMD_ASSERT(rc == pid && WIFEXITED(wstatus));
        sess_check("by a child", WEXITSTATUS(wstatus), EPERM);
    }
}

/*
 * Test which terminals the leader of a session can take. If it takes the one of
 * another session, nobody there has it any more. They don't get any signal.
 */
int cmd_tty_steal(int argc, char **argv)
{
    static const char *const nothing[] = { "", "", "", "" };

    if (!sess_have_terminals())
        return 0;

    sess_run("A free terminal", &sess_take_free_terminal);
    sess_begin(false);
    sess_run("The terminal of another session", &sess_take_other_terminal);
    printf("In that session\n");
    sess_check_signals(nothing);
    sess_check_no_terminal(true);
    sess_end();
    return 0;
}

static const struct sess_end_case {

    const char *name;
    char cmd;                          /* see sess_run_l(). 'k': kill it */
    bool l_in_foreground;              /* with J and K in its group */
    bool stop_j;
    const char *expected[SESS_PROCS_COUNT];

} sess_end_cases[] = {

    { "TIOCNOTTY",                 'n', false, false, { "", "HC", "HC", "" } },
    { "TIOCNOTTY, J is stopped",   'n', false, true,  { "", "HC", "HC", "" } },
    { "TIOCNOTTY, L in the foreground",
                                   'n', true,  false, { "HC","HC","HC", "" } },
    { "L exits",                   'x', false, false, { "", "H",  "H",  "" } },
    { "L is killed",               'k', false, false, { "", "H",  "H",  "" } },

    /* The group is orphaned after that, with a stopped process: see D-191 */
    { "L exits, J is stopped",     'x', false, true,  { "", "HC", "HC", "" } },

    { "L exits, in the foreground",
                                   'x', true,  false, { "", "H",  "H",  "" } },

    /* This group was orphaned already, so nobody continues J */
    { "L exits, in the foreground, J is stopped",
                                   'x', true,  true,  { "", "",   "H",  "" } },
};

static void sess_give_up_nothing(void)
{
    const int fd = sess_open(SESS_TTY, O_RDWR | O_NOCTTY);
    sess_check("errno", sess_result(ioctl(fd, TIOCNOTTY)), ENOTTY);
}

/*
 * Test what happens when the leader of a session gives up the terminal, or it
 * exits: the foreground group gets a signal, or two, nobody in the session has
 * the terminal any more, and it's free.
 */
int cmd_tty_leader(int argc, char **argv)
{
    static const char *const continued[] = { "", "HC", "", "" };

    if (!sess_have_terminals())
        return 0;

    sess_run("TIOCNOTTY, not its terminal", &sess_give_up_nothing);

    for (int i = 0; i < ARRAY_SIZE(sess_end_cases); i++) {

        const struct sess_end_case *const c = &sess_end_cases[i];

        printf("%s\n", c->name);
        sess_begin(c->l_in_foreground);

        if (c->stop_j) {
            sess_kill(SESS_J, SIGSTOP);
            usleep(50 * 1000);
        }

        if (c->cmd == 'k')
            sess_kill(SESS_L, SIGKILL);
        else
            write(sess_cmd_pipe[1], &c->cmd, 1);

        sess_check_signals(c->expected);

        if (c->stop_j && !c->expected[SESS_J][0]) {
            sess_kill(SESS_J, SIGCONT);
            sess_check_signals(continued);
        }

        sess_check_no_terminal(c->cmd == 'n');
        sess_run("  A new session", &sess_take_free_terminal);
        sess_end();
    }

    return 0;
}

static void sess_open_modes(void)
{
    static const struct {

        const char *name;
        const char *path;
        int fl;
        bool taken;

    } cases[] = {

        { "O_WRONLY",             SESS_TTY,    O_WRONLY,           false },
        { "O_RDWR | O_NOCTTY",    SESS_TTY,    O_RDWR | O_NOCTTY,  false },
        { "tty0, O_RDWR",         "/dev/tty0", O_RDWR,             false },
        { "O_RDONLY",             SESS_TTY,    O_RDONLY,           true  },
        { "another one, O_RDWR",  SESS_TTY2,   O_RDWR,             false },
    };

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {

        const int fd = sess_open(cases[i].path, cases[i].fl);

        sess_check(cases[i].name,
                   tcgetpgrp(fd) == getpid(), cases[i].taken);
        close(fd);
    }
}

static void sess_open_other_terminal(void)
{
    const int fd = sess_open(SESS_TTY, O_RDWR);
    sess_check("tcgetpgrp()", sess_result(tcgetpgrp(fd)), ENOTTY);
}

/* Test that the leader of a session takes a free terminal by opening it */
int cmd_tty_open(int argc, char **argv)
{
    static const char *const nothing[] = { "", "", "", "" };

    if (!sess_have_terminals())
        return 0;

    sess_run("A free terminal: is it taken?", &sess_open_modes);
    sess_begin(false);
    sess_run("The terminal of another session", &sess_open_other_terminal);
    sess_check_signals(nothing);
    sess_end();
    return 0;
}

static int sess_get_sid(int fd)
{
    int sid = -1;
    const int rc = ioctl(fd, TIOCGSID, &sid);

    return rc < 0 ? -errno : sid;
}

static void sess_gsid_checks(void)
{
    const int fd = sess_open(SESS_TTY, O_RDWR | O_NOCTTY);
    int rc, pid, wstatus;

    sess_check("not its terminal", sess_get_sid(fd), -ENOTTY);
    rc = ioctl(fd, TIOCSCTTY, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);
    sess_check("its terminal", sess_get_sid(fd), getpid());

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        setpgid(0, 0);
        exit(sess_get_sid(fd) != getppid());
    }

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid && WIFEXITED(wstatus));
    sess_check("in a child, wrong", WEXITSTATUS(wstatus), 0);

    rc = ioctl(fd, TIOCGSID, NULL);
    sess_check("bad pointer", sess_result(rc), EFAULT);
}

/* Test that a process can ask which session has its controlling terminal */
int cmd_tty_gsid(int argc, char **argv)
{
    if (!sess_have_terminals())
        return 0;

    sess_run("TIOCGSID", &sess_gsid_checks);
    return 0;
}
