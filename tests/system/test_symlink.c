/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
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

#define SL2_DIR "/tmp/symlink2"

/*
 * What open(O_CREAT) does through SL2_DIR/s, a symlink to each target: SL2_DIR
 * has a file, "f", a directory, "d", and more symlinks: "sd" to "d", "sx" to
 * "new", which does not exist, and "sx2" to "sx".
 */
static const struct {

    const char *target;
    int res;                /* 0 or the errno                */
    const char *created;    /* the new file, in SL2_DIR      */

} symlink2_cases[] = {

    { "new",             0,       "new"   },
    { SL2_DIR "/new",    0,       "new"   },
    { "../symlink2/new", 0,       "new"   },
    { "d/new",           0,       "d/new" },
    { "sd/new",          0,       "d/new" },
    { "sx",              0,       "new"   },
    { "sx2",             0,       "new"   },
    { "f",               0,       NULL    },
    { "d",               EISDIR,  NULL    },
    { "sd",              EISDIR,  NULL    },
    { "s",               ELOOP,   NULL    },
    { "nodir/new",       ENOENT,  NULL    },
    { "f/new",           ENOTDIR, NULL    },
    { "/dev/null/new",   ENOTDIR, NULL    },
    { "new/.",           ENOENT,  NULL    },
    { "new/",            EISDIR,  NULL    },
    { "f/",              EISDIR,  NULL    },
    { "sx/",             EISDIR,  NULL    },
};

static int
symlink2_count_entries(const char *path)
{
    struct dirent *de;
    DIR *dir;
    int n = 0;

    dir = opendir(path);
    DEVSHELL_CMD_ASSERT(dir != NULL);

    while ((de = readdir(dir)))
        n++;

    closedir(dir);
    return n;
}

/* The entries in SL2_DIR: a name that is there twice counts twice */
static int
symlink2_count(void)
{
    return symlink2_count_entries(SL2_DIR) +
           symlink2_count_entries(SL2_DIR "/d");
}

/* Opens SL2_DIR/s: returns 0 or the errno */
static int
symlink2_open(int flags)
{
    int fd;

    if ((fd = open(SL2_DIR "/s", flags, 0644)) < 0)
        return errno;

    close(fd);
    return 0;
}

static void
symlink2_check(const char *target, int exp_res, const char *created)
{
    const int count = symlink2_count();
    char path[64];
    struct stat st;
    int rc;

    printf("s -> \"%s\"\n", target);
    rc = symlink(target, SL2_DIR "/s");
    DEVSHELL_CMD_ASSERT(rc == 0);

    /* With these flags, a symlink is not followed: its target is the same */
    rc = symlink2_open(O_CREAT | O_EXCL | O_WRONLY);
    DEVSHELL_CMD_ASSERT(rc == EEXIST);

    rc = symlink2_open(O_CREAT | O_EXCL | O_NOFOLLOW | O_WRONLY);
    DEVSHELL_CMD_ASSERT(rc == EEXIST);

    rc = symlink2_open(O_CREAT | O_NOFOLLOW | O_WRONLY);
    DEVSHELL_CMD_ASSERT(rc == ELOOP);

    rc = symlink2_open(O_NOFOLLOW | O_RDONLY);
    DEVSHELL_CMD_ASSERT(rc == ELOOP);
    DEVSHELL_CMD_ASSERT(symlink2_count() == count + 1);

    rc = symlink2_open(O_CREAT | O_WRONLY);
    DEVSHELL_CMD_ASSERT(rc == exp_res);
    DEVSHELL_CMD_ASSERT(symlink2_count() == count + 1 + !!created);

    rc = lstat(SL2_DIR "/s", &st);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(S_ISLNK(st.st_mode));

    if (created) {

        snprintf(path, sizeof(path), SL2_DIR "/%s", created);
        rc = lstat(path, &st);
        DEVSHELL_CMD_ASSERT(rc == 0);
        DEVSHELL_CMD_ASSERT(S_ISREG(st.st_mode));

        rc = unlink(path);
        DEVSHELL_CMD_ASSERT(rc == 0);
    }

    rc = unlink(SL2_DIR "/s");
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(symlink2_count() == count);
}

/*
 * open(O_CREAT) through a dangling symlink creates the file the symlink leads
 * to, not one with the name of the symlink; with O_EXCL and with O_NOFOLLOW,
 * it fails. The results are those of Linux, where the test passes as well.
 */
int cmd_symlink2(int argc, char **argv)
{
    int fd, rc;

    rc = mkdir(SL2_DIR, 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = mkdir(SL2_DIR "/d", 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    fd = open(SL2_DIR "/f", O_CREAT | O_WRONLY, 0644);
    DEVSHELL_CMD_ASSERT(fd > 0);
    close(fd);

    rc = symlink("d", SL2_DIR "/sd");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = symlink("new", SL2_DIR "/sx");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = symlink("sx", SL2_DIR "/sx2");
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int i = 0; i < ARRAY_SIZE(symlink2_cases); i++) {

        symlink2_check(symlink2_cases[i].target,
                       symlink2_cases[i].res,
                       symlink2_cases[i].created);
    }

    /* A read-only file system: as measured on Linux, with a tmpfs */
    if (running_on_tilck())
        symlink2_check("/initrd/new", EROFS, NULL);

    /* O_NOFOLLOW is only about the last component, with no slash after it */
    fd = open(SL2_DIR "/sd/", O_RDONLY | O_NOFOLLOW);
    DEVSHELL_CMD_ASSERT(fd > 0);
    close(fd);

    fd = open(SL2_DIR "/sd/../f", O_RDONLY | O_NOFOLLOW);
    DEVSHELL_CMD_ASSERT(fd > 0);
    close(fd);

    rc = unlink(SL2_DIR "/sx2");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = unlink(SL2_DIR "/sx");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = unlink(SL2_DIR "/sd");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = unlink(SL2_DIR "/f");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = rmdir(SL2_DIR "/d");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = rmdir(SL2_DIR);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}
