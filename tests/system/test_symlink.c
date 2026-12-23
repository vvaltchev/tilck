/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include "devshell.h"
#include "test_common.h"

struct symlink_case {
    const char *target;     /* the target of the symlink          */
    const char *path;       /* the path to open: it, or beyond it */
    int res;                /* 0 or the errno                     */
};

/*
 * Symlinks to another file system, devfs: with the whole path resolved, or
 * with an error met there, or after it.
 */
static const struct symlink_case symlink1_cases[] =
{
    { "/dev/null",       "/tmp/sl1",        0       },
    { "../dev/null",     "/tmp/sl1",        0       },
    { "/dev",            "/tmp/sl1/null",   0       },
    { "/dev/sl1_none",   "/tmp/sl1",        ENOENT  },
    { "/dev/sl1_none",   "/tmp/sl1/x",      ENOENT  },
    { "/dev/sl1_none/x", "/tmp/sl1",        ENOENT  },
    { "/dev/sl1_none/x", "/tmp/sl1/x",      ENOENT  },
    { "/dev/null/x",     "/tmp/sl1",        ENOTDIR },
    { "/dev/null/x",     "/tmp/sl1/x",      ENOTDIR },
    { "/dev",            "/tmp/sl1/none/x", ENOENT  },
};

/*
 * A path can cross into another file system through a symlink: only the file
 * system it ends in, or in which it fails, must be locked and then unlocked.
 * After each case, other calls need the locks of both file systems.
 */
int cmd_symlink1(int argc, char **argv)
{
    struct stat st;
    int fd, rc, res;

    for (int i = 0; i < ARRAY_SIZE(symlink1_cases); i++) {

        const struct symlink_case *c = &symlink1_cases[i];

        printf("open(\"%s\") with sl1 -> \"%s\"\n", c->path, c->target);
        rc = symlink(c->target, "/tmp/sl1");
        DEVSHELL_CMD_ASSERT(rc == 0);

        rc = stat(c->path, &st);
        res = rc < 0 ? errno : 0;
        DEVSHELL_CMD_ASSERT(res == c->res);

        fd = open(c->path, O_WRONLY);
        res = fd < 0 ? errno : 0;
        DEVSHELL_CMD_ASSERT(res == c->res);

        if (fd >= 0) {
            rc = write(fd, "x", 1);
            DEVSHELL_CMD_ASSERT(rc == 1);
            close(fd);
        }

        fd = open("/dev/null", O_WRONLY);
        DEVSHELL_CMD_ASSERT(fd > 0);
        close(fd);

        rc = unlink("/tmp/sl1");
        DEVSHELL_CMD_ASSERT(rc == 0);
    }

    return 0;
}
