/* SPDX-License-Identifier: BSD-2-Clause */

extern "C" {
    #include <tilck/common/basic_defs.h>
}

class mem_regions_test :
    public TestWithParam<
        pair<
            vector<int>, /* input */
            vector<int>  /* expected */
        >
    >
{
public:
    int x;
};

static void gen(ostream &out)
{
    out << R"(
   return; /* inside a raw string: untouched */
fail:
)";

    auto f = [](int a) {
        return a + 1;
    };
}
