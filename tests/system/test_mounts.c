/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/time.h>

#include "devshell.h"
#include "test_common.h"

/*
 * The errors of the operations that change an entry or its file, where the file
 * system does not allow them. All the results are those measured on Linux, in a
 * mount namespace with a tmpfs on "/", one on "/dev" and one on "/initrd",
 * read-only.
 */

enum mnt_op {
    T_MKDIR,            /* mkdir(path)                           */
    T_RMDIR,            /* rmdir(path)                           */
    T_UNLINK,           /* unlink(path)                          */
    T_SYMLINK,          /* symlink("t", path)                    */
    T_CHMOD,            /* chmod(path)                           */
    T_TRUNCATE,         /* truncate(path, 0)                     */
    T_UTIMES,           /* utimes(path)                          */
    T_READLINK,         /* readlink(path)                        */
    T_CHOWN,            /* chown(path, 0, 0)                     */
    T_CHOWN_1,          /* chown(path, 1, 1)                     */
    T_CHOWN_M1,         /* chown(path, -1, -1)                   */
    T_LCHOWN,           /* lchown(path, 0, 0)                    */
};

static const char *const mnt_op_names[] =
{
    "mkdir", "rmdir", "unlink", "symlink", "chmod", "truncate", "utimes",
    "readlink", "chown", "chown_1", "chown_m1", "lchown",
};

struct mnt_case {
    enum mnt_op op;
    const char *path;
    int res;            /* 0 or the errno */
};

#define RO_X   "/initrd/rofs1_x"       /* nothing      */
#define RO_F   "/initrd/bin/init"      /* a file       */
#define RO_D   "/initrd/etc"           /* a directory  */

static const struct mnt_case rofs1_cases[] =
{
    /* To make an entry: first, that there is none with that name */
    { T_MKDIR,     RO_X,             EROFS     },
    { T_MKDIR,     RO_X "/",         EROFS     },
    { T_MKDIR,     RO_X "/y",        ENOENT    },
    { T_MKDIR,     RO_F,             EEXIST    },
    { T_MKDIR,     RO_F "/",         EEXIST    },
    { T_MKDIR,     RO_F "/y",        ENOTDIR   },
    { T_MKDIR,     RO_D,             EEXIST    },
    { T_MKDIR,     RO_D "/.",        EEXIST    },
    { T_MKDIR,     RO_D "/..",       EEXIST    },
    { T_SYMLINK,   RO_X,             EROFS     },
    { T_SYMLINK,   RO_X "/",         ENOENT    },
    { T_SYMLINK,   RO_X "/y",        ENOENT    },
    { T_SYMLINK,   RO_F,             EEXIST    },
    { T_SYMLINK,   RO_F "/",         EEXIST    },
    { T_SYMLINK,   RO_F "/y",        ENOTDIR   },
    { T_SYMLINK,   RO_D,             EEXIST    },
    { T_SYMLINK,   RO_D "/.",        EEXIST    },

    /* To remove one: first, that the path ends with a name, of anything */
    { T_RMDIR,     RO_X,             EROFS     },
    { T_RMDIR,     RO_X "/",         EROFS     },
    { T_RMDIR,     RO_X "/y",        ENOENT    },
    { T_RMDIR,     RO_F,             EROFS     },
    { T_RMDIR,     RO_F "/",         EROFS     },
    { T_RMDIR,     RO_F "/y",        ENOTDIR   },
    { T_RMDIR,     RO_D,             EROFS     },
    { T_RMDIR,     RO_D "/",         EROFS     },
    { T_RMDIR,     RO_D "/.",        EINVAL    },
    { T_RMDIR,     RO_D "/..",       ENOTEMPTY },
    { T_UNLINK,    RO_X,             EROFS     },
    { T_UNLINK,    RO_X "/",         EROFS     },
    { T_UNLINK,    RO_X "/y",        ENOENT    },
    { T_UNLINK,    RO_F,             EROFS     },
    { T_UNLINK,    RO_F "/",         EROFS     },
    { T_UNLINK,    RO_F "/y",        ENOTDIR   },
    { T_UNLINK,    RO_D,             EROFS     },
    { T_UNLINK,    RO_D "/",         EROFS     },
    { T_UNLINK,    RO_D "/.",        EISDIR    },
    { T_UNLINK,    RO_D "/..",       EISDIR    },

    /* To change a file: first, that it exists */
    { T_CHMOD,     RO_X,             ENOENT    },
    { T_CHMOD,     RO_F,             EROFS     },
    { T_CHMOD,     RO_F "/",         ENOTDIR   },
    { T_CHMOD,     RO_D,             EROFS     },
    { T_CHMOD,     RO_D "/.",        EROFS     },
    { T_CHMOD,     "/initrd",        EROFS     },
    { T_TRUNCATE,  RO_X,             ENOENT    },
    { T_TRUNCATE,  RO_F,             EROFS     },
    { T_TRUNCATE,  RO_D,             EISDIR    },
    { T_TRUNCATE,  "/initrd",        EISDIR    },
    { T_CHOWN,     RO_X,             ENOENT    },
    { T_CHOWN,     RO_F,             EROFS     },
    { T_CHOWN,     RO_D,             EROFS     },
    { T_CHOWN,     "/initrd",        EROFS     },
    { T_CHOWN_1,   RO_F,             EROFS     },
    { T_CHOWN_M1,  RO_F,             EROFS     },
    { T_LCHOWN,    RO_F,             EROFS     },
    { T_UTIMES,    RO_X,             ENOENT    },
    { T_UTIMES,    RO_F,             EROFS     },
    { T_UTIMES,    RO_D,             EROFS     },
    { T_READLINK,  RO_X,             ENOENT    },
    { T_READLINK,  RO_F,             EINVAL    },
    { T_READLINK,  RO_D,             EINVAL    },
};

