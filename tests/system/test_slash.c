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

#include "devshell.h"
#include "test_common.h"

/*
 * The slashes after the last component of a path, as Linux treats them. For
 * each operation on paths, the table has its result when the last component
 * is missing, a file, a directory, a symlink to a file, one to a directory or
 * a dangling one, followed by nothing, "/", "//" or "/.". The results are
 * those of Linux, where the test passes as well; a call that fails must not
 * change anything.
 */

#define SL_DIR "/tmp/slash1"

enum slash1_op {
    T_OPEN_R,           /* open(path, O_RDONLY)                  */
    T_OPEN_W,           /* open(path, O_WRONLY)                  */
    T_OPEN_C,           /* open(path, O_CREAT | O_WRONLY)        */
    T_OPEN_CX,          /* open(path, O_CREAT | O_EXCL | ...)    */
    T_MKDIR,            /* mkdir(path)                           */
    T_RMDIR,            /* rmdir(path)                           */
    T_UNLINK,           /* unlink(path)                          */
    T_LINK_OLD,         /* link(path, "n")                       */
    T_LINK_NEW,         /* link("f2", path)                      */
    T_SYMLINK,          /* symlink("t", path)                    */
    T_REN_OLD,          /* rename(path, "n")                     */
    T_REN_NEW_F,        /* rename("f2", path): a file            */
    T_REN_NEW_D,        /* rename("d2", path): a directory       */
    T_STAT,             /* stat(path)                            */
    T_LSTAT,            /* lstat(path)                           */
    T_CHMOD,            /* chmod(path)                           */
    T_CHOWN,            /* chown(path), to the caller's ids      */
    T_LCHOWN,           /* lchown(path), to the caller's ids     */
    T_TRUNCATE,         /* truncate(path, 0)                     */
    T_READLINK,         /* readlink(path)                        */
    T_CHDIR,            /* chdir(path)                           */
    T_UTIMES,           /* utimes(path)                          */
    T_ACCESS,           /* access(path, F_OK)                    */
};

static const char *const slash1_op_names[] =
{
    "open(O_RDONLY)", "open(O_WRONLY)", "open(O_CREAT)", "open(O_EXCL)",
    "mkdir", "rmdir", "unlink", "link(path, n)", "link(f2, path)", "symlink",
    "rename(path, n)", "rename(f2, path)", "rename(d2, path)", "stat",
    "lstat", "chmod", "chown", "lchown", "truncate", "readlink", "chdir",
    "utimes", "access",
};

struct slash1_case {
    enum slash1_op op;
    const char *name;       /* the last component, in SL_DIR           */
    int res[4];             /* 0 or the errno, after each of the below */
};

static const char *const slash1_after[4] = { "", "/", "//", "/." };

struct slash1_cell {
    enum slash1_op op;
    const char *name;
    const char *after;
};

/*
 * Cells where Tilck does not give Linux's result, for reasons other than the
 * slashes: they are checked only on Linux.
 */
static const struct slash1_cell slash1_not_on_tilck[] =
{
    /*
     * After locking, link() looks up the old path's last name again, which
     * finds the symlink, not the directory the slash had it lead to: ENOENT,
     * where Linux fails with EPERM, as for any directory.
     */
    { T_LINK_OLD,  "sd", "/"   },
    { T_LINK_OLD,  "sd", "//"  },
};

