/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>

#include "devshell.h"
#include "test_common.h"

/*
 * The permission bits of a directory. On Tilck, they apply to root too: root
 * gets what the owner of the directory gets on Linux, where these tests pass
 * as any user but root, whom Linux lets through.
 */

#define PM_DIR   "/tmp/perm"
#define PM_D     PM_DIR "/D"       /* the directory whose mode changes */
#define PM_OUT   PM_DIR "/out"     /* a name in a directory of mode 0755 */
#define PM_IN    PM_DIR "/in"      /* a file there */
#define PM_IN_D  PM_DIR "/in_d"    /* a directory there */
#define PM_IN_DF PM_IN_D "/f"      /* a file in that directory */

static bool
perm_skip(void)
{
    if (running_on_tilck() || getuid() != 0)
        return false;

    fprintf(stderr, "[SKIP]: the results are not those that root gets\n");
    return true;
}

enum perm1_op {
    T_STAT,             /* stat(path)                            */
    T_LSTAT,            /* lstat(path)                           */
    T_FSTAT,            /* fstat() of path, opened before        */
    T_READLINK,         /* readlink(path)                        */
    T_OPEN_R,           /* open(path, O_RDONLY)                  */
    T_OPEN_W,           /* open(path, O_WRONLY)                  */
    T_OPEN_C,           /* open(path, O_CREAT | O_WRONLY)        */
    T_ACCESS,           /* access(path, F_OK)                    */
    T_CHDIR,            /* chdir(path)                           */
    T_LIST,             /* opendir(path) and readdir()           */
    T_EXECVE,           /* execve(path), in a child              */
    T_CHMOD,            /* chmod(path)                           */
    T_TRUNCATE,         /* truncate(path, 0)                     */
    T_UTIMES,           /* utimes(path)                          */
    T_MKDIR,            /* mkdir(path)                           */
    T_RMDIR,            /* rmdir(path)                           */
    T_UNLINK,           /* unlink(path)                          */
    T_SYMLINK,          /* symlink("t", path)                    */
    T_LINK_OLD,         /* link(path, PM_OUT)                    */
    T_LINK_NEW,         /* link(PM_IN, path)                     */
    T_REN_OLD,          /* rename(path, PM_OUT)                  */
    T_REN_NEW,          /* rename(PM_IN, path)                   */
    T_REN_MOVE,         /* rename(path, PM_IN_D "/new")          */
    T_REN_NEW_D,        /* rename(PM_IN_D, path)                 */
    T_REN_ON_F,         /* rename(path, PM_IN_DF)                */
    T_REN_ON_D,         /* rename(path, PM_IN_D)                 */
    T_REN_UP,           /* rename(path, PM_D)                    */
};

static const char *const perm1_op_names[] =
{
    "stat", "lstat", "fstat", "readlink", "open(O_RDONLY)", "open(O_WRONLY)",
    "open(O_CREAT)", "access(F_OK)", "chdir", "readdir", "execve", "chmod",
    "truncate", "utimes", "mkdir", "rmdir", "unlink", "symlink",
    "link(path, out)", "link(in, path)", "rename(path, out)",
    "rename(in, path)", "rename(path, in_d/new)", "rename(in_d, path)",
    "rename(path, in_d/f)", "rename(path, in_d)", "rename(path, D)",
};

static const mode_t perm1_modes[] =
{
    0700, 0600, 0500, 0400, 0300, 0200, 0100, 0000,
};

struct perm1_case {
    enum perm1_op op;
    const char *path;
    mode_t need;        /* the bits that D must have: if not, EACCES   */
    int res;            /* 0 or the errno, when D has them             */
};

/*
 * In D: "f" is an executable script, "s" a symlink to it, "d" a directory with
 * a file "x", "e" an empty one. "tof" and "tod", next to D, are symlinks to
 * "D/f" and to "D/d".
 */
