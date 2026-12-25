/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>

#include "devshell.h"
#include "test_common.h"

/*
 * Process groups and sessions: setpgid(), getpgid() and getsid(). The expected
 * values are the ones of Linux, where these tests pass too.
 *
 * The rules are different for the leader of a session, and the process that
 * runs a test can be one or not: it depends on who runs it. Therefore, each
 * test does everything in the leader of a new session, and in its children.
 */

static void pgrp_check(const char *what, int rc, int expected_err)
{
    const int err = rc < 0 ? errno : 0;

    printf("    %s: errno: %d, expected: %d\n", what, err, expected_err);
    DEVSHELL_CMD_ASSERT(err == expected_err);
}

static void pgrp_wait_success(int pid)
{
    int rc, wstatus;

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
}

static void pgrp_run_in_child(void (*func)(void))
{
    const int pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        func();
        exit(0);
    }

    pgrp_wait_success(pid);
}

static void pgrp_run_in_new_session(void (*func)(void))
{
    const int pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        DEVSHELL_CMD_ASSERT(setsid() == getpid());
        func();
        exit(0);
    }

    pgrp_wait_success(pid);
}

/* What the children do: nothing. They end anyway, if the test fails */
static void pgrp_child_wait(void)
{
    sleep(10);
    exit(0);
}

/* The program that a child runs is the devshell, with `test` and `arg` */
static void pgrp_child_exec(char *test, char *arg)
{
    char *argv[] = { "devshell", "-c", test, arg, NULL };

    execve(get_devshell_path(), argv, shell_env);
    perror("execve() failed");
    exit(1);
}

/*
 * Creates a child that just waits, in a new session or after an execve(), if
 * requested. When this function returns, it has done that already.
 */
static int pgrp_create_child(bool new_session, bool exec)
{
    int pid, rc;
    int pipefd[2];
    char c;

    rc = pipe(pipefd);
    DEVSHELL_CMD_ASSERT(rc == 0);

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        close(pipefd[0]);

        if (new_session)
            setsid();

        if (exec) {
            fcntl(pipefd[1], F_SETFD, FD_CLOEXEC);
            pgrp_child_exec("setpgid1", "wait");
        }

        close(pipefd[1]);
        pgrp_child_wait();
    }

    /* The end of file comes when the child, or its execve(), closes the pipe */
    close(pipefd[1]);
    rc = read(pipefd[0], &c, 1);
    DEVSHELL_CMD_ASSERT(rc == 0);
    close(pipefd[0]);
    return pid;
}

/* The child becomes a zombie, until pgrp_reap_child() */
static void pgrp_kill_child(int pid)
{
    kill(pid, SIGKILL);
    usleep(50 * 1000); /* let it die */
}

static void pgrp_reap_child(int pid)
{
    int rc, wstatus;

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFSIGNALED(wstatus) && WTERMSIG(wstatus) == SIGKILL);
}

static void pgrp_end_child(int pid)
{
    kill(pid, SIGKILL);
    pgrp_reap_child(pid);
}

/* A pid that belongs to no process: the next one to be created can get it */
static int pgrp_get_free_pid(void)
{
    const int pid = pgrp_create_child(false, false);

    pgrp_end_child(pid);
    return pid;
}

static void setpgid1_self(void)
{
    const int parent_group = getpgid(0);

    pgrp_check("setpgid(0, 0)", setpgid(0, 0), 0);
    DEVSHELL_CMD_ASSERT(getpgid(0) == getpid());
    DEVSHELL_CMD_ASSERT(getpgrp() == getpid());

    pgrp_check("the same, with the pid", setpgid(getpid(), getpid()), 0);
    pgrp_check("the parent's group", setpgid(getpid(), parent_group), 0);
    DEVSHELL_CMD_ASSERT(getpgid(0) == parent_group);
}

static void setpgid1_self_after_exec(void)
{
    pgrp_child_exec("setpgid1", "self");
}

/* The parent, that leads the session, and a sibling: not our children */
static void setpgid1_not_a_child(void)
{
    const int ppid = getppid();
    const int free_pid = pgrp_get_free_pid();
    int pid;

    pgrp_check("the parent", setpgid(ppid, ppid), ESRCH);
    pgrp_check("process 1", setpgid(1, 1), ESRCH);
    pgrp_check("no such process", setpgid(free_pid, 0), ESRCH);
    pgrp_check("pid -1", setpgid(-1, getpid()), ESRCH);

    /* The child of a child is not a child */
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        pgrp_check("the grandparent", setpgid(ppid, ppid), ESRCH);
        exit(0);
    }

    pgrp_wait_success(pid);
}