/* Returns the result of the call: 0 or the errno */
static int
mnt_call(enum mnt_op op, const char *path)
{
    char buf[64];
    int rc = -1;

    switch (op) {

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

        case T_CHMOD:
            rc = chmod(path, 0755);
            break;

        case T_TRUNCATE:
            rc = truncate(path, 0);
            break;

        case T_UTIMES:
            rc = utimes(path, NULL);
            break;

        case T_READLINK:
            rc = readlink(path, buf, sizeof(buf));
            break;

        case T_CHOWN:
            rc = chown(path, 0, 0);
            break;

        case T_CHOWN_1:
            rc = chown(path, 1, 1);
            break;

        case T_CHOWN_M1:
            rc = chown(path, -1, -1);
            break;

        case T_LCHOWN:
            rc = lchown(path, 0, 0);
            break;
    }

    return rc < 0 ? errno : 0;
}

/* Makes the call of each case: returns how many had another result */
static int
mnt_check_cases(const struct mnt_case *cases, int count)
{
    const struct mnt_case *c;
    int res, failures = 0;

    for (int i = 0; i < count; i++) {

        c = &cases[i];
        res = mnt_call(c->op, c->path);

        if (res == c->res)
            continue;

        printf("%s(\"%s\"): %d (%s), expected %d (%s)\n",
               mnt_op_names[c->op], c->path,
               res, strerror(res), c->res, strerror(c->res));

        failures++;
    }

    return failures;
}

/* What the file system does not allow because it is read-only */
int cmd_rofs1(int argc, char **argv)
{
    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    return mnt_check_cases(rofs1_cases, ARRAY_SIZE(rofs1_cases)) != 0;
}

#define DEV_X  "/dev/mntpt1_x"         /* nothing      */
#define DEV_F  "/dev/null"             /* a device     */

static const struct mnt_case mntpt1_cases[] =
{
    /* The mount point itself: a directory of its host, which is in use */
    { T_MKDIR,     "/dev",           EEXIST    },
    { T_MKDIR,     "/initrd",        EEXIST    },
    { T_SYMLINK,   "/dev",           EEXIST    },
    { T_SYMLINK,   "/initrd/",       EEXIST    },
    { T_RMDIR,     "/dev",           EBUSY     },
    { T_RMDIR,     "/dev//",         EBUSY     },
    { T_RMDIR,     "/initrd",        EBUSY     },
    { T_RMDIR,     "/dev/../dev",    EBUSY     },
    { T_UNLINK,    "/dev",           EISDIR    },
    { T_UNLINK,    "/dev/",          EISDIR    },
    { T_UNLINK,    "/initrd",        EISDIR    },
    { T_UNLINK,    "/initrd/",       EISDIR    },

    /* The "." and the ".." of the root of what is mounted there */
    { T_RMDIR,     "/dev/.",         EINVAL    },
    { T_RMDIR,     "/dev/..",        ENOTEMPTY },
    { T_RMDIR,     "/initrd/.",      EINVAL    },
    { T_RMDIR,     "/initrd/..",     ENOTEMPTY },
    { T_UNLINK,    "/dev/.",         EISDIR    },
    { T_UNLINK,    "/dev/..",        EISDIR    },
    { T_UNLINK,    "/initrd/.",      EISDIR    },
    { T_UNLINK,    "/initrd/..",     EISDIR    },

    /* In /dev, where on Tilck nothing can be made or removed */
    { T_MKDIR,     DEV_F,            EEXIST    },
    { T_SYMLINK,   DEV_F,            EEXIST    },
    { T_SYMLINK,   DEV_X "/",        ENOENT    },
    { T_RMDIR,     DEV_X,            ENOENT    },
    { T_RMDIR,     DEV_X "/",        ENOENT    },
    { T_RMDIR,     DEV_F,            ENOTDIR   },
    { T_RMDIR,     DEV_F "/",        ENOTDIR   },
    { T_UNLINK,    DEV_X,            ENOENT    },
    { T_UNLINK,    DEV_X "/",        ENOENT    },
    { T_UNLINK,    DEV_F "/",        ENOTDIR   },
    { T_CHMOD,     DEV_X,            ENOENT    },
    { T_TRUNCATE,  "/dev",           EISDIR    },
    { T_TRUNCATE,  DEV_F,            EINVAL    },
    { T_CHOWN,     "/dev",           0         },
    { T_CHOWN,     DEV_F,            0         },
    { T_CHOWN_M1,  DEV_F,            0         },
};

