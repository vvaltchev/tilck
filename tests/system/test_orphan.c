/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>

#include "devshell.h"
#include "test_common.h"

/*
 * What happens to a process group when the exit of a process leaves it
 * orphaned: if any of its processes is stopped, all of them get SIGHUP and then
 * SIGCONT. The expected results are the ones of Linux, where these tests pass
 * too.
 *
 * Each case runs in the leader of a new session, S. The other processes do just
 * what S tells them, one command at a time, so that S can build any situation:
 *
 *    L   a child of S, as a shell would be: usually, it's the one that exits
 *    J   a child of L, as a job of that shell
 *    K   a second job, or a child of S
 *    Z   a child of L that dies before L does
 *
 * All the messages go to S through one pipe: the replies to its commands and
 * the signals that the other processes handle.
 */
enum orph_proc {
    PROC_L,
    PROC_J,
    PROC_K,
    PROC_Z,
    PROC_S,
};

enum orph_op {
    orph_ping,             /* just reply */
    orph_fork,             /* create the process `arg`. Reply: its pid */
    orph_getppid,
    orph_setpgid,          /* setpgid(0, arg) */
    orph_setsid,
    orph_wait_child,       /* wait until the child `arg` dies or stops */
    orph_set_signals,      /* `arg` is an enum orph_signals */
    orph_unblock,          /* unblock all the signals */
    orph_exit,             /* no reply */
    orph_signal,           /* not a command: the signal `val` was handled */
};

enum orph_signals {
    orph_default,          /* the default action */
    orph_handled,          /* SIGHUP and SIGCONT have a handler */
    orph_hup_ignored,      /* SIGCONT has a handler */
    orph_hup_blocked,      /* both of them have a handler */
};

struct orph_cmd {
    enum orph_op op;
    int arg;
};

struct orph_msg {
    enum orph_proc from;
    enum orph_op op;
    int val;
};

static enum orph_proc orph_self = PROC_S;
static int orph_cmd_pipes[PROC_S][2];
static int orph_msg_pipe[2];

/* What S knows of the others: the pid and the signals handled, 'H' and 'C' */
static int orph_pids[PROC_S];
static char orph_got[PROC_S][16];

static void orph_send_msg(enum orph_op op, int val)
{
    const struct orph_msg m = { .from = orph_self, .op = op, .val = val };
    write(orph_msg_pipe[1], &m, sizeof(m));
}

static void orph_handler(int sig)
{
    orph_send_msg(orph_signal, sig);
}

static void orph_do_set_signals(enum orph_signals how)
{
    if (how == orph_default) {
        sigh_install(SIGCONT, SIG_DFL);
        sigh_install(SIGHUP, SIG_DFL);
        return;
    }

    /* A full sa_mask: the handler of SIGHUP ends before the one of SIGCONT */
    sigh_install(SIGCONT, &orph_handler);
    sigh_install(SIGHUP, how == orph_hup_ignored ? SIG_IGN : &orph_handler);

    if (how == orph_hup_blocked)
        sigh_set_mask(SIG_BIT(SIGHUP));
}

static void orph_run_proc(enum orph_proc p);

static int orph_do_fork(enum orph_proc p)
{
    const int pid = fork();

    if (!pid) {

        /*
         * Only S keeps this side of the pipes. When it exits, the others get
         * the end of file and exit too, no matter how the test ends.
         */
        if (orph_self == PROC_S) {
            for (int i = 0; i < PROC_S; i++)
                close(orph_cmd_pipes[i][1]);
        }

        orph_run_proc(p);
    }

    return pid;
}

static int orph_do_wait_child(int pid)
{
    int rc;

    do {
        rc = waitpid(pid, NULL, WUNTRACED);
    } while (rc < 0 && errno == EINTR);

    return rc;
}

