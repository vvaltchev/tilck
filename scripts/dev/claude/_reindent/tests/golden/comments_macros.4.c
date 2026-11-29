/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * A comment of a file.
 */

#define CHECK(x)                                                     \
    do {                                                             \
        if (!(x))                                                    \
            return -1;                                               \
    } while (0)

#define LONG_ONE(name, T)                                            \
                                                                     \
    static T name##_get(struct name *p)                              \
    {                                                                \
        return p->very_long_field_name_that_fills_the_line_so_far_x; \
    }

#define SHORT(x) \
    do_short(x)

void f(void)
{
    /*
     * Indented block comment: its lines move with its first.
     */
    int x = 1;   /* a trailing comment
                  * that goes on */

#if DEBUG_CHECKS
    x++;
    #ifdef MORE
        x++;
    #endif
#endif

    // a line comment
    x--;
}