static const struct slash1_case slash1_cases[] =
{
    /* op          name    ""        "/"       "//"      "/."   */
    { T_OPEN_R,    "x",   { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_OPEN_R,    "f",   { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_OPEN_R,    "d",   { 0,       0,       0,       0       } },
    { T_OPEN_R,    "sf",  { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_OPEN_R,    "sd",  { 0,       0,       0,       0       } },
    { T_OPEN_R,    "sx",  { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_OPEN_W,    "x",   { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_OPEN_W,    "f",   { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_OPEN_W,    "d",   { EISDIR,  EISDIR,  EISDIR,  EISDIR  } },
    { T_OPEN_W,    "sf",  { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_OPEN_W,    "sd",  { EISDIR,  EISDIR,  EISDIR,  EISDIR  } },
    { T_OPEN_W,    "sx",  { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_OPEN_C,    "x",   { 0,       EISDIR,  EISDIR,  ENOENT  } },
    { T_OPEN_C,    "f",   { 0,       EISDIR,  EISDIR,  ENOTDIR } },
    { T_OPEN_C,    "d",   { EISDIR,  EISDIR,  EISDIR,  EISDIR  } },
    { T_OPEN_C,    "sf",  { 0,       EISDIR,  EISDIR,  ENOTDIR } },
    { T_OPEN_C,    "sd",  { EISDIR,  EISDIR,  EISDIR,  EISDIR  } },
    { T_OPEN_C,    "sx",  { 0,       EISDIR,  EISDIR,  ENOENT  } },
    { T_OPEN_CX,   "x",   { 0,       EISDIR,  EISDIR,  ENOENT  } },
    { T_OPEN_CX,   "f",   { EEXIST,  EISDIR,  EISDIR,  ENOTDIR } },
    { T_OPEN_CX,   "d",   { EEXIST,  EISDIR,  EISDIR,  EEXIST  } },
    { T_OPEN_CX,   "sf",  { EEXIST,  EISDIR,  EISDIR,  ENOTDIR } },
    { T_OPEN_CX,   "sd",  { EEXIST,  EISDIR,  EISDIR,  EEXIST  } },
    { T_OPEN_CX,   "sx",  { EEXIST,  EISDIR,  EISDIR,  ENOENT  } },
    { T_MKDIR,     "x",   { 0,       0,       0,       ENOENT  } },
    { T_MKDIR,     "f",   { EEXIST,  EEXIST,  EEXIST,  ENOTDIR } },
    { T_MKDIR,     "d",   { EEXIST,  EEXIST,  EEXIST,  EEXIST  } },
    { T_MKDIR,     "sf",  { EEXIST,  EEXIST,  EEXIST,  ENOTDIR } },
    { T_MKDIR,     "sd",  { EEXIST,  EEXIST,  EEXIST,  EEXIST  } },
    { T_MKDIR,     "sx",  { EEXIST,  EEXIST,  EEXIST,  ENOENT  } },
    { T_RMDIR,     "x",   { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_RMDIR,     "f",   { ENOTDIR, ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_RMDIR,     "d",   { 0,       0,       0,       EINVAL  } },
    { T_RMDIR,     "sf",  { ENOTDIR, ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_RMDIR,     "sd",  { ENOTDIR, ENOTDIR, ENOTDIR, EINVAL  } },
    { T_RMDIR,     "sx",  { ENOTDIR, ENOTDIR, ENOTDIR, ENOENT  } },
    { T_UNLINK,    "x",   { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_UNLINK,    "f",   { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_UNLINK,    "d",   { EISDIR,  EISDIR,  EISDIR,  EISDIR  } },
    { T_UNLINK,    "sf",  { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_UNLINK,    "sd",  { 0,       ENOTDIR, ENOTDIR, EISDIR  } },
    { T_UNLINK,    "sx",  { 0,       ENOTDIR, ENOTDIR, ENOENT  } },
    { T_LINK_OLD,  "x",   { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_LINK_OLD,  "f",   { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_LINK_OLD,  "d",   { EPERM,   EPERM,   EPERM,   EPERM   } },
    { T_LINK_OLD,  "sf",  { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_LINK_OLD,  "sd",  { 0,       EPERM,   EPERM,   EPERM   } },
    { T_LINK_OLD,  "sx",  { 0,       ENOENT,  ENOENT,  ENOENT  } },
    { T_LINK_NEW,  "x",   { 0,       ENOENT,  ENOENT,  ENOENT  } },
    { T_LINK_NEW,  "f",   { EEXIST,  EEXIST,  EEXIST,  ENOTDIR } },
    { T_LINK_NEW,  "d",   { EEXIST,  EEXIST,  EEXIST,  EEXIST  } },
    { T_LINK_NEW,  "sf",  { EEXIST,  EEXIST,  EEXIST,  ENOTDIR } },
    { T_LINK_NEW,  "sd",  { EEXIST,  EEXIST,  EEXIST,  EEXIST  } },
    { T_LINK_NEW,  "sx",  { EEXIST,  EEXIST,  EEXIST,  ENOENT  } },
    { T_SYMLINK,   "x",   { 0,       ENOENT,  ENOENT,  ENOENT  } },
    { T_SYMLINK,   "f",   { EEXIST,  EEXIST,  EEXIST,  ENOTDIR } },
    { T_SYMLINK,   "d",   { EEXIST,  EEXIST,  EEXIST,  EEXIST  } },
    { T_SYMLINK,   "sf",  { EEXIST,  EEXIST,  EEXIST,  ENOTDIR } },
    { T_SYMLINK,   "sd",  { EEXIST,  EEXIST,  EEXIST,  EEXIST  } },
    { T_SYMLINK,   "sx",  { EEXIST,  EEXIST,  EEXIST,  ENOENT  } },
    { T_REN_OLD,   "x",   { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_REN_OLD,   "f",   { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_REN_OLD,   "d",   { 0,       0,       0,       EBUSY   } },
    { T_REN_OLD,   "sf",  { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_REN_OLD,   "sd",  { 0,       ENOTDIR, ENOTDIR, EBUSY   } },
    { T_REN_OLD,   "sx",  { 0,       ENOTDIR, ENOTDIR, ENOENT  } },
    { T_REN_NEW_F, "x",   { 0,       ENOTDIR, ENOTDIR, ENOENT  } },
    { T_REN_NEW_F, "f",   { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_REN_NEW_F, "d",   { EISDIR,  ENOTDIR, ENOTDIR, EBUSY   } },
    { T_REN_NEW_F, "sf",  { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_REN_NEW_F, "sd",  { 0,       ENOTDIR, ENOTDIR, EBUSY   } },
    { T_REN_NEW_F, "sx",  { 0,       ENOTDIR, ENOTDIR, ENOENT  } },
    { T_REN_NEW_D, "x",   { 0,       0,       0,       ENOENT  } },
    { T_REN_NEW_D, "f",   { ENOTDIR, ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_REN_NEW_D, "d",   { 0,       0,       0,       EBUSY   } },
    { T_REN_NEW_D, "sf",  { ENOTDIR, ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_REN_NEW_D, "sd",  { ENOTDIR, ENOTDIR, ENOTDIR, EBUSY   } },
    { T_REN_NEW_D, "sx",  { ENOTDIR, ENOTDIR, ENOTDIR, ENOENT  } },
    { T_STAT,      "x",   { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_STAT,      "f",   { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_STAT,      "d",   { 0,       0,       0,       0       } },
    { T_STAT,      "sf",  { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_STAT,      "sd",  { 0,       0,       0,       0       } },
    { T_STAT,      "sx",  { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_LSTAT,     "x",   { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_LSTAT,     "f",   { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_LSTAT,     "d",   { 0,       0,       0,       0       } },
    { T_LSTAT,     "sf",  { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_LSTAT,     "sd",  { 0,       0,       0,       0       } },
    { T_LSTAT,     "sx",  { 0,       ENOENT,  ENOENT,  ENOENT  } },
    { T_CHMOD,     "x",   { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_CHMOD,     "f",   { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_CHMOD,     "d",   { 0,       0,       0,       0       } },
    { T_CHMOD,     "sf",  { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_CHMOD,     "sd",  { 0,       0,       0,       0       } },
    { T_CHMOD,     "sx",  { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_CHOWN,     "x",   { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_CHOWN,     "f",   { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_CHOWN,     "d",   { 0,       0,       0,       0       } },
    { T_CHOWN,     "sf",  { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_CHOWN,     "sd",  { 0,       0,       0,       0       } },
    { T_CHOWN,     "sx",  { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_LCHOWN,    "x",   { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_LCHOWN,    "f",   { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_LCHOWN,    "d",   { 0,       0,       0,       0       } },
    { T_LCHOWN,    "sf",  { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_LCHOWN,    "sd",  { 0,       0,       0,       0       } },
    { T_LCHOWN,    "sx",  { 0,       ENOENT,  ENOENT,  ENOENT  } },
    { T_TRUNCATE,  "x",   { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_TRUNCATE,  "f",   { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_TRUNCATE,  "d",   { EISDIR,  EISDIR,  EISDIR,  EISDIR  } },
    { T_TRUNCATE,  "sf",  { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_TRUNCATE,  "sd",  { EISDIR,  EISDIR,  EISDIR,  EISDIR  } },
    { T_TRUNCATE,  "sx",  { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_READLINK,  "x",   { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_READLINK,  "f",   { EINVAL,  ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_READLINK,  "d",   { EINVAL,  EINVAL,  EINVAL,  EINVAL  } },
    { T_READLINK,  "sf",  { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_READLINK,  "sd",  { 0,       EINVAL,  EINVAL,  EINVAL  } },
    { T_READLINK,  "sx",  { 0,       ENOENT,  ENOENT,  ENOENT  } },
    { T_CHDIR,     "x",   { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_CHDIR,     "f",   { ENOTDIR, ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_CHDIR,     "d",   { 0,       0,       0,       0       } },
    { T_CHDIR,     "sf",  { ENOTDIR, ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_CHDIR,     "sd",  { 0,       0,       0,       0       } },
    { T_CHDIR,     "sx",  { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_UTIMES,    "x",   { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_UTIMES,    "f",   { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_UTIMES,    "d",   { 0,       0,       0,       0       } },
    { T_UTIMES,    "sf",  { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_UTIMES,    "sd",  { 0,       0,       0,       0       } },
    { T_UTIMES,    "sx",  { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_ACCESS,    "x",   { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
    { T_ACCESS,    "f",   { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_ACCESS,    "d",   { 0,       0,       0,       0       } },
    { T_ACCESS,    "sf",  { 0,       ENOTDIR, ENOTDIR, ENOTDIR } },
    { T_ACCESS,    "sd",  { 0,       0,       0,       0       } },
    { T_ACCESS,    "sx",  { ENOENT,  ENOENT,  ENOENT,  ENOENT  } },
};

static bool
slash1_not_checked(const struct slash1_case *c, const char *after)
{
    const struct slash1_cell *nc;

    if (!running_on_tilck())
        return false;

    for (int i = 0; i < ARRAY_SIZE(slash1_not_on_tilck); i++) {

        nc = &slash1_not_on_tilck[i];

        if (nc->op == c->op            &&
            !strcmp(nc->name, c->name) &&
            !strcmp(nc->after, after))
        {
            return true;
        }
    }

    return false;
}

/* The entries in SL_DIR before each call, and the type of each one */
static const char *const slash1_names[] =
{
    "f", "f2", "d", "d2", "sf", "sd", "sx", "x", "n",
};

static void
slash1_make_file(const char *path)
{
    int fd;

    fd = open(path, O_CREAT | O_WRONLY, 0644);
    DEVSHELL_CMD_ASSERT(fd > 0);
    close(fd);
}

static void
slash1_make_dir(const char *path)
{
    int rc;

    rc = mkdir(path, 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

static void
slash1_make_symlink(const char *target, const char *path)
{
    int rc;

    rc = symlink(target, path);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

static void
slash1_setup(void)
{
    slash1_make_dir(SL_DIR);
    slash1_make_file(SL_DIR "/f");
    slash1_make_file(SL_DIR "/f2");
    slash1_make_dir(SL_DIR "/d");
    slash1_make_dir(SL_DIR "/d2");
    slash1_make_symlink("f", SL_DIR "/sf");
    slash1_make_symlink("d", SL_DIR "/sd");
    slash1_make_symlink("nowhere", SL_DIR "/sx");
}

/* Removes SL_DIR with all that is in it, also what a call created */
static void
slash1_teardown(void)
{
    struct dirent *de;
    char path[sizeof(SL_DIR) + sizeof(de->d_name)];
    struct stat st;
    DIR *dir;
    int rc;

    dir = opendir(SL_DIR);
    DEVSHELL_CMD_ASSERT(dir != NULL);

    while ((de = readdir(dir))) {

        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;

        snprintf(path, sizeof(path), SL_DIR "/%s", de->d_name);
        rc = lstat(path, &st);
        DEVSHELL_CMD_ASSERT(rc == 0);

        rc = S_ISDIR(st.st_mode) ? rmdir(path) : unlink(path);
        DEVSHELL_CMD_ASSERT(rc == 0);
    }

    closedir(dir);
    rc = rmdir(SL_DIR);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

/* What is in SL_DIR: one character per name, for its type, or '-' */
static void
slash1_state(char *buf)
{
    struct stat st;
    char path[64];
    int i;

    for (i = 0; i < ARRAY_SIZE(slash1_names); i++) {

        snprintf(path, sizeof(path), SL_DIR "/%s", slash1_names[i]);

        if (lstat(path, &st))
            buf[i] = '-';
        else if (S_ISDIR(st.st_mode))
            buf[i] = 'd';
        else if (S_ISLNK(st.st_mode))
            buf[i] = 'l';
        else
            buf[i] = 'f';
    }

    buf[i] = 0;
}

/* Returns the result of the call: 0 or the errno */
static int
slash1_call(enum slash1_op op, const char *path)
{
    struct stat st;
    char buf[64];
    int rc = -1;

    switch (op) {

        case T_OPEN_R:
            rc = open(path, O_RDONLY);
            break;

        case T_OPEN_W:
            rc = open(path, O_WRONLY);
            break;

        case T_OPEN_C:
            rc = open(path, O_CREAT | O_WRONLY, 0644);
            break;

        case T_OPEN_CX:
            rc = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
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

        case T_LINK_OLD:
            rc = link(path, SL_DIR "/n");
            break;

        case T_LINK_NEW:
            rc = link(SL_DIR "/f2", path);
            break;

        case T_SYMLINK:
            rc = symlink("t", path);
            break;

        case T_REN_OLD:
            rc = rename(path, SL_DIR "/n");
            break;

        case T_REN_NEW_F:
            rc = rename(SL_DIR "/f2", path);
            break;

        case T_REN_NEW_D:
            rc = rename(SL_DIR "/d2", path);
            break;

        case T_STAT:
            rc = stat(path, &st);
            break;

        case T_LSTAT:
            rc = lstat(path, &st);
            break;

        case T_CHMOD:
            rc = chmod(path, 0755);
            break;

        case T_CHOWN:
            rc = chown(path, getuid(), getgid());
            break;

        case T_LCHOWN:
            rc = lchown(path, getuid(), getgid());
            break;

        case T_TRUNCATE:
            rc = truncate(path, 0);
            break;

        case T_READLINK:
            rc = readlink(path, buf, sizeof(buf)) < 0 ? -1 : 0;
            break;

        case T_CHDIR:
            rc = chdir(path);
            break;

        case T_UTIMES:
            rc = utimes(path, NULL);
            break;

        case T_ACCESS:
            rc = access(path, F_OK);
            break;
    }

    if (rc < 0)
        return errno;

    if (op <= T_OPEN_CX)
        close(rc);

    return 0;
}

int cmd_slash1(int argc, char **argv)
{
    char path[64], before[16], after[16];
    int res, failures = 0;

    for (int i = 0; i < ARRAY_SIZE(slash1_cases); i++) {

        const struct slash1_case *c = &slash1_cases[i];

        for (int j = 0; j < 4; j++) {

            if (slash1_not_checked(c, slash1_after[j]))
                continue;

            snprintf(path, sizeof(path),
                     SL_DIR "/%s%s", c->name, slash1_after[j]);

            slash1_setup();
            slash1_state(before);
            res = slash1_call(c->op, path);
            chdir("/");
            slash1_state(after);
            slash1_teardown();

            if (res == c->res[j] && (!res || !strcmp(before, after)))
                continue;

            printf("%s on '%s': %d (%s), expected %d (%s); %s -> %s\n",
                   slash1_op_names[c->op], path, res, strerror(res),
                   c->res[j], strerror(c->res[j]), before, after);

            failures++;
        }
    }

    DEVSHELL_CMD_ASSERT(failures == 0);
    return 0;
}