static int orph_do_cmd(const struct orph_cmd *cmd)
{
    switch (cmd->op) {

        case orph_fork:
            return orph_do_fork(cmd->arg);

        case orph_getppid:
            return getppid();

        case orph_setpgid:
            return setpgid(0, cmd->arg);

        case orph_setsid:
            return setsid();

        case orph_wait_child:
            return orph_do_wait_child(cmd->arg);

        case orph_set_signals:
            orph_do_set_signals(cmd->arg);
            return 0;

        case orph_unblock:
            sigh_set_mask(0);
            return 0;

        case orph_exit:
            exit(0);

        default:
            return 0;
    }
}

/* What L, J, K and Z do */
static void orph_run_proc(enum orph_proc p)
{
    struct orph_cmd cmd;
    int rc;

    orph_self = p;

    do {

        rc = read(orph_cmd_pipes[p][0], &cmd, sizeof(cmd));

        if (rc == sizeof(cmd))
            orph_send_msg(cmd.op, orph_do_cmd(&cmd));

    } while (rc > 0 || (rc < 0 && errno == EINTR));

    exit(0);
}

/* From here on, the code runs in S */

static void orph_kill_all(void)
{
    for (int i = 0; i < PROC_S; i++) {
        if (orph_pids[i] > 0)
            kill(orph_pids[i], SIGKILL);
    }
}

/* A process that is stopped does not see the end of file: kill it */
static void orph_assert(bool cond, const char *what)
{
    if (cond)
        return;

    printf("    FAILED: %s\n", what);
    orph_kill_all();
    exit(1);
}

/* The only way to send a signal here: never to a pid that is not a process */
static void orph_kill(enum orph_proc p, int sig)
{
    orph_assert(orph_pids[p] > 0, "a signal for a process that is not there");
    kill(orph_pids[p], sig);
}

/* Waits for a message, up to `ms`, and takes note of it if it's a signal */
static bool orph_read_msg(struct orph_msg *m, int ms)
{
    struct pollfd p = { .fd = orph_msg_pipe[0], .events = POLLIN };
    char *got;
    int rc;

    if (poll(&p, 1, ms) <= 0)
        return false;

    rc = read(orph_msg_pipe[0], m, sizeof(*m));
    orph_assert(rc == sizeof(*m), "read a message");

    if (m->op == orph_signal) {
        got = orph_got[m->from];
        orph_assert(strlen(got) + 1 < sizeof(orph_got[0]), "few signals");
        strcat(got, m->val == SIGHUP ? "H" : "C");
    }

    return true;
}

static void orph_send_cmd(enum orph_proc p, enum orph_op op, int arg)
{
    const struct orph_cmd cmd = { .op = op, .arg = arg };
    const int rc = write(orph_cmd_pipes[p][1], &cmd, sizeof(cmd));

    orph_assert(rc == sizeof(cmd), "write a command");
}

static int orph_get_reply(enum orph_proc p, enum orph_op op)
{
    struct orph_msg m;

    do {
        orph_assert(orph_read_msg(&m, 2000), "a reply comes");
    } while (m.op == orph_signal);

    orph_assert(m.from == p && m.op == op, "it's the right reply");
    return m.val;
}

static int orph_do(enum orph_proc p, enum orph_op op, int arg)
{
    orph_send_cmd(p, op, arg);
    return orph_get_reply(p, op);
}

/* Creates a process, child of `parent`, in the group `pgid`, or in its own */
static void
orph_create(enum orph_proc parent, enum orph_proc p, int pgid)
{
    int rc;

    if (parent == PROC_S)
        orph_pids[p] = orph_do_fork(p);
    else
        orph_pids[p] = orph_do(parent, orph_fork, p);

    orph_assert(orph_pids[p] > 0, "create a process");
    rc = orph_do(p, orph_setpgid, pgid);
    orph_assert(rc == 0, "setpgid()");
    orph_do(p, orph_set_signals, orph_handled);
}

