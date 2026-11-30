/* SPDX-License-Identifier: BSD-2-Clause */

/* A trailing comma in braces separates elements: it does not continue
 * an expression, so neither the next element nor the `};` moves. */

enum color {
    red,
    green,
};

#ifdef FOO
static int foo_enabled;
#endif

static const struct point corners[] = {
    { .x = 0, .y = 0 },
    {
        .x = 1,
        .y = 1,
    },
    {
        .x = 2,
        .inner = {
            .a = 1,
            .b = 2,
        },
    },
};

static int aligned[] = { 1, 2,
                         3, 4 };

static const char *const names[] =
{
    "a",
    "b",
};

void f(void)
{
    struct point p;

    p = (struct point) {
        .x = 1,
        .y = 2,
    };

    int a = 1,
        b = 2;
}
