/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include "devshell.h"
#include "test_common.h"

/*
 * What access() and faccessat() answer to the owner of the files: on Tilck,
 * that is root, and the permission bits apply to it as on Linux to any other
 * user. The errors of the path are those of stat() (for the slashes at its end,
 * see also slash1, and for the directories on the way perm1); then, what counts
 * is the bits of the owner, for a directory as for a file, unless the file
 * system is read-only: nothing can be written there.
 */

#define AC_DIR "/tmp/access1"

struct access1_case {
    const char *path;
    int mode;
    int err;                /* 0 or the errno */
};

static const struct access1_case access1_cases[] =
{
    /* The path, resolved as stat() does */
    { AC_DIR "/missing",    F_OK,                ENOENT  },
    { AC_DIR "/missing",    R_OK | W_OK | X_OK,  ENOENT  },
    { AC_DIR "/missing/a",  F_OK,                ENOENT  },
    { AC_DIR "/f644/a",     F_OK,                ENOTDIR },
    { AC_DIR "/f644/",      F_OK,                ENOTDIR },
    { AC_DIR "/dangling",   F_OK,                ENOENT  },
    { AC_DIR "/loop",       F_OK,                ELOOP   },
    { "",                   F_OK,                ENOENT  },
    { NULL,                 F_OK,                EFAULT  },

    /* An invalid mode, checked before the path */
    { AC_DIR "/f644",       8,                   EINVAL  },
    { AC_DIR "/f644",       8 | R_OK,            EINVAL  },
    { AC_DIR "/f644",       -1,                  EINVAL  },
    { AC_DIR "/missing",    8,                   EINVAL  },
    { NULL,                 8,                   EINVAL  },

    /* A file */
    { AC_DIR "/f644",       F_OK,                0       },
    { AC_DIR "/f644",       R_OK | W_OK,         0       },
    { AC_DIR "/f644",       X_OK,                EACCES  },
    { AC_DIR "/f644",       R_OK | X_OK,         EACCES  },
    { AC_DIR "/link",       R_OK | W_OK,         0       },
    { AC_DIR "/link",       X_OK,                EACCES  },
    { AC_DIR "/f000",       F_OK,                0       },
    { AC_DIR "/f000",       R_OK,                EACCES  },
    { AC_DIR "/f000",       W_OK,                EACCES  },
    { AC_DIR "/f000",       X_OK,                EACCES  },
    { AC_DIR "/f444",       R_OK,                0       },
    { AC_DIR "/f444",       W_OK,                EACCES  },
    { AC_DIR "/f444",       R_OK | W_OK,         EACCES  },
    { AC_DIR "/f100",       X_OK,                0       },
    { AC_DIR "/f100",       R_OK | X_OK,         EACCES  },
    { AC_DIR "/f077",       R_OK,                EACCES  },
    { AC_DIR "/f077",       W_OK,                EACCES  },
    { AC_DIR "/f077",       X_OK,                EACCES  },
    { "/dev/null",          R_OK | W_OK,         0       },
    { "/dev/null",          X_OK,                EACCES  },

    /* A directory */
    { AC_DIR "/d755",       R_OK | W_OK | X_OK,  0       },
    { AC_DIR "/d000",       F_OK,                0       },
    { AC_DIR "/d000",       R_OK,                EACCES  },
    { AC_DIR "/d000",       W_OK,                EACCES  },
    { AC_DIR "/d000",       X_OK,                EACCES  },
    { AC_DIR "/d500",       R_OK | X_OK,         0       },
    { AC_DIR "/d500",       W_OK,                EACCES  },
    { "/",                  R_OK | X_OK,         0       },
    { "/dev",               R_OK | X_OK,         0       },
};

/* The FAT partition is read-only, and all its files are executable */
static const struct access1_case access1_tilck_cases[] =
{
    { "/initrd",            R_OK | X_OK,         0       },
    { "/initrd",            W_OK,                EROFS   },
    { "/initrd/etc",        W_OK | X_OK,         EROFS   },
    { "/initrd/etc/start",  R_OK | X_OK,         0       },
    { "/initrd/etc/start",  W_OK,                EROFS   },
    { "/initrd/etc/start",  R_OK | W_OK | X_OK,  EROFS   },
    { "/initrd/missing",    W_OK,                ENOENT  },
};

/* Returns the number of the wrong results */
static int
access1_check(const struct access1_case *c)
{
    const char *const name = c->path ? c->path : "(null)";
    int res, failures = 0;

    for (int i = 0; i < 2; i++) {

        const int rc =
            i ? faccessat(AT_FDCWD, c->path, c->mode, 0)
              : access(c->path, c->mode);

        res = rc ? errno : 0;

        if (res == c->err)
            continue;

        printf("%s(\"%.40s\", %d): %d (%s), expected %d (%s)\n",
               i ? "faccessat" : "access", name, c->mode,
               res, strerror(res), c->err, strerror(c->err));

        failures++;
    }

    return failures;
}