static void orph_create_l_and_j(void)
{
    orph_create(PROC_S, PROC_L, 0);
    orph_create(PROC_L, PROC_J, 0);
}

/* `parent` waits for the child `p` that is dying or stopping */
static void orph_wait(enum orph_proc parent, enum orph_proc p)
{
    int rc;

    if (parent == PROC_S)
        rc = orph_do_wait_child(orph_pids[p]);
    else
        rc = orph_do(parent, orph_wait_child, orph_pids[p]);

    orph_assert(rc == orph_pids[p], "wait for a child");
}

/* Exit and wait: after this, all the effects of the exit are there */
static void orph_exit_and_wait(enum orph_proc parent, enum orph_proc p)
{
    orph_send_cmd(p, orph_exit, 0);
    orph_wait(parent, p);
}

static void orph_stop(enum orph_proc parent, enum orph_proc p)
{
    orph_kill(p, SIGSTOP);
    orph_wait(parent, p);
}

/* The same, for a process that has init as parent */
static void orph_stop_orphan(enum orph_proc p)
{
    orph_kill(p, SIGSTOP);
    usleep(100 * 1000);
}

/* Waits until init becomes the parent of `p`, in place of `parent` */
static void orph_wait_new_parent(enum orph_proc p, enum orph_proc parent)
{
    for (int i = 0; i < 200; i++) {

        if (orph_do(p, orph_getppid, 0) != orph_pids[parent])
            return;

        usleep(10 * 1000);
    }

    orph_assert(false, "the process gets a new parent");
}

/* Checks the signals that J and K have got since the last check */
static void orph_check(const char *when, const char *j, const char *k)
{
    const char *const got_j = orph_got[PROC_J];
    const char *const got_k = orph_got[PROC_K];
    const size_t expected = strlen(j) + strlen(k);
    struct orph_msg m;

    while (strlen(got_j) + strlen(got_k) < expected) {
        if (!orph_read_msg(&m, 2000))
            break;
    }

    while (orph_read_msg(&m, 100)) { }     /* are there any others? */

    printf("    %s: J: \"%s\", expected: \"%s\"; K: \"%s\", expected: \"%s\"\n",
           when, got_j, j, got_k, k);

    orph_assert(!strcmp(got_j, j) && !strcmp(got_k, k), "the signals");
    memset(orph_got, 0, sizeof(orph_got));
}

/* Checks that J is still stopped, and that SIGCONT makes it run */
static void orph_check_j_is_stopped(void)
{
    struct orph_msg m;

    orph_send_cmd(PROC_J, orph_ping, 0);
    orph_assert(!orph_read_msg(&m, 100), "J is still stopped");
    orph_kill(PROC_J, SIGCONT);
    orph_get_reply(PROC_J, orph_ping);
    orph_check("SIGCONT sent to J", "C", "");
}

/* Checks that J is dead: nobody has the other side of its pipe any more */
static void orph_check_j_is_dead(void)
{
    const struct orph_cmd cmd = { .op = orph_ping };
    struct orph_msg m;
    int rc;

    signal(SIGPIPE, SIG_IGN);

    for (int i = 0; i < PROC_S; i++)
        close(orph_cmd_pipes[i][0]);

    for (int i = 0; i < 200; i++) {

        rc = write(orph_cmd_pipes[PROC_J][1], &cmd, sizeof(cmd));

        if (rc < 0 && errno == EPIPE) {
            printf("    J is dead\n");
            return;
        }

        orph_assert(!orph_read_msg(&m, 10), "J does not run");
    }

    orph_assert(false, "J is dead");
}

static void orph_run_case(const char *name, void (*func)(void))
{
    int pid, rc, wstatus;

    printf("%s\n", name);
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        setsid();
        rc = pipe(orph_msg_pipe);
        DEVSHELL_CMD_ASSERT(rc == 0);

        for (int i = 0; i < PROC_S; i++) {
            rc = pipe(orph_cmd_pipes[i]);
            DEVSHELL_CMD_ASSERT(rc == 0);
        }

        func();
        orph_kill_all();
        exit(0);
    }

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
}

