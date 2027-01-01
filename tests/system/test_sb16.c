/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * Tests of /dev/sb16, the sound card. The VMs of the test runners don't have
 * it: so, these tests are run only by hand, with two more options for QEMU:
 *
 *    -audiodev none,id=snd0 -device sb16,audiodev=snd0
 */

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <stdlib.h>
#include <signal.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/wait.h>

#include <tilck/common/tilck_sound.h>
#include "devshell.h"

/*
 * The driver has two slots: one plays, while the other one is filled. With the
 * parameters of sb16_start(), a slot plays for 186 ms.
 */
static char slot[32 * KB];

/* Opens the card, for this process only, ready to play */
static int sb16_start(void)
{
    struct tilck_sound_params params = {
        .sample_rate = 44100,
        .bits = 16,
        .channels = 2,
        .sign = 1,
    };
    int rc;
    const int fd = open("/dev/sb16", O_WRONLY);

    DEVSHELL_CMD_ASSERT(fd >= 0);

    rc = ioctl(fd, TILCK_IOCTL_SOUND_ACQUIRE, NULL);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = ioctl(fd, TILCK_IOCTL_SOUND_SETUP, &params);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return fd;
}

static void sb16_on_sigusr1(int signum)
{
    /* Nothing: it just has to end a wait */
}

static int sb16_send_sigusr1_soon(void)
{
    const int parent = getpid();
    const int child = fork();

    DEVSHELL_CMD_ASSERT(child >= 0);

    if (!child) {
        usleep(50 * 1000);
        _exit(kill(parent, SIGUSR1) != 0);
    }

    return child;
}

/* A wait on the card has failed with EINTR. Wait for something else, now */
static void sb16_check_next_wait(int child)
{
    struct timespec start, end;
    struct pollfd pfd = { .events = POLLIN };
    int rc, wstatus, ms, fds[2];

    DEVSHELL_CMD_ASSERT(errno == EINTR);
    rc = waitpid(child, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == child && wstatus == 0);

    rc = pipe(fds);
    DEVSHELL_CMD_ASSERT(rc == 0);
    pfd.fd = fds[0];

    clock_gettime(CLOCK_MONOTONIC, &start);
    rc = poll(&pfd, 1, 200);
    clock_gettime(CLOCK_MONOTONIC, &end);

    ms = (end.tv_sec - start.tv_sec) * 1000 +
         (end.tv_nsec - start.tv_nsec) / (1000 * 1000);

    printf("poll() for 200 ms: %d, after %d ms\n", rc, ms);
    DEVSHELL_CMD_ASSERT(rc == 0 && ms >= 190);
    close(fds[0]);
    close(fds[1]);
}

/*
 * When a signal ends a wait on the card, the driver has to forget who waited:
 * the next interrupt must not end a wait that has nothing to do with the card.
 */
int cmd_sb16_eintr(int argc, char **argv)
{
    struct sigaction sa = { .sa_handler = &sb16_on_sigusr1 };
    const int fd = sb16_start();
    int rc, child;

    sigaction(SIGUSR1, &sa, NULL);      /* no SA_RESTART */

    rc = write(fd, slot, sizeof(slot));
    DEVSHELL_CMD_ASSERT(rc == sizeof(slot));
    rc = write(fd, slot, sizeof(slot));
    DEVSHELL_CMD_ASSERT(rc == sizeof(slot));

    child = sb16_send_sigusr1_soon();
    rc = write(fd, slot, sizeof(slot)); /* both the slots are busy */
    DEVSHELL_CMD_ASSERT(rc == -1);
    sb16_check_next_wait(child);        /* the first slot ends in the middle */

    child = sb16_send_sigusr1_soon();
    rc = ioctl(fd, TILCK_IOCTL_SOUND_WAIT_COMPLETION, NULL);
    DEVSHELL_CMD_ASSERT(rc == -1);
    sb16_check_next_wait(child);        /* and here, the second one */

    close(fd);
    return 0;
}