/* The caller changes session, its children stay in the old one */
static void setpgid1_other_session(void)
{
    const int c1 = pgrp_create_child(false, false);
    const int c2 = pgrp_create_child(false, true);
    const int old_group = getpgid(0);

    DEVSHELL_CMD_ASSERT(setsid() == getpid());
    pgrp_check("a child in another session", setpgid(c1, c1), EPERM);
    pgrp_check("the same, after execve()", setpgid(c2, c2), EPERM);
    DEVSHELL_CMD_ASSERT(getpgid(c1) == old_group);
    DEVSHELL_CMD_ASSERT(getpgid(c2) == old_group);

    pgrp_end_child(c1);
    pgrp_end_child(c2);
}

static void setpgid1_leader(void)
{
    const int my_pid = getpid();
    int c, sibling;

    printf("A process, on itself\n");
    pgrp_run_in_child(&setpgid1_self);
    pgrp_run_in_child(&setpgid1_self_after_exec);

    printf("A child\n");
    c = pgrp_create_child(false, false);
    pgrp_check("a group of its own", setpgid(c, c), 0);
    DEVSHELL_CMD_ASSERT(getpgid(c) == c);
    pgrp_check("the parent's group", setpgid(c, my_pid), 0);
    DEVSHELL_CMD_ASSERT(getpgid(c) == my_pid);
    pgrp_check("group 0", setpgid(c, 0), 0);
    DEVSHELL_CMD_ASSERT(getpgid(c) == c);

    printf("The leader of the session\n");
    pgrp_check("setpgid(0, 0)", setpgid(0, 0), EPERM);
    pgrp_check("the group it has", setpgid(my_pid, my_pid), EPERM);
    pgrp_check("the child's group", setpgid(0, c), EPERM);
    DEVSHELL_CMD_ASSERT(getpgid(0) == my_pid);

    pgrp_kill_child(c);
    pgrp_check("a dead child", setpgid(c, my_pid), 0);
    DEVSHELL_CMD_ASSERT(getpgid(c) == my_pid);
    pgrp_reap_child(c);

    printf("A child that called execve()\n");
    c = pgrp_create_child(false, true);
    pgrp_check("a group of its own", setpgid(c, c), EACCES);
    pgrp_check("the group it has", setpgid(c, my_pid), EACCES);
    DEVSHELL_CMD_ASSERT(getpgid(c) == my_pid);
    pgrp_end_child(c);

    printf("A child that leads another session\n");
    c = pgrp_create_child(true, false);
    pgrp_check("the group it has", setpgid(c, c), EPERM);
    pgrp_check("the parent's group", setpgid(c, my_pid), EPERM);
    DEVSHELL_CMD_ASSERT(getpgid(c) == c);
    pgrp_end_child(c);

    c = pgrp_create_child(true, true);
    pgrp_check("the same, after execve()", setpgid(c, c), EPERM);
    pgrp_end_child(c);
    pgrp_run_in_child(&setpgid1_other_session);

    printf("Who is not a child\n");
    pgrp_run_in_child(&setpgid1_not_a_child);
    sibling = pgrp_create_child(false, false);
    c = fork();
    DEVSHELL_CMD_ASSERT(c >= 0);

    if (!c) {
        pgrp_check("a sibling", setpgid(sibling, sibling), ESRCH);
        exit(0);
    }

    pgrp_wait_success(c);
    DEVSHELL_CMD_ASSERT(getpgid(sibling) == my_pid);
    pgrp_end_child(sibling);
}

/*
 * Test which processes can change group: the caller, unless it leads a session,
 * and its children, if they are in the same session, don't lead another one and
 * have not called execve() yet.
 */
int cmd_setpgid1(int argc, char **argv)
{
    if (argc > 0 && !strcmp(argv[0], "wait"))
        pgrp_child_wait();

    if (argc > 0 && !strcmp(argv[0], "self")) {
        printf("    After execve():\n");
        setpgid1_self();
        return 0;
    }

    pgrp_run_in_new_session(&setpgid1_leader);
    return 0;
}

