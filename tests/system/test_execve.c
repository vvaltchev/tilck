/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_mm.h>
#include <tilck_gen_headers/modules_config.h>

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "devshell.h"
#include "sysenter.h"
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

/* Checks open() of a file that can be executed but not read */
static void
execve2_check_not_readable(const char *path)
{
    int fd;

    fd = open(path, O_RDONLY);
    DEVSHELL_CMD_ASSERT(fd < 0 && errno == EACCES);

    /* Bits with no meaning for open(), which might have one in the kernel */
    for (int i = 23; i < 31; i++) {
        fd = open(path, O_RDONLY | (1 << i));
        DEVSHELL_CMD_ASSERT(fd < 0 && errno == EACCES);
    }
}

/* Runs the program `path` with each mode of its file. Returns the failures */
static int
execve2_check_modes(const char *path)
{
    char *argv[] = { "devshell", "-c", "execve2", "run", NULL };
    int pid, rc, exp_res, failures = 0;
    mode_t mode;

    for (int i = 0; i < 8; i++) {

        mode = i << 6;
        exp_res = mode & 0100 ? 0 : -EACCES;
        rc = chmod(path, mode);
        DEVSHELL_CMD_ASSERT(rc == 0);

        pid = execve1_run(path, argv, 0);
        rc = pid < 0 ? pid : 0;
        printf("A program, mode %04o: %d, expected: %d\n", mode, rc, exp_res);
        failures += rc != exp_res;

        if (pid > 0)
            execve1_wait(pid, 0);

        if (!(mode & 0400))
            execve2_check_not_readable(path);
    }

    return failures;
}

/* The shell runs, for a script that it cannot read. Returns the failures */
static int
execve2_check_script(const char *path)
{
    char *argv[] = { (char *)path, NULL };
    int pid, rc, wstatus, code;

    pid = execve1_run(path, argv, 0);
    printf("A script, mode 0111: %d, expected: 0\n", pid < 0 ? pid : 0);

    if (pid < 0)
        return 1;

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus));

    code = WEXITSTATUS(wstatus);
    printf("Exit code of the shell: %d, expected: not 0, nor 7\n", code);

    return code == 0 || code == 7;
}

/*
 * To run a program takes the permission to execute its file, and only that. A
 * file that cannot be read is still such for any program, as the interpreter of
 * a script, which opens it as any other file.
 */