static void
access1_make_file(const char *path, mode_t mode)
{
    int fd, rc;

    fd = open(path, O_CREAT | O_WRONLY, 0644);
    DEVSHELL_CMD_ASSERT(fd > 0);
    close(fd);

    rc = chmod(path, mode);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

static void
access1_make_dir(const char *path, mode_t mode)
{
    int rc;

    rc = mkdir(path, 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = chmod(path, mode);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

static void
access1_make_symlink(const char *target, const char *path)
{
    int rc;

    rc = symlink(target, path);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

/*
 * access() and open() must agree: for each combination of the bits of the
 * owner, a file can be opened if and only if access() said so.
 */
static int
access1_check_open(void)
{
    static const struct {
        int access_mode;
        int open_mode;
    } cases[] = {
        { R_OK,         O_RDONLY },
        { W_OK,         O_WRONLY },
        { R_OK | W_OK,  O_RDWR   },
    };

    const char *const path = AC_DIR "/fopen";
    int fd, rc, failures = 0;

    access1_make_file(path, 0000);

    for (int m = 0; m < 8; m++) {

        rc = chmod(path, m << 6);
        DEVSHELL_CMD_ASSERT(rc == 0);

        for (int i = 0; i < ARRAY_SIZE(cases); i++) {

            rc = access(path, cases[i].access_mode);
            fd = open(path, cases[i].open_mode);

            if (fd >= 0)
                close(fd);

            if (!rc == (fd >= 0))
                continue;

            printf("mode %04o: access(%d): %d, open(%d): %s\n",
                   (unsigned)m << 6, cases[i].access_mode, rc,
                   cases[i].open_mode, fd >= 0 ? "success" : "failure");

            failures++;
        }
    }

    rc = unlink(path);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return failures;
}

int cmd_access1(int argc, char **argv)
{
    static const char *const files[] = {
        AC_DIR "/f644", AC_DIR "/f000", AC_DIR "/f444", AC_DIR "/f100",
        AC_DIR "/f077", AC_DIR "/link", AC_DIR "/dangling", AC_DIR "/loop",
    };

    static char long_path[8192];
    const struct access1_case too_long = { long_path, F_OK, ENAMETOOLONG };
    int dfd, rc, failures = 0;

    if (!running_on_tilck() && getuid() == 0) {
        fprintf(stderr, "[SKIP]: the results are not those that root gets\n");
        return 0;
    }

    access1_make_dir(AC_DIR, 0755);
    access1_make_file(AC_DIR "/f644", 0644);
    access1_make_file(AC_DIR "/f000", 0000);
    access1_make_file(AC_DIR "/f444", 0444);
    access1_make_file(AC_DIR "/f100", 0100);
    access1_make_file(AC_DIR "/f077", 0077);
    access1_make_dir(AC_DIR "/d755", 0755);
    access1_make_dir(AC_DIR "/d000", 0000);
    access1_make_dir(AC_DIR "/d500", 0500);
    access1_make_symlink("f644",    AC_DIR "/link");
    access1_make_symlink("nowhere", AC_DIR "/dangling");
    access1_make_symlink("loop",    AC_DIR "/loop");

    for (int i = 0; i < ARRAY_SIZE(access1_cases); i++)
        failures += access1_check(&access1_cases[i]);

    if (running_on_tilck()) {
        for (int i = 0; i < ARRAY_SIZE(access1_tilck_cases); i++)
            failures += access1_check(&access1_tilck_cases[i]);
    }

    memset(long_path, 'a', sizeof(long_path) - 1);
    failures += access1_check(&too_long);
    failures += access1_check_open();

    /* Relative to a directory: on Tilck, not supported, but not a success */
    dfd = open(AC_DIR, O_RDONLY);
    DEVSHELL_CMD_ASSERT(dfd > 0);
    rc = faccessat(dfd, "missing", F_OK, 0);
    DEVSHELL_CMD_ASSERT(rc < 0);
    close(dfd);

    for (int i = 0; i < ARRAY_SIZE(files); i++) {
        rc = unlink(files[i]);
        DEVSHELL_CMD_ASSERT(rc == 0);
    }

    rc = rmdir(AC_DIR "/d755");
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = rmdir(AC_DIR "/d000");
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = rmdir(AC_DIR "/d500");
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = rmdir(AC_DIR);
    DEVSHELL_CMD_ASSERT(rc == 0);

    DEVSHELL_CMD_ASSERT(failures == 0);
    return 0;
}