static const struct perm1_case perm1_cases[] =
{
    /* D itself: no name is looked up in it */
    { T_STAT,      PM_D,             0000,  0       },
    { T_STAT,      PM_D "/",         0000,  0       },
    { T_FSTAT,     PM_D,             0000,  0       },
    { T_ACCESS,    PM_D,             0000,  0       },
    { T_CHMOD,     PM_D,             0000,  0       },
    { T_OPEN_R,    PM_D,             0400,  0       },
    { T_LIST,      PM_D,             0400,  0       },
    { T_CHDIR,     PM_D,             0100,  0       },

    /* A name in D: it takes the search permission, and only that */
    { T_STAT,      PM_D "/.",        0100,  0       },
    { T_STAT,      PM_D "/..",       0100,  0       },
    { T_STAT,      PM_D "/f",        0100,  0       },
    { T_STAT,      PM_D "/s",        0100,  0       },
    { T_STAT,      PM_D "/d",        0100,  0       },
    { T_STAT,      PM_D "/missing",  0100,  ENOENT  },
    { T_STAT,      PM_DIR "/tof",    0100,  0       },
    { T_LSTAT,     PM_D "/f",        0100,  0       },
    { T_LSTAT,     PM_D "/s",        0100,  0       },
    { T_LSTAT,     PM_DIR "/tof",    0000,  0       },
    { T_READLINK,  PM_D "/s",        0100,  0       },
    { T_OPEN_R,    PM_D "/f",        0100,  0       },
    { T_OPEN_R,    PM_D "/d",        0100,  0       },
    { T_OPEN_R,    PM_D "/missing",  0100,  ENOENT  },
    { T_OPEN_W,    PM_D "/f",        0100,  0       },
    { T_OPEN_W,    PM_D "/d",        0100,  EISDIR  },
    { T_OPEN_C,    PM_D "/f",        0100,  0       },
    { T_ACCESS,    PM_D "/f",        0100,  0       },
    { T_ACCESS,    PM_D "/missing",  0100,  ENOENT  },
    { T_CHDIR,     PM_D "/d",        0100,  0       },
    { T_LIST,      PM_D "/d",        0100,  0       },
    { T_EXECVE,    PM_D "/f",        0100,  0       },
    { T_CHMOD,     PM_D "/f",        0100,  0       },
    { T_TRUNCATE,  PM_D "/f",        0100,  0       },
    { T_UTIMES,    PM_D "/f",        0100,  0       },
    { T_MKDIR,     PM_D "/d",        0100,  EEXIST  },
    { T_UNLINK,    PM_D "/missing",  0100,  ENOENT  },
    { T_SYMLINK,   PM_D "/f",        0100,  EEXIST  },
    { T_LINK_OLD,  PM_D "/f",        0100,  0       },
    { T_LINK_NEW,  PM_D "/f",        0100,  EEXIST  },
    { T_REN_OLD,   PM_D "/missing",  0100,  ENOENT  },

    /* A handle needs no name anymore */
    { T_FSTAT,     PM_D "/f",        0000,  0       },

    /* The same when D is on the way to another directory */
    { T_STAT,      PM_D "/d/x",      0100,  0       },
    { T_STAT,      PM_DIR "/tod/x",  0100,  0       },
    { T_OPEN_R,    PM_D "/d/x",      0100,  0       },
    { T_OPEN_C,    PM_D "/d/new",    0100,  0       },
    { T_ACCESS,    PM_D "/d/x",      0100,  0       },
    { T_MKDIR,     PM_D "/d/new",    0100,  0       },
    { T_UNLINK,    PM_D "/d/x",      0100,  0       },
    { T_REN_OLD,   PM_D "/d/x",      0100,  0       },

    /* To add or remove a name in D, also the write permission */
    { T_OPEN_C,    PM_D "/new",      0300,  0       },
    { T_MKDIR,     PM_D "/new",      0300,  0       },
    { T_RMDIR,     PM_D "/e",        0300,  0       },
    { T_UNLINK,    PM_D "/f",        0300,  0       },
    { T_SYMLINK,   PM_D "/new",      0300,  0       },
    { T_LINK_NEW,  PM_D "/new",      0300,  0       },
    { T_REN_OLD,   PM_D "/f",        0300,  0       },
    { T_REN_OLD,   PM_D "/e",        0300,  0       },
    { T_REN_NEW,   PM_D "/new",      0300,  0       },
    { T_REN_NEW,   PM_D "/f",        0300,  0       },

    /* The name of D is not in D, but its parent is, as ".." */
    { T_REN_OLD,   PM_D,             0000,  0       },
    { T_REN_MOVE,  PM_D,             0200,  0       },

    /* Of the types of the entries, only after the permissions of D */
    { T_UNLINK,    PM_D "/e",        0300,  EISDIR  },
    { T_RMDIR,     PM_D "/f",        0300,  ENOTDIR },
    { T_RMDIR,     PM_D "/f/",       0300,  ENOTDIR },
    { T_RMDIR,     PM_D "/s",        0300,  ENOTDIR },
    { T_RMDIR,     PM_D "/d",        0300,  ENOTEMPTY },
    { T_REN_NEW,   PM_D "/e",        0300,  EISDIR  },
    { T_REN_NEW_D, PM_D "/f",        0300,  ENOTDIR },
    { T_REN_NEW_D, PM_D "/f/",       0300,  ENOTDIR },
    { T_REN_NEW_D, PM_D "/d",        0300,  ENOTEMPTY },
    { T_REN_ON_F,  PM_D "/e",        0300,  ENOTDIR },
    { T_REN_ON_D,  PM_D "/f",        0300,  EISDIR  },
    { T_REN_ON_D,  PM_D "/e",        0300,  ENOTEMPTY },

    /* ... but before those of D itself, when it is what moves */
    { T_REN_ON_F,  PM_D,             0000,  ENOTDIR },
    { T_REN_ON_D,  PM_D,             0000,  ENOTEMPTY },

    /* What the path alone tells comes before the write permission */
    { T_UNLINK,    PM_D "/e/",       0100,  EISDIR  },
    { T_UNLINK,    PM_D "/f/",       0100,  ENOTDIR },
    { T_UNLINK,    PM_D "/.",        0100,  EISDIR  },
    { T_UNLINK,    PM_D "/..",       0100,  EISDIR  },
    { T_RMDIR,     PM_D "/missing",  0100,  ENOENT  },
    { T_RMDIR,     PM_D "/.",        0100,  EINVAL  },
    { T_RMDIR,     PM_D "/./",       0100,  EINVAL  },
    { T_RMDIR,     PM_D "/..",       0100,  ENOTEMPTY },
    { T_RMDIR,     PM_D "/e/.",      0100,  EINVAL  },
    { T_RMDIR,     PM_D "/e/./",     0100,  EINVAL  },
    { T_RMDIR,     PM_D "/e/..",     0100,  ENOTEMPTY },
    { T_REN_OLD,   PM_D "/f/",       0100,  ENOTDIR },
    { T_REN_NEW,   PM_D "/new/",     0100,  ENOTDIR },
    { T_REN_NEW,   PM_D "/e/",       0100,  ENOTDIR },
    { T_REN_UP,    PM_D "/missing",  0100,  ENOENT  },
    { T_REN_UP,    PM_D "/f",        0100,  ENOTEMPTY },
    { T_REN_UP,    PM_D "/f/",       0100,  ENOTEMPTY },
    { T_REN_UP,    PM_D "/e",        0100,  ENOTEMPTY },
    { T_REN_UP,    PM_D "/d/x",      0100,  ENOTEMPTY },
};

