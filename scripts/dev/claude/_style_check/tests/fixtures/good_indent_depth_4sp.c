/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>

#define CHECK(x)    do { if (!(x)) return -1; } while (0)

struct point {

    int x;
    int y;

    union {
        int raw;
        short half[2];
    };
};

typedef struct {
    int a;
} pair_t;

enum color {
    red,
    green,
};

static const int table[] = {
    1, 2,
    3, 4,
};

static const struct point corners[] =
{
    { .x = 0, .y = 0 },
    {
        .x = 1,
        .y = 1,
    },
};

static int aligned[] = { 1, 2,
                         3, 4 };

static void
lock_scope(int *v)
{
    *v = 0;
    {
        int t = *v + 1;
        *v = t;
    }
}

int bodies(int a, int b)
{
    struct point p;
    int rc = 0;

    CHECK(a >= 0);

    if (a)
        rc = 1;
    else if (b)
        rc = 2;
    else
        rc = 3;

    if (a > b) {
        rc++;
    } else if (a < b) {
        rc--;
    } else {
        rc = 0;
    }

    if (a + b > 10 &&
        a - b < 3)
    {
        rc *= 2;
    }

    for (int i = 0; i < a; i++)
        rc += i;

    while (rc > 100) {
        rc /= 2;
    }

    do {
        rc++;
    } while (rc < 5);

    switch (a) {

        case 1:
            rc = 10;
            break;

        case 2:
        case 3:
            rc = 20;
            break;

        case 4: {
            int t = b * 2;
            rc = t;
            break;
        }

        default:
            {
                int t = b * 3;
                rc = t;
            }
            break;
    }

    p = (struct point) {
        .x = rc,
        .y = 2,
    };

    if (rc < 0)
        goto out;

    rc = p.x * 2;

out:
    return rc;
}

int labels(int a)
{
    int rc = 0;

    for (int i = 0; i < a; i++) {

        rc += i;

    retry:
        rc--;

        if (rc > 10)
            goto retry;
    }

    if (a)
        goto done;

    rc++;

    done:
    return rc;
}