static const struct orph_exit_case {

    const char *name;
    enum orph_signals signals;
    int stop_sig;                  /* 0: J is not stopped */
    bool kill_l;                   /* kill L, instead of letting it exit */
    const char *expected;          /* NULL: J dies */

} orph_exit_cases[] = {

    { "SIGHUP: default",             orph_default,     SIGSTOP, false, NULL },
    { "SIGHUP: handled",             orph_handled,     SIGSTOP, false, "HC" },
    { "SIGHUP: ignored",             orph_hup_ignored, SIGSTOP, false, "C"  },
    { "SIGHUP: blocked",             orph_hup_blocked, SIGSTOP, false, "C"  },
    { "SIGTSTP, L is killed",        orph_default,     SIGTSTP, true,  NULL },
    { "SIGTSTP, L is killed, handled", orph_handled,   SIGTSTP, true,  "HC" },
    { "J is not stopped",            orph_handled,     0,       false, ""   },
};

static const struct orph_exit_case *orph_exit_curr;

static void orph_exit_run(void)
{
    const struct orph_exit_case *const c = orph_exit_curr;

    orph_create(PROC_S, PROC_L, 0);
    orph_pids[PROC_J] = orph_do(PROC_L, orph_fork, PROC_J);
    orph_assert(orph_pids[PROC_J] > 0, "create a process");
    orph_do(PROC_J, orph_setpgid, 0);
    orph_do(PROC_J, orph_set_signals, c->signals);

    if (c->stop_sig) {
        orph_kill(PROC_J, c->stop_sig);
        orph_wait(PROC_L, PROC_J);
    }

    if (c->kill_l)
        orph_kill(PROC_L, SIGKILL);
    else
        orph_send_cmd(PROC_L, orph_exit, 0);

    /* Nobody has waited for L yet: what counts is its exit */

    if (!c->expected) {
        orph_check_j_is_dead();
        return;
    }

    orph_check("L exits", c->expected, "");
    orph_do(PROC_J, orph_ping, 0);

    if (c->signals == orph_hup_blocked) {
        orph_do(PROC_J, orph_unblock, 0);
        orph_check("SIGHUP unblocked", "H", "");
    }
}

/*
 * Test that a stopped process does not stay stopped for ever when its parent
 * dies: that was the case before D-191.
 */
int cmd_orphan_exit(int argc, char **argv)
{
    for (int i = 0; i < ARRAY_SIZE(orph_exit_cases); i++) {
        orph_exit_curr = &orph_exit_cases[i];
        orph_run_case(orph_exit_curr->name, &orph_exit_run);
    }

    return 0;
}

static void orph_two_members(void)
{
    orph_create_l_and_j();
    orph_create(PROC_L, PROC_K, orph_pids[PROC_J]);
    orph_stop(PROC_L, PROC_J);
    orph_exit_and_wait(PROC_S, PROC_L);
    orph_check("L exits", "HC", "HC");
}

static void orph_two_members_stopped(void)
{
    orph_create_l_and_j();
    orph_create(PROC_L, PROC_K, orph_pids[PROC_J]);
    orph_stop(PROC_L, PROC_J);
    orph_stop(PROC_L, PROC_K);
    orph_exit_and_wait(PROC_S, PROC_L);
    orph_check("L exits", "HC", "HC");
}

static void orph_two_groups(void)
{
    orph_create_l_and_j();
    orph_create(PROC_L, PROC_K, 0);
    orph_stop(PROC_L, PROC_J);
    orph_exit_and_wait(PROC_S, PROC_L);
    orph_check("L exits", "HC", "");
}

