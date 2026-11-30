/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>

struct point {
    int x;
     int y;                     /* member one column too far */
};

enum color {
    red,
   green,                       /* enumerator one column short */
};

static const int table[] = {
    1, 2,
     3, 4,                      /* element one column too far */
 };                             /* closing brace of the list */

int bodies(int a, int b)
{
    int rc = 0;

     if (a)                     /* statement one column too far */
        rc = 1;

    if (b)
       rc = 2;                  /* brace-less body one short */

    if (a > b) {
        rc++;
     }                          /* closing brace one too far */

    switch (a) {
       case 1:                  /* case one column short */
            rc = 10;
            break;
        default:
           rc = 0;              /* statement under a case */
            break;
    }

    for (int i = 0; i < a; i++) {
        rc += i;
            rc--;               /* a level too deep */
    }

   return rc;                   /* function statement */
}
