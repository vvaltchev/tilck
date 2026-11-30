/* SPDX-License-Identifier: BSD-2-Clause */

#include <iostream>

using std::ostream;

/*
 * A statement opening a raw string that spans lines may start at column
 * 0, lined up with the text pasted into the string; at its depth too.
 */
void gen(ostream &out, int n)
{
    out << R"(
void
generated(void)
{
)";

    for (int i = 0; i < n; i++)
        out << "    step();\n";

out << R"(
}
)";

out << n;   /* line 26: not a raw string, at column 0 */
}