static void orph_two_groups_stopped(void)
{
    orph_create_l_and_j();
    orph_create(PROC_L, PROC_K, 0);
    orph_stop(PROC_L, PROC_J);
    orph_stop(PROC_L, PROC_K);
    orph_exit_and_wait(PROC_S, PROC_L);
    orph_check("L exits", "HC", "HC");
}

static void orph_group_of_l(void)
{
    orph_create(PROC_S, PROC_L, 0);
    orph_create(PROC_L, PROC_J, orph_pids[PROC_L]);
    orph_stop(PROC_L, PROC_J);
    orph_exit_and_wait(PROC_S, PROC_L);
    orph_check("L exits", "HC", "");
}

static void orph_group_of_l_and_k(void)
{
    orph_create(PROC_S, PROC_L, 0);
    orph_create(PROC_L, PROC_J, orph_pids[PROC_L]);
    orph_create(PROC_S, PROC_K, orph_pids[PROC_L]);
    orph_stop(PROC_L, PROC_J);
    orph_exit_and_wait(PROC_S, PROC_L);
    orph_check("L exits", "", "");
    orph_check_j_is_stopped();
}

static void orph_l_in_group_of_s(void)
{
    orph_create(PROC_S, PROC_L, getpid());
    orph_create(PROC_L, PROC_J, 0);
    orph_stop(PROC_L, PROC_J);
    orph_exit_and_wait(PROC_S, PROC_L);
    orph_check("L exits", "HC", "");
}

static void orph_another_link(void)
{
    orph_create_l_and_j();
    orph_create(PROC_S, PROC_K, orph_pids[PROC_J]);
    orph_stop(PROC_L, PROC_J);
    orph_exit_and_wait(PROC_S, PROC_L);
    orph_check("L exits", "", "");
    orph_exit_and_wait(PROC_S, PROC_K);
    orph_check("K exits", "HC", "");
}

/* Test which processes get the signals, and when a group is left orphaned */
int cmd_orphan_grps(int argc, char **argv)
{
    orph_run_case("J, stopped, and K in one group", &orph_two_members);
    orph_run_case("The same, both stopped", &orph_two_members_stopped);
    orph_run_case("J, stopped, and K in two groups", &orph_two_groups);
    orph_run_case("The same, both stopped", &orph_two_groups_stopped);
    orph_run_case("J in the group of L", &orph_group_of_l);
    orph_run_case("The same, with K, child of S", &orph_group_of_l_and_k);
    orph_run_case("L in the group of S", &orph_l_in_group_of_s);
    orph_run_case("K, child of S, in the group of J", &orph_another_link);
    return 0;
}

static void orph_link_leaves_group(void)
{
    orph_create_l_and_j();
    orph_create(PROC_S, PROC_K, orph_pids[PROC_J]);
    orph_exit_and_wait(PROC_S, PROC_L);
    orph_stop_orphan(PROC_J);
    orph_do(PROC_K, orph_setpgid, 0);
    orph_check("K leaves the group", "", "");
    orph_check_j_is_stopped();
}

static void orph_parent_joins_group(void)
{
    int rc;

    orph_create_l_and_j();
    orph_stop(PROC_L, PROC_J);
    rc = orph_do(PROC_L, orph_setpgid, orph_pids[PROC_J]);
    orph_assert(rc == 0, "L joins the group");
    orph_check("L joins the group", "", "");
    orph_exit_and_wait(PROC_S, PROC_L);
    orph_check("L exits", "HC", "");
}

/* Here K is the parent of L, and it dies at the beginning */
static void orph_parent_joins_group2(void)
{
    int rc;

    orph_create(PROC_S, PROC_K, 0);
    orph_create(PROC_K, PROC_L, 0);
    orph_create(PROC_L, PROC_J, 0);
    orph_exit_and_wait(PROC_S, PROC_K);
    orph_stop(PROC_L, PROC_J);
    rc = orph_do(PROC_L, orph_setpgid, orph_pids[PROC_J]);
    orph_assert(rc == 0, "L joins the group");
    orph_check("L joins the group", "", "");
    orph_check_j_is_stopped();
}