int cmd_execve2(int argc, char **argv)
{
    static const char elf[] = EX_DIR "/elf";
    static const char text[] = EX_DIR "/text";
    static const char script[] = EX_DIR "/script";
    char *text_argv[] = { (char *)text, NULL };
    int rc, failures = 0;

    if (argc > 0 && !strcmp(argv[0], "run"))
        return 0;

    if (!running_on_tilck() && !getuid()) {
        fprintf(stderr, "[SKIP]: the results are not those that root gets\n");
        return 0;
    }

    rc = mkdir(EX_DIR, 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    execve1_make_elf(elf);
    execve1_make_file(text, "just some text\n");
    execve1_make_file(script, "#!/bin/sh\nexit 7\n");
    rc = chmod(text, 0111);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = chmod(script, 0111);
    DEVSHELL_CMD_ASSERT(rc == 0);

    failures += execve2_check_modes(elf);
    failures += execve2_check_script(script);

    rc = execve1_run(text, text_argv, 0);
    printf("Some text, mode 0111: %d, expected: %d\n", rc, -ENOEXEC);
    failures += rc != -ENOEXEC;

    rc = unlink(elf);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = unlink(text);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = unlink(script);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = rmdir(EX_DIR);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(failures == 0);
    return 0;
}

/* What is not a regular file cannot be executed, whatever its mode is */
int cmd_execve3(int argc, char **argv)
{
    static const char dir[] = EX_DIR "/d";
    static const char script[] = EX_DIR "/script";
    static const char *const paths[] = {
        "/", "/dev", "/dev/null", EX_DIR, EX_DIR "/", EX_DIR "/.", dir, script,
    };

    char *child_argv[] = { "program", NULL };
    int rc, failures = 0;

    rc = mkdir(EX_DIR, 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = mkdir(dir, 0644);
    DEVSHELL_CMD_ASSERT(rc == 0);
    execve1_make_file(script, "#!" EX_DIR "\n");  /* run by a directory */

    for (int i = 0; i < ARRAY_SIZE(paths); i++) {
        rc = execve1_run(paths[i], child_argv, 0);
        printf("%s: %d, expected: %d\n", paths[i], rc, -EACCES);
        failures += rc != -EACCES;
    }

    rc = unlink(script);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = rmdir(dir);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = rmdir(EX_DIR);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return failures != 0;
}

#define EX4_HDR_SIZE    128     /* how much of a file the kernel looks at */
#define EX4_SCRIPT1     "/tmp/execve4_1"
#define EX4_SCRIPT2     "/tmp/execve4_2"
#define EX4_NOT_A_PROG  "/tmp/execve4_3"

static void execve4_child(void)
{
    char *const args[] = { EX4_SCRIPT1, NULL };

    execve(EX4_SCRIPT1, args, shell_env);
    DEVSHELL_CMD_ASSERT(errno == ENOEXEC);

    execve(EX4_SCRIPT2, args, shell_env);
    printf("Script with no end of the line: errno: %d\n", errno);
    DEVSHELL_CMD_ASSERT(errno == ENOEXEC);
}

/*
 * A script whose first line does not end where the header of the file does: the
 * kernel has to stop there. After that, in its memory, there's the header of
 * the interpreter of the previous script, "xx\n", which has an end of line.
 */
int cmd_execve4(int argc, char **argv)
{
    char text[EX4_HDR_SIZE];

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    /* The first space after the path is the last character before the end */
    memset(text, 'n', sizeof(text));
    memcpy(text, "#! /", 4);
    text[EX4_HDR_SIZE - 2] = ' ';
    text[EX4_HDR_SIZE - 1] = 0;

    execve1_make_file(EX4_NOT_A_PROG, "xx\n");
    execve1_make_file(EX4_SCRIPT1, "#!" EX4_NOT_A_PROG "\n");
    execve1_make_file(EX4_SCRIPT2, text);

    sigh_run("Two scripts", &execve4_child, 0);

    unlink(EX4_NOT_A_PROG);
    unlink(EX4_SCRIPT1);
    unlink(EX4_SCRIPT2);
    return 0;
}

static const char ex5_path[] = EX_DIR "/elf";

/* Runs the program of the test, which has to be busy or not */
static void
execve5_check(const char *when, bool exp_busy)
{
    char *argv[] = { "devshell", "-c", "execve2", "run", NULL };
    const int exp_res = exp_busy ? -ETXTBSY : 0;
    const int pid = execve1_run(ex5_path, argv, 0);
    const int res = pid < 0 ? pid : 0;

    printf("    %-44s: %d, expected: %d\n", when, res, exp_res);

    if (pid > 0)
        execve1_wait(pid, 0);

    DEVSHELL_CMD_ASSERT(res == exp_res);
}

/* Three pages of the program of the test, with no descriptor */
static char *
execve5_map(int open_flags, int prot)
{
    char *map;
    int fd;

    fd = open(ex5_path, open_flags);
    DEVSHELL_CMD_ASSERT(fd > 0);
    map = mmap(NULL, 3 * getpagesize(), prot, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);
    close(fd);
    return map;
}

/* Un-maps some of the pages of execve5_map() */
static void
execve5_unmap(char *map, int first, int count)
{
    const size_t pg = getpagesize();
    int rc;

    rc = munmap(map + first * pg, count * pg);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

static void
execve5_munmap(void)
{
    char *map;

    printf("munmap()\n");
    map = execve5_map(O_RDONLY, PROT_READ);
    execve5_check("a mapping made to read", false);
    execve5_unmap(map, 0, 3);

    map = execve5_map(O_RDWR, PROT_READ);
    execve5_check("a read-only one, of a file open to write", true);
    execve5_unmap(map, 0, 3);
    execve5_check("no mapping", false);

    map = execve5_map(O_RDWR, PROT_READ | PROT_WRITE);
    execve5_check("a mapping made to write", true);
    execve5_unmap(map, 1, 1);
    execve5_check("the first and the last page of it", true);
    execve5_unmap(map, 0, 1);
    execve5_check("the last page of it", true);
    execve5_unmap(map, 2, 1);
    execve5_check("no mapping", false);
}

/*
 * A child that has the mapping, its own or the one of its parent, until its end
 * or until it runs another program.
 */
static void
execve5_child(bool inherited, bool exec)
{
    char *argv[] = { "devshell", "-c", "execve1", "wait_byte", NULL };
    int ready[2], go[2];
    char *map = NULL;
    int pid, rc;
    char c;

    printf("A child with %s mapping, then %s\n",
           inherited ? "its parent's" : "its own",
           exec ? "execve()" : "_exit()");

    rc = pipe(ready);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = pipe(go);
    DEVSHELL_CMD_ASSERT(rc == 0);

    if (inherited)
        map = execve5_map(O_RDWR, PROT_READ | PROT_WRITE);

    fflush(stdout);
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        close(ready[0]);
        close(go[1]);
        fcntl(ready[1], F_SETFD, FD_CLOEXEC);

        if (!inherited)
            execve5_map(O_RDWR, PROT_READ | PROT_WRITE);

        rc = write(ready[1], "r", 1);
        DEVSHELL_CMD_ASSERT(rc == 1);
        rc = read(go[0], &c, 1);
        DEVSHELL_CMD_ASSERT(rc == 1);

        if (exec) {
            dup2(go[0], 0);
            execve(get_devshell_path(), argv, shell_env);
        }

        _exit(exec);
    }

    close(ready[1]);
    close(go[0]);
    rc = read(ready[0], &c, 1);
    DEVSHELL_CMD_ASSERT(rc == 1);

    if (inherited)
        execve5_unmap(map, 0, 3);

    execve5_check("only the child has the mapping", true);

    /* Wait for the end of the child, or of its execve() */
    rc = write(go[1], "g", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
    rc = read(ready[0], &c, 1);
    DEVSHELL_CMD_ASSERT(rc == 0);

    if (exec) {
        execve5_check("the child runs another program", false);
        rc = write(go[1], "x", 1);
        DEVSHELL_CMD_ASSERT(rc == 1);
    }

    execve1_wait(pid, 0);
    execve5_check("no child", false);
    close(ready[0]);
    close(go[1]);
}

static void
execve5_vfork(bool exec)
{
    char *volatile map = NULL;
    int pid;

    printf("A vforked child that maps the file, then %s\n",
           exec ? "execve()" : "_exit()");

    fflush(stdout);

    if (!(pid = vfork())) {

        map = execve5_map(O_RDWR, PROT_READ | PROT_WRITE);

        if (exec)
            execl(get_devshell_path(), "devshell", "-h", NULL);

        _exit(exec);
    }

    DEVSHELL_CMD_ASSERT(pid > 0);
    execve1_wait(pid, 0);
    execve5_check("the parent has the mapping", true);
    execve5_unmap(map, 0, 3);
    execve5_check("no mapping", false);
}

/*
 * A file that somebody can write cannot be run: ETXTBSY. A mapping made with a
 * descriptor that could write keeps it so, with no descriptor anymore, until
 * its last page is un-mapped, in the last process that has it.
 */
int cmd_execve5(int argc, char **argv)
{
    int rc;

    rc = mkdir(EX_DIR, 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);
    execve1_make_elf(ex5_path);

    execve5_munmap();

    for (int i = 0; i < 4; i++)
        execve5_child(i & 1, i & 2);

    execve5_vfork(false);
    execve5_vfork(true);

    execve1_check_not_busy(ex5_path);
    rc = rmdir(EX_DIR);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

#define EX6_MEM_SIZE         (16 * MB)

static const char ex6_path[] = EX_DIR "/elf";

/* All the bytes of the code of this program */
static unsigned
execve6_sum_code(void)
{
    extern const unsigned char __executable_start[], etext[];
    unsigned sum = 0;

    for (const unsigned char *p = __executable_start; p < etext; p++)
        sum = sum * 31 + *p;

    return sum;
}

/* The pages of the code are the ones of the file: nobody can write there */
static void
execve6_write_code(void *unused)
{
    *(volatile unsigned char *)(ulong)&execve6_sum_code = 0;
}

static void
execve6_check_code_is_read_only(void)
{
    int fds[2], rc;

    rc = pipe(fds);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = write(fds[1], "x", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
    rc = read(fds[0], (void *)(ulong)&execve6_sum_code, 1);
    DEVSHELL_CMD_ASSERT(rc < 0 && errno == EFAULT);
    close(fds[0]);
    close(fds[1]);

    rc = test_sig(&execve6_write_code, NULL, SIGSEGV, 0, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

/*
 * The program: it waits, and then its code has to be the one that it was, also
 * the pages that it has not used yet, and in its children too.
 */
static int
execve6_program(const char *exp_sum)
{
    const unsigned exp = strtoul(exp_sum, NULL, 10);
    int pid;
    char c;

    if (read(0, &c, 1) != 1 || execve6_sum_code() != exp)
        return 1;

    if (!(pid = fork()))
        _exit(execve6_sum_code() != exp);

    DEVSHELL_CMD_ASSERT(pid > 0);
    execve1_wait(pid, 0);

    if (!(pid = vfork()))
        _exit(execve6_sum_code() != exp);

    DEVSHELL_CMD_ASSERT(pid > 0);
    execve1_wait(pid, 0);

    if (!(pid = vfork())) {
        execl("/bin/sh", "sh", "-c", "exit 7", NULL);
        _exit(1);
    }

    DEVSHELL_CMD_ASSERT(pid > 0);
    execve1_wait(pid, 7);
    execve6_check_code_is_read_only();
    return execve6_sum_code() != exp;
}

struct ex6_run {
    int pid;
    int pipefd[2];
};

static void
execve6_start(struct ex6_run *r)
{
    char sum[16];
    char *argv[] = { "devshell", "-c", "execve6", "run", sum, NULL };
    int rc;

    sprintf(sum, "%u", execve6_sum_code());
    rc = pipe(r->pipefd);
    DEVSHELL_CMD_ASSERT(rc == 0);

    r->pid = execve1_run(ex6_path, argv, r->pipefd[0]);
    DEVSHELL_CMD_ASSERT(r->pid > 0);
}

static void
execve6_end(struct ex6_run *r)
{
    int rc;

    rc = write(r->pipefd[1], "x", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
    execve1_wait(r->pid, 0);
    close(r->pipefd[0]);
    close(r->pipefd[1]);
}

/* The new files and a lot of memory take what is free, and nothing else */
static void
execve6_use_free_memory(void)
{
    char path[64];
    char *mem;
    int rc;

    for (int i = 0; i < EX_FILES; i++) {

        char *argv[] = { path, NULL };

        sprintf(path, EX_DIR "/other%d", i);
        execve1_make_file(path, "#!/bin/sh\nexit 7\n");
        rc = execve1_run(path, argv, 0);
        DEVSHELL_CMD_ASSERT(rc > 0);
        execve1_wait(rc, 7);
    }

    mem = mmap(NULL,
               EX6_MEM_SIZE,
               PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS,
               -1,
               0);

    DEVSHELL_CMD_ASSERT(mem != MAP_FAILED);
    memset(mem, 0xff, EX6_MEM_SIZE);
    rc = munmap(mem, EX6_MEM_SIZE);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int i = 0; i < EX_FILES; i++) {
        sprintf(path, EX_DIR "/other%d", i);
        rc = unlink(path);
        DEVSHELL_CMD_ASSERT(rc == 0);
    }
}

/*
 * A file that two processes run is removed. They go on with it to the end, each
 * one, and nothing of the file can be given to others before that. After that,
 * nothing is left of it.
 */
int cmd_execve6(int argc, char **argv)
{
    struct ex6_run r[2];
    struct stat statbuf;
    long before, after;
    bool has_mem;
    int fd, rc;

    if (argc > 1 && !strcmp(argv[0], "run"))
        return execve6_program(argv[1]);

    rc = mkdir(EX_DIR, 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    printf("Two processes run a program, and one ends\n");
    execve1_make_elf(ex6_path);
    execve6_start(&r[0]);
    execve6_start(&r[1]);
    execve6_end(&r[0]);
    fd = open(ex6_path, O_WRONLY);
    DEVSHELL_CMD_ASSERT(fd < 0 && errno == ETXTBSY);
    execve6_end(&r[1]);
    execve1_check_not_busy(ex6_path);

    printf("Two processes run a program that is removed\n");
    has_mem = get_kernel_used_mem(&before);
    execve1_make_elf(ex6_path);
    rc = stat(ex6_path, &statbuf);
    DEVSHELL_CMD_ASSERT(rc == 0);
    execve6_start(&r[0]);
    execve6_start(&r[1]);
    rc = unlink(ex6_path);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = access(ex6_path, F_OK);
    DEVSHELL_CMD_ASSERT(rc < 0 && errno == ENOENT);

    execve6_use_free_memory();
    execve6_end(&r[0]);
    execve6_use_free_memory();
    execve6_end(&r[1]);

    if (has_mem) {
        get_kernel_used_mem(&after);
        printf("Memory still in use: %ld bytes, the file had: %ld\n",
               after - before, (long)statbuf.st_size);
        DEVSHELL_CMD_ASSERT(after - before < (long)statbuf.st_size / 2);
    }

    rc = rmdir(EX_DIR);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/* How a program of execve7 ends, after its file has lost its name */
static const char *const ex7_ends[] = { "exit", "SIGKILL", "execve" };

static void
execve7_run(const char *end)
{
    static const char new_path[] = EX_DIR "/new";
    char *argv[] = { "devshell", "-c", "execve7", (char *)end, NULL };
    const int exp_status = strcmp(end, "SIGKILL") ? 0 : SIGKILL;
    int pid, fd, rc, wstatus, pipefd[2];

    printf("A program whose file is replaced, then: %s\n", end);
    execve1_make_elf(ex6_path);
    execve1_make_file(new_path, "new");
    rc = pipe(pipefd);
    DEVSHELL_CMD_ASSERT(rc == 0);

    pid = execve1_run(ex6_path, argv, pipefd[0]);
    DEVSHELL_CMD_ASSERT(pid > 0);
    fd = open(ex6_path, O_WRONLY);
    DEVSHELL_CMD_ASSERT(fd < 0 && errno == ETXTBSY);
    rc = truncate(ex6_path, 0);
    DEVSHELL_CMD_ASSERT(rc < 0 && errno == ETXTBSY);

    /* Now that's the name of another file, which nobody runs */
    rc = rename(new_path, ex6_path);
    DEVSHELL_CMD_ASSERT(rc == 0);
    execve1_check_not_busy(ex6_path);

    if (exp_status == SIGKILL) {

        rc = kill(pid, SIGKILL);
        DEVSHELL_CMD_ASSERT(rc == 0);

    } else {

        /* Let the program go on */
        rc = write(pipefd[1], "x", 1);
        DEVSHELL_CMD_ASSERT(rc == 1);
    }

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(wstatus == exp_status);
    close(pipefd[0]);
    close(pipefd[1]);
}

static void
execve7_all_ends(void *unused)
{
    for (int i = 0; i < ARRAY_SIZE(ex7_ends); i++)
        execve7_run(ex7_ends[i]);
}

/*
 * Another file takes the name of a program that runs. The program goes on with
 * the old one, which nobody can find anymore. When the program ends, or runs
 * another one, all the memory of both goes back.
 */
int cmd_execve7(int argc, char **argv)
{
    char *next[] = { "devshell", "-c", "execve2", "run", NULL };
    char c;
    int rc;

    if (argc > 0) {

        /* We are the program: wait for the new file */
        rc = read(0, &c, 1);
        DEVSHELL_CMD_ASSERT(rc == 1);

        if (!strcmp(argv[0], "execve"))
            execve(get_devshell_path(), next, shell_env);

        return strcmp(argv[0], "exit");
    }

    rc = mkdir(EX_DIR, 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    check_mem_given_back(&execve7_all_ends);

    rc = rmdir(EX_DIR);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/*
 * A program made here, for the tests that break its ELF headers: two segments,
 * its code and its data, a page each. The code does just exit(42).
 */

#define SMALL_ELF_PATH     "/tmp/small_elf"
#define SMALL_ELF_CODE_VA      0x10000000ul
#define SMALL_ELF_DATA_VA      0x10002000ul
#define SMALL_ELF_EXIT_CODE              42

struct small_elf {

    union {

        struct {
            ElfW(Ehdr) eh;
            ElfW(Phdr) code_ph;
            ElfW(Phdr) data_ph;
        };

        char headers[4096];
    };

    unsigned char code[4096];
    unsigned char data[4096];
};

static struct small_elf small_elf;

static const unsigned char small_elf_code[] =
{
#if defined(__i386__)
    0xb8, 0x01, 0x00, 0x00, 0x00,         /* mov eax, 1  */
    0xbb, 0x2a, 0x00, 0x00, 0x00,         /* mov ebx, 42 */
    0xcd, 0x80,                           /* int 0x80    */
#elif defined(__x86_64__)
    0xb8, 0x3c, 0x00, 0x00, 0x00,         /* mov eax, 60 */
    0xbf, 0x2a, 0x00, 0x00, 0x00,         /* mov edi, 42 */
    0x0f, 0x05,                           /* syscall     */
#elif defined(__riscv)
    0x93, 0x08, 0xd0, 0x05,               /* li a7, 93   */
    0x13, 0x05, 0xa0, 0x02,               /* li a0, 42   */
    0x73, 0x00, 0x00, 0x00,               /* ecall       */
#else
    #error Architecture not supported.
#endif
};

/* Makes in `small_elf` a program with nothing wrong */
static void
small_elf_reset(void)
{
    struct small_elf *const e = &small_elf;
    int fd, rc;

    memset(e, 0, sizeof(*e));
    memcpy(e->code, small_elf_code, sizeof(small_elf_code));
    memset(e->data, 'D', sizeof(e->data));

    /* What tells the architecture of the program is taken from a real one */
    fd = open(get_devshell_path(), O_RDONLY);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    rc = read(fd, &e->eh, sizeof(e->eh));
    DEVSHELL_CMD_ASSERT(rc == sizeof(e->eh));
    close(fd);

    e->eh.e_entry = SMALL_ELF_CODE_VA;
    e->eh.e_phoff = offsetof(struct small_elf, code_ph);
    e->eh.e_phnum = 2;
    e->eh.e_shoff = 0;
    e->eh.e_shnum = 0;
    e->eh.e_shstrndx = 0;

    e->code_ph = (ElfW(Phdr)) {
        .p_type = PT_LOAD,
        .p_flags = PF_R | PF_X,
        .p_offset = offsetof(struct small_elf, code),
        .p_vaddr = SMALL_ELF_CODE_VA,
        .p_filesz = sizeof(e->code),
        .p_memsz = sizeof(e->code),
        .p_align = 4096,
    };

    e->data_ph = (ElfW(Phdr)) {
        .p_type = PT_LOAD,
        .p_flags = PF_R | PF_W,
        .p_offset = offsetof(struct small_elf, data),
        .p_vaddr = SMALL_ELF_DATA_VA,
        .p_filesz = sizeof(e->data),
        .p_memsz = sizeof(e->data),
        .p_align = 4096,
    };
}

/*
 * Runs the program at SMALL_ELF_PATH. Returns its exit code, 128 + N if it was
 * killed by the signal N, or -errno if execve() failed.
 */
static int
small_elf_exec(void)
{
    char *argv[] = { SMALL_ELF_PATH, NULL };
    int rc, wstatus;
    const int pid = execve1_run(SMALL_ELF_PATH, argv, 0);

    if (pid < 0)
        return pid;

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);

    if (WIFSIGNALED(wstatus))
        return 128 + WTERMSIG(wstatus);

    return WEXITSTATUS(wstatus);
}

/* Writes `small_elf` in its file */
static void
small_elf_write(void)
{
    int fd, rc;

    fd = open(SMALL_ELF_PATH, O_CREAT | O_EXCL | O_WRONLY, 0755);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    rc = write(fd, &small_elf, sizeof(small_elf));
    DEVSHELL_CMD_ASSERT(rc == sizeof(small_elf));
    close(fd);
}

/* Writes `small_elf` in a file, runs it as small_elf_exec() and removes it */
static int
small_elf_run(void)
{
    int rc, res;

    small_elf_write();
    res = small_elf_exec();
    rc = unlink(SMALL_ELF_PATH);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return res;
}

/*
 * A program with a segment that is not, all of it, in the user space. Nothing
 * of the program can be loaded: the bytes of the segment would go there.
 */
int cmd_elf_bad_addr(int argc, char **argv)
{
    static const struct {
        const char *where;
        ulong vaddr;
        ulong memsz;
    } cases[] = {
        { "in the memory of the kernel",    BASE_VA + 16 * MB,    4096     },
        { "in the vdso page of the kernel", USER_VDSO_VADDR,      4096     },
        { "in the last page of all",        -4096ul,              4096     },
        { "from the user space to its end", BASE_VA - 4096,       8192     },
        { "all around the address space",   SMALL_ELF_DATA_VA,    -4096ul  },
        { "in the page of NULL",            0,                    4096     },
    };

    int rc, failures = 0;

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    small_elf_reset();
    rc = small_elf_run();
    printf("A good program: %d, expected: %d\n", rc, SMALL_ELF_EXIT_CODE);
    DEVSHELL_CMD_ASSERT(rc == SMALL_ELF_EXIT_CODE);

    for (int i = 0; i < 2 * ARRAY_SIZE(cases); i++) {

        const int n = i / 2;
        const bool writable = !(i % 2);

        printf("A %s segment %s: %#lx bytes at %#lx\n",
               writable ? "writable" : "read-only",
               cases[n].where, cases[n].memsz, cases[n].vaddr);

        small_elf_reset();
        small_elf.data_ph.p_flags = writable ? PF_R | PF_W : PF_R;
        small_elf.data_ph.p_vaddr = cases[n].vaddr;
        small_elf.data_ph.p_memsz = cases[n].memsz;

        rc = small_elf_run();
        printf("    %d, expected: %d\n", rc, -ENOEXEC);
        failures += rc != -ENOEXEC;
    }

    DEVSHELL_CMD_ASSERT(failures == 0);
    return 0;
}

/* A program with a segment that has more bytes in the file than in memory */
int cmd_elf_bad_size(int argc, char **argv)
{
    static const struct {
        ulong filesz;
        ulong memsz;
        int res;
    } cases[] = {
        {     0,  8192, SMALL_ELF_EXIT_CODE },
        {   100,  8192, SMALL_ELF_EXIT_CODE },
        {  4096,  4096, SMALL_ELF_EXIT_CODE },
        {   101,   100, -ENOEXEC            },
        {  4096,  4095, -ENOEXEC            },
        {  4096,     0, -ENOEXEC            },
        {  4097,  4096, -ENOEXEC            },
        {  8192,  4096, -ENOEXEC            },
        {  -1ul,  4096, -ENOEXEC            },
    };

    int rc, failures = 0;

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {

        printf("%#lx bytes in the file, %#lx in memory\n",
               cases[i].filesz, cases[i].memsz);

        small_elf_reset();
        small_elf.data_ph.p_filesz = cases[i].filesz;
        small_elf.data_ph.p_memsz = cases[i].memsz;

        rc = small_elf_run();
        printf("    %d, expected: %d\n", rc, cases[i].res);
        failures += rc != cases[i].res;
    }

    DEVSHELL_CMD_ASSERT(failures == 0);
    return 0;
}

/*
 * Runs `small_elf` from a file that nobody can write, where the page of the
 * code is a hole if `hole` is set. That page of the file must stay as it was,
 * and execve() must fail. Returns the failures.
 */
static int
elf_overlap_run(bool hole)
{
    static unsigned char page[4096];
    const off_t code_off = offsetof(struct small_elf, code);
    const off_t data_off = offsetof(struct small_elf, data);
    int fd, rc, failures = 0;

    if (hole)
        memset(small_elf.code, 0, sizeof(small_elf.code));

    fd = open(SMALL_ELF_PATH, O_CREAT | O_EXCL | O_RDWR, 0755);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    rc = write(fd, small_elf.headers, sizeof(small_elf.headers));
    DEVSHELL_CMD_ASSERT(rc == sizeof(small_elf.headers));

    if (!hole) {
        rc = pwrite(fd, small_elf.code, sizeof(small_elf.code), code_off);
        DEVSHELL_CMD_ASSERT(rc == sizeof(small_elf.code));
    }

    rc = pwrite(fd, small_elf.data, sizeof(small_elf.data), data_off);
    DEVSHELL_CMD_ASSERT(rc == sizeof(small_elf.data));
    close(fd);
    rc = chmod(SMALL_ELF_PATH, 0555);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = small_elf_exec();
    printf("    %d, expected: %d\n", rc, -ENOEXEC);
    failures += rc != -ENOEXEC;

    fd = open(SMALL_ELF_PATH, O_RDONLY);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    rc = pread(fd, page, sizeof(page), code_off);
    DEVSHELL_CMD_ASSERT(rc == sizeof(page));
    close(fd);

    if (memcmp(page, small_elf.code, sizeof(page))) {
        printf("    The file has changed, with no permission to write it\n");
        failures++;
    }

    rc = unlink(SMALL_ELF_PATH);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return failures;
}

/*
 * A program with two segments in the same page. A read-only segment can be the
 * very pages of the file, or the zero page of the kernel for a hole of it: the
 * bytes of a writable segment must not go there.
 */
int cmd_elf_overlap(int argc, char **argv)
{
    bool damaged;
    int failures = 0;

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    printf("The data over the code\n");
    small_elf_reset();
    small_elf.data_ph.p_vaddr = SMALL_ELF_CODE_VA;
    failures += elf_overlap_run(false);

    printf("The data over a hole of the file\n");
    failures += elf_overlap_run(true);
    damaged = kernel_zeros_damaged();

    printf("The code ends in the page where the data begins\n");
    small_elf_reset();
    small_elf.data_ph.p_vaddr = SMALL_ELF_CODE_VA + 4096;
    small_elf.code_ph.p_memsz = 4097;
    failures += elf_overlap_run(false);

    printf("The code over the data, that comes first\n");
    small_elf_reset();
    small_elf.data_ph.p_vaddr = SMALL_ELF_CODE_VA;
    small_elf.code_ph.p_flags = PF_R | PF_W;
    small_elf.data_ph.p_flags = PF_R | PF_X;
    failures += elf_overlap_run(false);

    DEVSHELL_CMD_ASSERT(!damaged);
    DEVSHELL_CMD_ASSERT(failures == 0);
    return 0;
}

/* A program with no program headers at all */
int cmd_elf_no_phdrs(int argc, char **argv)
{
    int rc;

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    small_elf_reset();
    small_elf.eh.e_phnum = 0;
    rc = small_elf_run();
    printf("No program headers: %d, expected: %d\n", rc, -ENOEXEC);
    DEVSHELL_CMD_ASSERT(rc == -ENOEXEC);
    return 0;
}

struct elf_area_case {
    ulong vaddr;
    ulong memsz;
    int res;
};

/* Runs a program with its data there, once with each of the two flags */
static void
elf_check_area(const struct elf_area_case *cases, int count)
{
    int rc, failures = 0;

    for (int i = 0; i < 2 * count; i++) {

        const struct elf_area_case *const c = &cases[i / 2];
        const bool writable = !(i % 2);

        printf("%s: %#lx bytes at %#lx\n",
               writable ? "Writable" : "Read-only", c->memsz, c->vaddr);

        small_elf_reset();
        small_elf.data_ph.p_vaddr = c->vaddr;
        small_elf.data_ph.p_memsz = c->memsz;

        if (!writable) {

            /* Nobody has to copy it, even if the file has not all of it */
            small_elf.data_ph.p_flags = PF_R;
            small_elf.data_ph.p_filesz = c->memsz;
        }

        rc = small_elf_run();
        printf("    %d, expected: %d\n", rc, c->res);
        failures += rc != c->res;
    }

    DEVSHELL_CMD_ASSERT(failures == 0);
}

/* A program with a segment in the area for the mappings, all or in part */
int cmd_elf_in_mmap(int argc, char **argv)
{
    const ulong area = USER_MMAP_BEGIN;
    const ulong area_end = area + USER_MMAP_MAX_SZ;
    const struct elf_area_case cases[] = {
        { area - 4096,     4096,                    SMALL_ELF_EXIT_CODE },
        { area_end,        4096,                    SMALL_ELF_EXIT_CODE },
        { area - 4096,     4097,                    -ENOEXEC            },
        { area,            4096,                    -ENOEXEC            },
        { area + 1 * MB,   4096,                    -ENOEXEC            },
        { area_end - 4096, 8192,                    -ENOEXEC            },
        { area - 4096,     area_end - area + 8192,  -ENOEXEC            },
    };

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    elf_check_area(cases, ARRAY_SIZE(cases));
    return 0;
}

/*
 * The same for the stack, that ends where the user space does. On Linux, such a
 * segment takes the place of the pages of the stack: a signal might kill the
 * program before it starts. Here, execve() fails.
 */
int cmd_elf_in_stack(int argc, char **argv)
{
    static const struct elf_area_case cases[] = {
        { BASE_VA - 4096,    4096,      -ENOEXEC },     /* its last page */
        { BASE_VA - 8 * MB,  8 * MB,    -ENOEXEC },     /* all of it */
    };

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    elf_check_area(cases, ARRAY_SIZE(cases));
    return 0;
}

/*
 * Makes the program access the byte at `addr`, and nothing else: if it reads
 * it, the byte is its exit code. If it writes it, the exit code is the usual
 * one.
 */
static void
small_elf_set_access(unsigned addr, bool write)
{
    unsigned char *const code = small_elf.code;

#if defined(__riscv)

    const unsigned hi = (addr + 0x800) & ~0xfffu;
    const unsigned lo = addr - hi;                    /* signed, 12 bits */
    const unsigned load[] = {
        0x000007b7 | hi,                              /* lui a5, hi      */
        0x0007c503 | (lo & 0xfff) << 20,              /* lbu a0, lo(a5)  */
        0x05d00893,                                   /* li a7, 93       */
        0x00000073,                                   /* ecall           */
    };
    const unsigned store[] = {
        0x000007b7 | hi,                              /* lui a5, hi      */
        0x00078023 | (lo & 0xfe0) << 20 | (lo & 0x1f) << 7,
                                                      /* sb zero, lo(a5) */
    };

#else

    const unsigned char b[4] = { addr, addr >> 8, addr >> 16, addr >> 24 };

    #if defined(__i386__)

        const unsigned char load[] = {
            0x0f, 0xb6, 0x1d, b[0], b[1], b[2], b[3], /* movzx ebx, [addr] */
            0xb8, 0x01, 0x00, 0x00, 0x00,             /* mov eax, 1        */
            0xcd, 0x80,                               /* int 0x80          */
        };
        const unsigned char store[] = {
            0xc6, 0x05, b[0], b[1], b[2], b[3], 0x00, /* mov [addr], 0     */
        };

    #else

        const unsigned char load[] = {
            0x0f, 0xb6, 0x3c, 0x25,                   /* movzx edi, [addr] */
            b[0], b[1], b[2], b[3],
            0xb8, 0x3c, 0x00, 0x00, 0x00,             /* mov eax, 60       */
            0x0f, 0x05,                               /* syscall           */
        };
        const unsigned char store[] = {
            0xc6, 0x04, 0x25,                         /* mov [addr], 0     */
            b[0], b[1], b[2], b[3], 0x00,
        };

    #endif

#endif

    if (write) {
        memcpy(code, store, sizeof(store));
        memcpy(code + sizeof(store), small_elf_code, sizeof(small_elf_code));
    } else {
        memcpy(code, load, sizeof(load));
    }
}

/*
 * A read-only segment that is larger in memory than in the file: what is not in
 * the file is zero, while the file has other bytes there.
 *
 * On Linux, that is true only from the next page on, and those pages can be
 * written: in the last page of the file, the program sees what the file has.
 *
 * In the last case, the segment says that all of it is in the file, which ends
 * before: that's as for any mapping of a file.
 */
int cmd_elf_ro_zeros(int argc, char **argv)
{
    const unsigned code_off = offsetof(struct small_elf, code);
    const unsigned data_off = offsetof(struct small_elf, data);
    const int segv = 128 + SIGSEGV;
    const int bus = 128 + SIGBUS;
    const int ok = SMALL_ELF_EXIT_CODE;
    const struct {
        unsigned offset;                  /* of the segment, in the file */
        unsigned filesz;
        unsigned memsz;
        unsigned access;                  /* the byte of the segment to use */
        bool write;
        int res;
        int linux_res;
    } cases[] = {
        { data_off,   100,    200,     99, false, 'D',  'D'  },
        { data_off,   100,    200,    100, false, 0,    'D'  },
        { data_off,   100,    200,   4095, false, 0,    'D'  },
        { data_off,   100,    200,    100, true,  segv, segv },
        { code_off,  4096,  12288,   4096, false, 0,    0    },
        { code_off,  4096,  12288,  12287, false, 0,    0    },
        { code_off,  4096,  12288,   4096, true,  segv, ok   },
        { data_off, 12288,  12288,   4096, false, bus,  bus  },
    };

    int rc, failures = 0;

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {

        const int exp = running_on_tilck() ? cases[i].res : cases[i].linux_res;

        small_elf_reset();
        small_elf.data_ph.p_flags = PF_R;
        small_elf.data_ph.p_offset = cases[i].offset;
        small_elf.data_ph.p_filesz = cases[i].filesz;
        small_elf.data_ph.p_memsz = cases[i].memsz;
        small_elf_set_access(SMALL_ELF_DATA_VA + cases[i].access,
                             cases[i].write);

        rc = small_elf_run();
        printf("%5u bytes in the file, %5u in memory, %s of %5u: %3d, "
               "expected: %3d\n",
               cases[i].filesz, cases[i].memsz,
               cases[i].write ? "write" : "read ", cases[i].access, rc, exp);

        failures += rc != exp;
    }

    DEVSHELL_CMD_ASSERT(failures == 0);
    return 0;
}

/* The most strings that Tilck accepts, and what each of them takes there */
#define EX8_ARGS                       32
#define EX8_ENV                        96
#define EX8_STRING     "0123456789abcdef"       /* 32 bytes on the stack */
#define EX8_BUF_SIZE   (USER_ARGS_PAGE_COUNT * 4096)
#define EX8_NO_MEM                     99

static void
execve8_call_func(const char *name)
{
    const int rc = sysenter_call2(TILCK_CMD_SYSCALL,
                                  TILCK_CMD_CALL_FUNC_0,
                                  name);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

/*
 * Runs the program of these tests while an allocation of the kernel fails, a
 * later one in each round. Returns the exit code.
 */
static int
execve8_round(char **argv, char **env)
{
    int fds[2], rc, pid, wstatus;
    char c;

    rc = pipe(fds);
    DEVSHELL_CMD_ASSERT(rc == 0);
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        rc = read(fds[0], &c, 1);
        DEVSHELL_CMD_ASSERT(rc == 1);
        execve8_call_func("test_fail_one_page_later");
        execve(SMALL_ELF_PATH, argv, env);
        _exit(errno == ENOMEM ? EX8_NO_MEM : 1);
    }

    close(fds[0]);

    /* From here on, we write just to pages that we have written to already */
    rc = write(fds[1], "g", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus));
    close(fds[1]);
    return WEXITSTATUS(wstatus);
}

/*
 * execve() with the largest arguments that it accepts and no memory, at any
 * point: it fails, or the program runs. It cannot be that the old program is
 * gone and there is no memory for the arguments of the new one.
 */
int cmd_execve8(int argc, char **argv)
{
    static char long_string[EX8_BUF_SIZE];
    char *new_argv[EX8_ARGS + 1], *new_env[EX8_ENV + 1];
    size_t used = sizeof(new_argv) + sizeof(new_env);
    int rc, pid, failures = 0;
    long used_mem;

    /* The second one tells if the functions of the kernel can be called */
    if (!DEBUG_CHECKS || !get_kernel_used_mem(&used_mem)) {
        printf("The kernel's allocations cannot fail here: test skipped\n");
        return 0;
    }

    for (int i = 0; i < EX8_ARGS; i++)
        new_argv[i] = EX8_STRING;

    for (int i = 0; i < EX8_ENV; i++)
        new_env[i] = EX8_STRING;

    /* The last string takes all that is left in the buffer of the kernel */
    used += (EX8_ARGS + EX8_ENV - 1) * sizeof(EX8_STRING);
    memset(long_string, 'x', sizeof(long_string) - used - 1);
    new_env[EX8_ENV - 1] = long_string;
    new_argv[EX8_ARGS] = new_env[EX8_ENV] = NULL;

    small_elf_reset();
    small_elf_write();
    execve8_call_func("test_fail_from_next_page");

    while ((rc = execve8_round(new_argv, new_env)) == EX8_NO_MEM)
        failures++;

    /* The last failure is still there: this takes it */
    pid = fork();

    if (!pid)
        _exit(0);

    DEVSHELL_CMD_ASSERT(pid < 0 && errno == ENOMEM);
    printf("After %d failures, exit code: %d\n", failures, rc);
    DEVSHELL_CMD_ASSERT(rc == SMALL_ELF_EXIT_CODE);
    DEVSHELL_CMD_ASSERT(failures > 0);
    rc = unlink(SMALL_ELF_PATH);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}
