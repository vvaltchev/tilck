/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/modules_config.h>

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "devshell.h"
#include "test_common.h"

/*
 * While a program runs, its file cannot be written: ETXTBSY. That must not
 * outlast the program, nor concern a file that execve() did not run itself: a
 * script, for which it runs the interpreter, or one that it refused.
 */

#define EX_DIR       "/tmp/execve1"
#define EX_FILES                  8

static void
execve1_make_file(const char *path, const char *text)
{
    const int len = strlen(text);
    int fd, rc;

    fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0755);
    DEVSHELL_CMD_ASSERT(fd > 0);
    rc = write(fd, text, len);
    DEVSHELL_CMD_ASSERT(rc == len);
    close(fd);
}

/* Copies the devshell to `path` */
static void
execve1_make_elf(const char *path)
{
    static char buf[4096];
    int in, out, len, rc;

    in = open(get_devshell_path(), O_RDONLY);
    DEVSHELL_CMD_ASSERT(in > 0);
    out = open(path, O_CREAT | O_EXCL | O_WRONLY, 0755);
    DEVSHELL_CMD_ASSERT(out > 0);

    while ((len = read(in, buf, sizeof(buf))) > 0) {
        rc = write(out, buf, len);
        DEVSHELL_CMD_ASSERT(rc == len);
    }

    DEVSHELL_CMD_ASSERT(len == 0);
    close(in);
    close(out);
}

/*
 * Runs `path` in a child, with `in_fd` as its stdin. Returns once execve() is
 * done: the pid of the child, or -errno if execve() failed, as told by the
 * child in a pipe that a successful execve() closes.
 */
static int
execve1_run(const char *path, char **argv, int in_fd)
{
    int pid, rc, wstatus, err = 0;
    int pipefd[2];

    rc = pipe(pipefd);
    DEVSHELL_CMD_ASSERT(rc == 0);

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        fcntl(pipefd[1], F_SETFD, FD_CLOEXEC);
        dup2(in_fd, 0);
        execve(path, argv, shell_env);
        err = errno;
        rc = write(pipefd[1], &err, sizeof(err));
        _exit(rc != sizeof(err));
    }

    close(pipefd[1]);
    rc = read(pipefd[0], &err, sizeof(err));
    close(pipefd[0]);

    if (!rc)
        return pid;

    DEVSHELL_CMD_ASSERT(rc == sizeof(err));
    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    return -err;
}

static void
execve1_wait(int pid, int exp_code)
{
    int rc, wstatus;

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus));
    DEVSHELL_CMD_ASSERT(WEXITSTATUS(wstatus) == exp_code);
}

/*
 * Writes, truncates and removes `path`, then creates other files next to it:
 * one of them can get the inode's memory of the removed one.
 */
static void
execve1_check_not_busy(const char *path)
{
    char other[64];
    int fd, rc;

    fd = open(path, O_WRONLY | O_APPEND);
    printf("    open(O_WRONLY): %s\n", fd < 0 ? strerror(errno) : "ok");
    DEVSHELL_CMD_ASSERT(fd > 0);
    rc = write(fd, "x", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
    close(fd);

    rc = truncate(path, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = unlink(path);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int i = 0; i < EX_FILES; i++) {
        sprintf(other, EX_DIR "/other%d", i);
        execve1_make_file(other, "other");
    }

    for (int i = 0; i < EX_FILES; i++) {
        sprintf(other, EX_DIR "/other%d", i);
        rc = unlink(other);
        DEVSHELL_CMD_ASSERT(rc == 0);
    }
}

static void
execve1_script(void)
{
    static const char path[] = EX_DIR "/script";
    char *argv[] = { (char *)path, NULL };
    int pid;

    printf("A script\n");
    execve1_make_file(path, "#!/bin/sh\nexit 7\n");
    pid = execve1_run(path, argv, 0);
    DEVSHELL_CMD_ASSERT(pid > 0);
    execve1_wait(pid, 7);
    execve1_check_not_busy(path);
}

static void
execve1_text(void)
{
    static const char path[] = EX_DIR "/text";
    char *argv[] = { (char *)path, NULL };
    int rc;

    printf("A file that is neither a program nor a script\n");
    execve1_make_file(path, "just some text\n");
    rc = execve1_run(path, argv, 0);
    DEVSHELL_CMD_ASSERT(rc == -ENOEXEC);
    execve1_check_not_busy(path);
}

/* Tilck limits the number of the arguments: a good program is refused too */
static void
execve1_too_many_args(void)
{
    static const char path[] = EX_DIR "/elf_args";
    char *argv[64];
    int rc;

    for (int i = 0; i < ARRAY_SIZE(argv) - 1; i++)
        argv[i] = (char *)path;

    argv[ARRAY_SIZE(argv) - 1] = NULL;

    printf("A program with too many arguments\n");
    execve1_make_elf(path);
    rc = execve1_run(path, argv, 0);
    DEVSHELL_CMD_ASSERT(rc == -E2BIG);
    execve1_check_not_busy(path);
}

static void
execve1_running_elf(void)
{
    static const char path[] = EX_DIR "/elf";
    char *argv[] = { "devshell", "-c", "execve1", "wait_byte", NULL };
    int pipefd[2];
    int fd, pid, rc;

    printf("A program, while it runs and after\n");
    execve1_make_elf(path);
    rc = pipe(pipefd);
    DEVSHELL_CMD_ASSERT(rc == 0);

    pid = execve1_run(path, argv, pipefd[0]);
    DEVSHELL_CMD_ASSERT(pid > 0);

    fd = open(path, O_WRONLY);
    DEVSHELL_CMD_ASSERT(fd < 0 && errno == ETXTBSY);
    rc = truncate(path, 0);
    DEVSHELL_CMD_ASSERT(rc < 0 && errno == ETXTBSY);

    /* Let the program end */
    rc = write(pipefd[1], "x", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
    execve1_wait(pid, 0);
    close(pipefd[0]);
    close(pipefd[1]);
    execve1_check_not_busy(path);
}

/* The program does a fork() and a vfork() that fail (see fork2), and exits */
static void
execve1_failed_forks(void)
{
    static const char path[] = EX_DIR "/elf_fork";
    char *argv[] = { "devshell", "-c", "fork2", "fail", NULL };
    int pid;

    printf("A program that fails to create a process\n");
    execve1_make_elf(path);
    pid = execve1_run(path, argv, 0);
    DEVSHELL_CMD_ASSERT(pid > 0);
    execve1_wait(pid, 0);
    execve1_check_not_busy(path);
}

int cmd_execve1(int argc, char **argv)
{
    char c;
    int rc;

    if (argc > 0 && !strcmp(argv[0], "wait_byte"))
        return read(0, &c, 1) != 1;

    rc = mkdir(EX_DIR, 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    execve1_script();
    execve1_text();

    if (running_on_tilck()) {

        execve1_too_many_args();

        if (MOD_systests)
            execve1_failed_forks();
    }

    execve1_running_elf();

    rc = rmdir(EX_DIR);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}