static void orph_parent_calls_setsid(void)
{
    int rc;

    orph_create(PROC_S, PROC_L, getpid());
    orph_create(PROC_L, PROC_J, 0);
    orph_stop(PROC_L, PROC_J);
    rc = orph_do(PROC_L, orph_setsid, 0);
    orph_assert(rc == orph_pids[PROC_L], "setsid()");
    orph_check("L calls setsid()", "", "");
    orph_exit_and_wait(PROC_S, PROC_L);
    orph_check("L exits", "", "");
    orph_check_j_is_stopped();
}

static void orph_orphaned_already(void)
{
    orph_create_l_and_j();
    orph_create(PROC_L, PROC_K, orph_pids[PROC_J]);
    orph_exit_and_wait(PROC_S, PROC_L);
    orph_stop_orphan(PROC_J);
    orph_send_cmd(PROC_K, orph_exit, 0);
    orph_check("K exits", "", "");
    orph_check_j_is_stopped();
}

static void orph_another_session(void)
{
    int rc;

    orph_create(PROC_S, PROC_L, 0);
    orph_create(PROC_L, PROC_J, orph_pids[PROC_L]);
    rc = orph_do(PROC_J, orph_setsid, 0);
    orph_assert(rc == orph_pids[PROC_J], "setsid()");
    orph_stop(PROC_L, PROC_J);
    orph_exit_and_wait(PROC_S, PROC_L);
    orph_check("L exits", "", "");
    orph_check_j_is_stopped();
}

/*
 * Test that nothing else than the exit of a process sends the signals, and that
 * a group that was orphaned already gets nothing.
 */
int cmd_orphan_none(int argc, char **argv)
{
    orph_run_case("K, the last link, leaves the group of J",
                  &orph_link_leaves_group);

    orph_run_case("L joins the group of J: S is the link then",
                  &orph_parent_joins_group);

    orph_run_case("L, child of init, joins the group of J",
                  &orph_parent_joins_group2);

    orph_run_case("L leaves the session", &orph_parent_calls_setsid);
    orph_run_case("The group is orphaned already", &orph_orphaned_already);
    orph_run_case("J is in another session", &orph_another_session);
    return 0;
}

static void orph_create_zombie_group(void)
{
    orph_create(PROC_S, PROC_L, 0);
    orph_create(PROC_L, PROC_Z, 0);
    orph_create(PROC_Z, PROC_J, orph_pids[PROC_Z]);
}

static void orph_zombie(void)
{
    orph_create_zombie_group();
    orph_send_cmd(PROC_Z, orph_exit, 0);
    orph_wait_new_parent(PROC_J, PROC_Z);
    orph_stop_orphan(PROC_J);
    orph_exit_and_wait(PROC_S, PROC_L);
    orph_check("L exits", "HC", "");
}

static void orph_zombie_waited(void)
{
    orph_create_zombie_group();
    orph_exit_and_wait(PROC_L, PROC_Z);
    orph_stop_orphan(PROC_J);
    orph_exit_and_wait(PROC_S, PROC_L);
    orph_check("L exits", "", "");
    orph_check_j_is_stopped();
}

static void orph_zombie_group_stopped(void)
{
    orph_create_zombie_group();
    orph_stop(PROC_Z, PROC_J);
    orph_send_cmd(PROC_Z, orph_exit, 0);
    orph_check("Z exits", "HC", "");
}

/*
 * Test that a dead child counts, as long as its parent has not waited for it:
 * the exit of the parent still leaves the group of that child orphaned.
 */
int cmd_orphan_zomb(int argc, char **argv)
{
    orph_run_case("Z is dead, J stops, L exits", &orph_zombie);
    orph_run_case("The same, L has waited for Z", &orph_zombie_waited);
    orph_run_case("J is stopped, Z exits", &orph_zombie_group_stopped);
    return 0;
}
