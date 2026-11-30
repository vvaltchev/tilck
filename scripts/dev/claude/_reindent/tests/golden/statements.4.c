/* SPDX-License-Identifier: BSD-2-Clause */

static void
lock_scope(int *v)
{
    *v = 0;
    disable_preemption();
    {
        int t = *v + 1;
        *v = t;
    }
    enable_preemption();
}

int bodies(int a, int b)
{
    int rc = 0;

    if (a)
        rc = 1;
    else if (b)
        rc = 2;
    else
        rc = 3;

    if (a > b) {
        rc++;
    } else {
        rc = 0;
    }

    if (a + b > 10 &&
        a - b < 3)
    {
        rc *= 2;
    }

    for (int i = 0; i < a; i++)
        if (i > b)
            rc += i;

    do {
        rc++;
    } while (rc < 5);

    switch (a) {

        case 1:
            rc = 10;
            break;

        case 4: {
            int t = b * 2;
            rc = t;
            break;
        }

        default:
            {
                rc = b;
            }
            break;
    }

    if (rc < 0)
        goto out;

    rc = rc * 2;

out:
    return rc;
}