static void
perm_make_file(const char *path)
{
    static const char script[] = "#!/bin/sh\nexit 0\n";
    int fd, rc;

    fd = open(path, O_CREAT | O_WRONLY, 0755);
    DEVSHELL_CMD_ASSERT(fd > 0);

    rc = write(fd, script, sizeof(script) - 1);
    DEVSHELL_CMD_ASSERT(rc == sizeof(script) - 1);
    close(fd);
}

static void
perm_make_dir(const char *path)
{
    int rc;

    rc = mkdir(path, 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

static void
perm_make_symlink(const char *target, const char *path)
{
    int rc;

    rc = symlink(target, path);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

static void
perm_chmod(const char *path, mode_t mode)
{
    int rc;

    rc = chmod(path, mode);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

static void
perm1_setup(void)
{
    perm_make_dir(PM_DIR);
    perm_make_dir(PM_D);
    perm_make_dir(PM_D "/d");
    perm_make_dir(PM_D "/e");
    perm_make_dir(PM_IN_D);
    perm_make_file(PM_IN);
    perm_make_file(PM_IN_DF);
    perm_make_file(PM_D "/f");
    perm_make_file(PM_D "/d/x");
    perm_make_symlink("f",   PM_D "/s");
    perm_make_symlink("D/f", PM_DIR "/tof");
    perm_make_symlink("D/d", PM_DIR "/tod");
}

/* Removes all that perm1_setup() made, and what a call might have added */
static void
perm1_teardown(void)
{
    static const char *const paths[] = {
        PM_D "/d/x", PM_D "/d/new", PM_D "/d", PM_D "/e", PM_D "/f",
        PM_D "/s", PM_D "/new", PM_D, PM_OUT, PM_DIR "/tof", PM_DIR "/tod",
        PM_IN, PM_IN_DF, PM_IN_D,
    };

    int rc;

    /* Bring D back, if it was renamed: if not, these calls do nothing */
    rename(PM_OUT, PM_D);
    chmod(PM_IN_D "/new", 0755);
    rename(PM_IN_D "/new", PM_D);
    perm_chmod(PM_D, 0755);

    for (int i = 0; i < ARRAY_SIZE(paths); i++) {
        if (unlink(paths[i]) < 0)
            rmdir(paths[i]);
    }

    rc = rmdir(PM_DIR);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

static int
perm_list(const char *path)
{
    DIR *dir;
    int saved_errno;

    if (!(dir = opendir(path)))
        return -1;

    errno = 0;

    while (readdir(dir)) { }

    saved_errno = errno;
    closedir(dir);
    errno = saved_errno;
    return errno ? -1 : 0;
}

/* Returns -1 with the errno of execve(), or 0 if the program was executed */
static int
perm_execve(const char *path)
{
    char *const argv[] = { (char *)path, NULL };
    int pid, rc, wstatus;

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        execve(path, argv, shell_env);
        _exit(errno);
    }

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus));

    errno = WEXITSTATUS(wstatus);
    return errno ? -1 : 0;
}

/* Returns the result of the call: 0 or the errno */
static int
perm1_call(enum perm1_op op, const char *path, int fd)
{
    struct stat st;
    char buf[64];
    int rc = -1;

    switch (op) {

        case T_STAT:
            rc = stat(path, &st);
            break;

        case T_LSTAT:
            rc = lstat(path, &st);
            break;

        case T_FSTAT:
            rc = fstat(fd, &st);
            break;

        case T_READLINK:
            rc = readlink(path, buf, sizeof(buf));
            break;

        case T_OPEN_R:
            rc = open(path, O_RDONLY);
            break;

        case T_OPEN_W:
            rc = open(path, O_WRONLY);
            break;

        case T_OPEN_C:
            rc = open(path, O_CREAT | O_WRONLY, 0644);
            break;

        case T_ACCESS:
            rc = access(path, F_OK);
            break;

        case T_CHDIR:
            rc = chdir(path);
            break;

        case T_LIST:
            rc = perm_list(path);
            break;

        case T_EXECVE:
            rc = perm_execve(path);
            break;

        case T_CHMOD:
            rc = chmod(path, 0700);
            break;

        case T_TRUNCATE:
            rc = truncate(path, 0);
            break;

        case T_UTIMES:
            rc = utimes(path, NULL);
            break;

        case T_MKDIR:
            rc = mkdir(path, 0755);
            break;

        case T_RMDIR:
            rc = rmdir(path);
            break;

        case T_UNLINK:
            rc = unlink(path);
            break;

        case T_SYMLINK:
            rc = symlink("t", path);
            break;

        case T_LINK_OLD:
            rc = link(path, PM_OUT);
            break;

        case T_LINK_NEW:
            rc = link(PM_IN, path);
            break;

        case T_REN_OLD:
            rc = rename(path, PM_OUT);
            break;

        case T_REN_NEW:
            rc = rename(PM_IN, path);
            break;

        case T_REN_MOVE:
            rc = rename(path, PM_IN_D "/new");
            break;

        case T_REN_NEW_D:
            rc = rename(PM_IN_D, path);
            break;

        case T_REN_ON_F:
            rc = rename(path, PM_IN_DF);
            break;

        case T_REN_ON_D:
            rc = rename(path, PM_IN_D);
            break;

        case T_REN_UP:
            rc = rename(path, PM_D);
            break;
    }

    if (rc < 0)
        return errno;

    if (op == T_OPEN_R || op == T_OPEN_W || op == T_OPEN_C)
        close(rc);

    return 0;
}

/* Returns 1 if the result is wrong */
static int
perm1_check(const struct perm1_case *c, mode_t mode)
{
    const int exp_res = (mode & c->need) == c->need ? c->res : EACCES;
    int res, fd = -1;

    perm1_setup();

    if (c->op == T_FSTAT) {
        fd = open(c->path, O_RDONLY);
        DEVSHELL_CMD_ASSERT(fd > 0);
    }

    perm_chmod(PM_D, mode);
    res = perm1_call(c->op, c->path, fd);
    chdir("/");

    if (fd > 0)
        close(fd);

    perm1_teardown();

    if (res == exp_res)
        return 0;

    printf("D: %04o, %s on '%s': %d (%s), expected %d (%s)\n",
           (unsigned)mode, perm1_op_names[c->op], c->path,
           res, strerror(res), exp_res, strerror(exp_res));

    return 1;
}

int cmd_perm1(int argc, char **argv)
{
    int failures = 0;

    if (perm_skip())
        return 0;

    for (int i = 0; i < ARRAY_SIZE(perm1_cases); i++) {
        for (int j = 0; j < ARRAY_SIZE(perm1_modes); j++)
            failures += perm1_check(&perm1_cases[i], perm1_modes[j]);
    }

    DEVSHELL_CMD_ASSERT(failures == 0);
    return 0;
}

#define PM2_A    "/tmp/perm2_a"
#define PM2_B    "/tmp/perm2_b"

/* Checks that stat() and fstat() of `path` give `stat_res` and 0 */
static int
perm2_check(const char *what, const char *path, int fd, int stat_res)
{
    struct stat st;
    int res, fstat_res;

    res = stat(path, &st) < 0 ? errno : 0;
    fstat_res = fstat(fd, &st) < 0 ? errno : 0;

    printf("%s: stat(\"%s\"): %d, expected: %d, fstat(): %d, expected: 0\n",
           what, path, res, stat_res, fstat_res);

    return res != stat_res || fstat_res != 0;
}

/*
 * A file created in a directory and then moved to another, or linked there:
 * what counts is the directory that the path goes through, not the one that
 * the file was created in, which might not even exist anymore.
 */
int cmd_perm2(int argc, char **argv)
{
    static const char f_a[] = PM2_A "/f";
    static const char f_b[] = PM2_B "/f";
    char path[64];
    int fd, rc, failures = 0;

    if (perm_skip())
        return 0;

    perm_make_dir(PM2_A);
    perm_make_dir(PM2_B);

    /* i == 0: rename(), i == 1: link() */
    for (int i = 0; i < 2; i++) {

        perm_make_file(f_a);
        fd = open(f_a, O_RDONLY);
        DEVSHELL_CMD_ASSERT(fd > 0);

        rc = i ? link(f_a, f_b) : rename(f_a, f_b);
        DEVSHELL_CMD_ASSERT(rc == 0);

        perm_chmod(PM2_A, 0000);
        failures += perm2_check("a: 0000", f_b, fd, 0);

        if (i)
            failures += perm2_check("a: 0000", f_a, fd, EACCES);

        perm_chmod(PM2_A, 0755);
        perm_chmod(PM2_B, 0000);
        failures += perm2_check("b: 0000", f_b, fd, EACCES);

        if (i)
            failures += perm2_check("b: 0000", f_a, fd, 0);

        perm_chmod(PM2_B, 0755);

        if (!i) {
            close(fd);
            rc = unlink(f_b);
            DEVSHELL_CMD_ASSERT(rc == 0);
        }
    }

    /* The directory where the file was created goes, but the file stays */
    rc = unlink(f_a);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = rmdir(PM2_A);
    DEVSHELL_CMD_ASSERT(rc == 0);
    failures += perm2_check("a: removed", f_b, fd, 0);

    /* The memory of its inode, on Tilck, is taken by that of another one */
    for (int i = 0; i < 4; i++) {

        snprintf(path, sizeof(path), "/tmp/perm2_c%d", i);
        rc = mkdir(path, 0000);
        DEVSHELL_CMD_ASSERT(rc == 0);
        failures += perm2_check("a: removed, new dir: 0000", f_b, fd, 0);
    }

    for (int i = 0; i < 4; i++) {

        snprintf(path, sizeof(path), "/tmp/perm2_c%d", i);
        rc = rmdir(path);
        DEVSHELL_CMD_ASSERT(rc == 0);
    }

    close(fd);
    rc = unlink(f_b);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = rmdir(PM2_B);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(failures == 0);
    return 0;
}

/*
 * From inside "D/d", with D of mode 0000: what does not look a name up in D
 * goes on working, also when the kernel has to go through D on its own, as
 * rename() does to tell whether a directory is moved inside itself.
 */
int cmd_perm3(int argc, char **argv)
{
    struct stat st;
    int rc;

    if (perm_skip())
        return 0;

    perm1_setup();
    perm_make_dir(PM_D "/d/a");
    perm_make_dir(PM_D "/d/b");

    rc = chdir(PM_D "/d");
    DEVSHELL_CMD_ASSERT(rc == 0);
    perm_chmod(PM_D, 0000);

    rc = stat("x", &st);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = stat("..", &st);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = stat("../f", &st);
    DEVSHELL_CMD_ASSERT(rc < 0 && errno == EACCES);
    rc = stat("../..", &st);
    DEVSHELL_CMD_ASSERT(rc < 0 && errno == EACCES);

    rc = perm_execve("x");
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = perm_execve("../f");
    DEVSHELL_CMD_ASSERT(rc < 0 && errno == EACCES);

    rc = rename("a", "a/a");
    DEVSHELL_CMD_ASSERT(rc < 0 && errno == EINVAL);
    rc = rename("a", "b/a");
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = rename("x", "b/x");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = unlink("b/x");
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = rmdir("b/a");
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = rmdir("b");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = chdir("/");
    DEVSHELL_CMD_ASSERT(rc == 0);
    perm1_teardown();
    return 0;
}

#define PM4_F    "/tmp/perm4"

/* Returns 1 if open() of PM4_F, with that mode, does not give `exp_res` */
static int
perm4_check(mode_t mode, int flags, int exp_res)
{
    int fd, res;

    fd = open(PM4_F, flags, 0644);
    res = fd < 0 ? errno : 0;

    if (fd >= 0)
        close(fd);

    if (res == exp_res)
        return 0;

    printf("mode: %04o, open(%#x): %d (%s), expected %d (%s)\n",
           (unsigned)mode, flags,
           res, strerror(res), exp_res, strerror(exp_res));

    return 1;
}

/*
 * open() of a file that exists: with O_CREAT alone, its permission bits count
 * as without it. With O_EXCL too, open() wants a new file, and whatever the
 * bits of this one are, the error is that it exists.
 */
int cmd_perm4(int argc, char **argv)
{
    static const struct {
        int flags;
        mode_t need;
    } cases[] = {
        { O_RDONLY, 0400 },
        { O_WRONLY, 0200 },
        { O_RDWR,   0600 },
    };

    int rc, failures = 0;

    if (perm_skip())
        return 0;

    perm_make_file(PM4_F);

    for (int i = 0; i < ARRAY_SIZE(perm1_modes); i++) {

        const mode_t mode = perm1_modes[i];
        perm_chmod(PM4_F, mode);

        for (int j = 0; j < ARRAY_SIZE(cases); j++) {

            const int fl = cases[j].flags;
            const mode_t need = cases[j].need;
            const int exp_res = (mode & need) == need ? 0 : EACCES;

            failures += perm4_check(mode, fl, exp_res);
            failures += perm4_check(mode, fl | O_CREAT, exp_res);
            failures += perm4_check(mode, fl | O_CREAT | O_EXCL, EEXIST);
        }
    }

    rc = unlink(PM4_F);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return failures != 0;
}

#define CHOWN1_F     "/tmp/chown1"
#define CHOWN1_L     "/tmp/chown1_link"

static const char *const chown1_calls[] =
{
    "chown", "lchown", "fchown", "fchownat", "fchownat(SYMLINK_NOFOLLOW)",
};

static int
chown1_call(int call, int fd, uid_t uid, gid_t gid)
{
    const int nofollow = AT_SYMLINK_NOFOLLOW;

    switch (call) {

        case 0:
            return chown(CHOWN1_F, uid, gid);

        case 1:
            return lchown(CHOWN1_L, uid, gid);

        case 2:
            return fchown(fd, uid, gid);

        case 3:
            return fchownat(AT_FDCWD, CHOWN1_F, uid, gid, 0);

        default:
            return fchownat(AT_FDCWD, CHOWN1_L, uid, gid, nofollow);
    }
}

/* Is `res`, an errno or 0, the result for these ids? See cmd_chown1() */
static bool
chown1_is_expected(int res, bool good_ids)
{
    if (good_ids)
        return res == 0;

    /* EINVAL: the user namespace has no such id, as in the sandbox */
    return res == EPERM || (res == EINVAL && !running_on_tilck());
}

/*
 * The ids that the owner of a file can give to it: its own, and -1, which means
 * to leave the one that is there, in any combination. With another id, for the
 * user or for the group, it's an EPERM.
 */
int cmd_chown1(int argc, char **argv)
{
    const uid_t uids[] = { getuid(), -1, getuid() + 1 };
    const gid_t gids[] = { getgid(), -1, getgid() + 1 };
    int fd, rc, res, failures = 0;
    struct stat st;

    if (perm_skip())
        return 0;

    perm_make_file(CHOWN1_F);
    perm_make_symlink(CHOWN1_F, CHOWN1_L);
    fd = open(CHOWN1_F, O_RDONLY);
    DEVSHELL_CMD_ASSERT(fd > 0);

    for (int i = 0; i < ARRAY_SIZE(chown1_calls) * 9; i++) {

        const int call = i / 9;
        const int u = i / 3 % 3;
        const int g = i % 3;

        rc = chown1_call(call, fd, uids[u], gids[g]);
        res = rc < 0 ? errno : 0;

        if (chown1_is_expected(res, u < 2 && g < 2))
            continue;

        printf("%s, ids: %d, %d: %d (%s)\n", chown1_calls[call],
               (int)uids[u], (int)gids[g], res, strerror(res));

        failures++;
    }

    rc = fstat(fd, &st);
    DEVSHELL_CMD_ASSERT(rc == 0);
    failures += st.st_uid != uids[0] || st.st_gid != gids[0];

    close(fd);
    unlink(CHOWN1_L);
    unlink(CHOWN1_F);
    return failures != 0;
}