/* The caller is not the leader of the session */
static void setpgid2_self(void)
{
    const int c = pgrp_create_child(false, false);
    const int other = pgrp_create_child(true, false);
    const int exec = pgrp_create_child(false, true);
    const int free_pid = pgrp_get_free_pid();

    printf("Groups that don't exist, or are not in the session\n");
    pgrp_check("no such process", setpgid(0, free_pid), EPERM);
    pgrp_check("a process, but not a group", setpgid(0, c), EPERM);
    pgrp_check("a group of another session", setpgid(0, other), EPERM);
    DEVSHELL_CMD_ASSERT(getpgid(0) == getppid());

    pgrp_check("child, no such process", setpgid(c, free_pid), EPERM);
    pgrp_check("child, not a group", setpgid(c, getpid()), EPERM);
    pgrp_check("child, another session", setpgid(c, other), EPERM);
    DEVSHELL_CMD_ASSERT(getpgid(c) == getppid());

    printf("What is checked first\n");
    pgrp_check("group -1", setpgid(0, -1), EINVAL);
    pgrp_check("group -1, no such process", setpgid(free_pid, -1), EINVAL);
    pgrp_check("group -1, after execve()", setpgid(exec, -1), EINVAL);
    pgrp_check("pid -1, group 0", setpgid(-1, 0), EINVAL);
    pgrp_check("no group, after execve()", setpgid(exec, free_pid), EACCES);
    pgrp_check("no group, no process", setpgid(free_pid, free_pid), ESRCH);

    pgrp_end_child(c);
    pgrp_end_child(other);
    pgrp_end_child(exec);
}

/* What a shell does for a pipeline, when its first processes die early */
static void setpgid2_leader(void)
{
    const int a = pgrp_create_child(false, false);
    const int b = pgrp_create_child(false, false);
    const int c = pgrp_create_child(false, false);

    printf("The processes of a pipeline\n");
    pgrp_check("the 2nd one, too early", setpgid(b, a), EPERM);
    pgrp_check("the 1st one", setpgid(a, a), 0);

    pgrp_kill_child(a);
    pgrp_check("the 2nd one, the 1st one is a zombie", setpgid(b, a), 0);
    DEVSHELL_CMD_ASSERT(getpgid(b) == a);

    pgrp_reap_child(a);
    pgrp_check("the 3rd one, the 1st one is reaped", setpgid(c, a), 0);
    DEVSHELL_CMD_ASSERT(getpgid(c) == a);

    pgrp_check("the 3rd one leaves", setpgid(c, 0), 0);
    pgrp_end_child(b);
    pgrp_check("nobody is in the group", setpgid(c, a), EPERM);
    DEVSHELL_CMD_ASSERT(getpgid(c) == c);
    pgrp_end_child(c);

    pgrp_run_in_child(&setpgid2_self);
}

/*
 * Test to which groups a process can be moved: a new one, that it leads, or one
 * that exists in the same session.
 */
int cmd_setpgid2(int argc, char **argv)
{
    pgrp_run_in_new_session(&setpgid2_leader);
    return 0;
}

static void getsid_check(const char *what, int pid, int expected_sid)
{
    const int sid = getsid(pid);

    printf("    %s: session: %d, expected: %d\n", what, sid, expected_sid);
    DEVSHELL_CMD_ASSERT(sid == expected_sid);
}

static void getsid_leader(void)
{
    const int sid = getpid();
    const int c = pgrp_create_child(false, false);
    const int other = pgrp_create_child(true, false);

    getsid_check("the caller", 0, sid);
    getsid_check("the caller, by pid", sid, sid);
    getsid_check("a child", c, sid);
    getsid_check("a child in another session", other, other);

    pgrp_check("the child gets its own group", setpgid(c, c), 0);
    getsid_check("the child", c, sid);
    pgrp_kill_child(c);
    getsid_check("the child, dead", c, sid);

    pgrp_end_child(other);
    pgrp_reap_child(c);

    pgrp_check("getsid(), no such process", getsid(c), ESRCH);
    pgrp_check("getsid(-1)", getsid(-1), ESRCH);
    pgrp_check("getpgid(), no such process", getpgid(c), ESRCH);
    pgrp_check("getpgid(-1)", getpgid(-1), ESRCH);
}

/* Test that getsid() tells the session of any process, not just the caller's */
int cmd_getsid(int argc, char **argv)
{
    pgrp_run_in_new_session(&getsid_leader);
    return 0;
}