/* On a mount point, and in /dev, whose files are only the kernel's to make */
int cmd_mntpt1(int argc, char **argv)
{
    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    return mnt_check_cases(mntpt1_cases, ARRAY_SIZE(mntpt1_cases)) != 0;
}

/* chmod() to `perms`, and then what stat() says. Returns 1 if it's wrong */
static int attr_chmod(const char *path, mode_t perms)
{
    struct stat st;
    int rc, res;

    res = chmod(path, perms) < 0 ? errno : 0;
    rc = stat(path, &st);
    DEVSHELL_CMD_ASSERT(rc == 0);

    if (!res && (st.st_mode & 0777) == perms)
        return 0;

    printf("chmod(\"%s\", %#o): %d (%s), mode after: %#o\n",
           path, perms, res, strerror(res), st.st_mode);
    return 1;
}

/* utimes() to `mtime`, and then what stat() says. Returns 1 if it's wrong */
static int attr_utimes(const char *path, time_t mtime)
{
    const struct timeval tv[2] = { { .tv_sec = mtime }, { .tv_sec = mtime } };
    struct stat st;
    int rc, res;

    res = utimes(path, tv) < 0 ? errno : 0;
    rc = stat(path, &st);
    DEVSHELL_CMD_ASSERT(rc == 0);

    if (!res && st.st_mtime == mtime)
        return 0;

    printf("utimes(\"%s\", %lld): %d (%s), mtime after: %lld\n",
           path, (long long)mtime, res, strerror(res), (long long)st.st_mtime);
    return 1;
}

/* An open() of `path`: returns 1 if its result is not `exp`, an errno */
static int attr_open(const char *path, int fl, int exp)
{
    const int fd = open(path, fl);
    const int res = fd < 0 ? errno : 0;

    if (fd >= 0)
        close(fd);

    if (res == exp)
        return 0;

    printf("open(\"%s\", %d): %d (%s), expected %d (%s)\n",
           path, fl, res, strerror(res), exp, strerror(exp));
    return 1;
}

/*
 * chmod() and utimes() of `dir` and of `file`, which is there, by their owner.
 * The mode counts: on Tilck, for root too. An open() of `file` just for writing
 * gives `exp_w` when the mode allows it. Everything is as before at the end.
 */
static int attr_check(const char *dir, const char *file, int exp_w)
{
    const char *const paths[] = { dir, file };
    int rc, fd, wrong = 0;
    struct stat st[2];

    for (int i = 0; i < 2; i++) {
        rc = stat(paths[i], &st[i]);
        DEVSHELL_CMD_ASSERT(rc == 0);
        wrong += attr_chmod(paths[i], 0500);
        wrong += attr_utimes(paths[i], 1000);
    }

    /* A file that can only be read */
    wrong += attr_chmod(file, 0444);
    wrong += attr_open(file, O_RDONLY, 0);
    wrong += attr_open(file, O_WRONLY, EACCES);
    wrong += attr_open(file, O_RDWR, EACCES);
    wrong += access(file, W_OK) != -1;

    /* A file that can only be written */
    wrong += attr_chmod(file, 0222);
    wrong += attr_open(file, O_RDONLY, EACCES);
    wrong += attr_open(file, O_WRONLY, exp_w);
    wrong += attr_open(file, O_RDWR, EACCES);
    wrong += access(file, R_OK) != -1;

    /* A directory that cannot be searched, and one that cannot be read */
    fd = open(dir, O_RDONLY | O_DIRECTORY);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    wrong += attr_chmod(dir, 0400);
    wrong += access(file, F_OK) != -1;
    wrong += attr_chmod(dir, 0100);
    wrong += attr_open(dir, O_RDONLY | O_DIRECTORY, EACCES);
    wrong += fchmod(fd, st[0].st_mode) != 0;
    close(fd);

    for (int i = 0; i < 2; i++) {
        wrong += attr_chmod(paths[i], st[i].st_mode & 0777);
        wrong += attr_utimes(paths[i], st[i].st_mtime);
    }

    return wrong != 0;
}

int cmd_devattr1(int argc, char **argv)
{
    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    return attr_check("/dev", DEV_F, 0);
}

/* The property can only be read: with any mode, it cannot be written */
int cmd_sysattr1(int argc, char **argv)
{
    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    return attr_check("/syst/kernel", "/syst/kernel/timer_hz", EACCES);
}
