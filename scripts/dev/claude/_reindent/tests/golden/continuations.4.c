/* SPDX-License-Identifier: BSD-2-Clause */

int
calls(int a,
      int b)
{
    int rc;

    rc = some_function(a,
                       b,
                       a + b);

    rc = asm_save_regs_and_schedule(
        __builtin_extract_return_addr(__builtin_return_address(0))
    );

    rc +=
        sizeof(long)               /* the first */
        + ADJUST;                  /* the second */

    rc = a
        ? -ENOENT /* not here */
        : 0;      /* here */

    rc = a + b +
         c * d;

    biconv_test(
        -59011459200ull,     /* the first */
         253402300799ull     /* the second */
    );

    if (rc < chunk) {                              /* a comment */
        *written_ptr = (size_t)(d - dest) + i + 1; /* aligned with it */
        return 0;
    }

    do_print(a,                /* print a */
             b);               /* and b */
                               /* and nothing else */

    return a < b &&
           b < c;
}

bool table(int r)
{
    return
        r == first                                     ||
            (r == second && check(r))                  ||
            (r == third);
}

void pointing(void)
{
    for (i = 0; poll() != 2; i++);
                             /* points at the `;` above */
}
