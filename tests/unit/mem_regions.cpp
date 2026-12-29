/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>

#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cassert>
#include <iostream>
#include <vector>
#include <unordered_map>
#include <random>

#include <gtest/gtest.h>
#include "fake_funcs_utils.h"
#include "kernel_init_funcs.h"

using namespace std;
using namespace testing;

extern "C" {
    #include <tilck/common/boot.h>
    #include <tilck/kernel/paging.h>
    #include <tilck/kernel/system_mmap.h>
    #include <tilck/kernel/system_mmap_int.h>
    #include <tilck/kernel/test/mem_regions.h>
}

struct test_mem_reg {

    const u64 start;
    const u64 end;
    const u32 type;

    test_mem_reg(u64 start_reg, u64 end_reg, u32 type_reg)
        : start(start_reg)
        , end(end_reg)
        , type(type_reg)
    { }

    test_mem_reg(const mem_region &r)
        : start(r.addr)
        , end(r.addr + r.len)
        , type(r.type)
    { }

    operator mem_region() const {
        return mem_region{start, end - start, type, 0 /* extra */};
    }

    bool operator==(const test_mem_reg &rhs) const {
        return start == rhs.start && end == rhs.end && type == rhs.type;
    }
};

std::ostream& operator<<(std::ostream& os, const test_mem_reg& reg) {

    return os << "reg("
              << hex << "0x"
              << reg.start
              << ", " << "0x"
              << reg.end
              << ", "
              << reg.type
              << ")";
}

static void reset_mem_regions()
{
    memset(mem_regions, 0, sizeof(mem_regions));
    mem_regions_count = 0;
}

class mem_regions_test :
    public TestWithParam<
        pair<
            vector<test_mem_reg>, /* input regions */
            vector<test_mem_reg>  /* expected regions */
        >
    >
{

public:

    void SetUp() override {
        memcpy(saved_mem_regions, mem_regions, sizeof(mem_regions));
        saved_mem_regions_count = mem_regions_count;
    }

    void TearDown() override {
        memcpy(mem_regions, saved_mem_regions, sizeof(mem_regions));
        mem_regions_count = saved_mem_regions_count;
    }

private:
    struct mem_region saved_mem_regions[MAX_MEM_REGIONS];
    int saved_mem_regions_count;
};

TEST_P(mem_regions_test, check)
{
    const auto &p = GetParam();
    const auto &input = p.first;
    const auto &expected = p.second;

    reset_mem_regions();
    ASSERT_EQ(mem_regions_count, 0);

    for (const auto &e: input) {
        append_mem_region(e);
    }

    fix_mem_regions();
    ASSERT_EQ(mem_regions_count, (int)expected.size());

    for (int i = 0; i < mem_regions_count; i++) {
        ASSERT_EQ(test_mem_reg(mem_regions[i]), expected[i]);
    }
}

/*
 * Which regions the kernel can write through the linear mapping: the memory,
 * the ones where ACPI and the UEFI firmware have their data, and its own image.
 * Any other one, as the ramdisk, is read-only there.
 */
TEST(linear_map_mem_region_test, writable_regions)
{
    static const struct {
        u32 type;
        u32 extra;
        bool rw;
    } cases[] = {
        { MULTIBOOT_MEMORY_AVAILABLE,        0,                     true  },
        { MULTIBOOT_MEMORY_RESERVED,         0,                     false },
        { MULTIBOOT_MEMORY_RESERVED,         MEM_REG_EXTRA_RAMDISK, false },
        { MULTIBOOT_MEMORY_RESERVED,         MEM_REG_EXTRA_KERNEL,  true  },
        { MULTIBOOT_MEMORY_ACPI_RECLAIMABLE, 0,                     true  },
        { MULTIBOOT_MEMORY_NVS,              0,                     true  },
        { MULTIBOOT_MEMORY_BADRAM,           0,                     false },
        { TILCK_BOOT_EFI_RUNTIME_RO,         0,                     false },
        { TILCK_BOOT_EFI_RUNTIME_RW,         0,                     true  },
    };

    for (const auto &c : cases) {

        struct mem_region r = { 16 * MB, 2 * PAGE_SIZE, c.type, c.extra };
        ulong va, va_end;

        ASSERT_TRUE(linear_map_mem_region(&r, &va, &va_end));
        ASSERT_EQ(va_end - va, 2 * PAGE_SIZE);

        for (ulong p = va; p < va_end; p += PAGE_SIZE) {
            EXPECT_EQ(is_rw_mapped(get_kernel_pdir(), TO_PTR(p)), c.rw)
                << "type: " << c.type << ", extra: " << c.extra;
        }

        unmap_pages(get_kernel_pdir(), TO_PTR(va), 2, false);
    }
}

static inline pair<vector<test_mem_reg>, vector<test_mem_reg>>
make_regions_list_pair(const vector<test_mem_reg> &a,
                       const vector<test_mem_reg> &b)
{
    return make_pair(a, b);
}

INSTANTIATE_TEST_SUITE_P(

    do_nothing,
    mem_regions_test,

    Values(

        /* empty set */
        make_regions_list_pair( {}, {} ),

        /* just one region */
        make_regions_list_pair(
            {
                test_mem_reg{0x0000, 0x1000, 1}
            },
            {
                test_mem_reg{0x0000, 0x1000, 1}
            }
        ),

        /* two adjacent regions of a different type */
        make_regions_list_pair(
            {
                test_mem_reg{0x0000, 0x1000, 1},
                test_mem_reg{0x1000, 0x2000, 2},
            },
            {
                test_mem_reg{0x0000, 0x1000, 1},
                test_mem_reg{0x1000, 0x2000, 2},
            }
        ),

        /* just two separated regions */
        make_regions_list_pair(
            {
                test_mem_reg{0x0000, 0x1000, 1},
                test_mem_reg{0x2000, 0x3000, 2},
            },
            {
                test_mem_reg{0x0000, 0x1000, 1},
                test_mem_reg{0x2000, 0x3000, 2},
            }
        ),

        /* the ACPI regions are not the ones that UEFI needs at runtime */
        make_regions_list_pair(
            {
                test_mem_reg{0x0000, 0x1000, MULTIBOOT_MEMORY_NVS},
                test_mem_reg{0x1000, 0x2000, TILCK_BOOT_EFI_RUNTIME_RW},
                test_mem_reg{0x2000, 0x3000, TILCK_BOOT_EFI_RUNTIME_RO},
                test_mem_reg{0x3000, 0x4000, MULTIBOOT_MEMORY_ACPI_RECLAIMABLE},
            },
            {
                test_mem_reg{0x0000, 0x1000, MULTIBOOT_MEMORY_NVS},
                test_mem_reg{0x1000, 0x2000, TILCK_BOOT_EFI_RUNTIME_RW},
                test_mem_reg{0x2000, 0x3000, TILCK_BOOT_EFI_RUNTIME_RO},
                test_mem_reg{0x3000, 0x4000, MULTIBOOT_MEMORY_ACPI_RECLAIMABLE},
            }
        )
    )
);

INSTANTIATE_TEST_SUITE_P(

    reorder,
    mem_regions_test,

    Values(

        make_regions_list_pair(
            {
                test_mem_reg{0x1000, 0x2000, 2},
                test_mem_reg{0x0000, 0x1000, 1},
            },
            {
                test_mem_reg{0x0000, 0x1000, 1},
                test_mem_reg{0x1000, 0x2000, 2},
            }
        )
    )
);

INSTANTIATE_TEST_SUITE_P(

    align_to_4k,
    mem_regions_test,

    Values(

        make_regions_list_pair(
            {
                test_mem_reg{0x0000, 0x1, 1},
                test_mem_reg{0x2fff, 0x3fff, 2},
                test_mem_reg{0x5500, 0x5600, 1},
            },
            {
                test_mem_reg{0x0000, 0x1000, 1},
                test_mem_reg{0x2000, 0x4000, 2},
                test_mem_reg{0x5000, 0x6000, 1},
            }
        )
    )
);

INSTANTIATE_TEST_SUITE_P(

    merge,
    mem_regions_test,

    Values(

        /* simple merge */
        make_regions_list_pair(
            {
                test_mem_reg{0x0000, 0x1000, 1},
                test_mem_reg{0x1000, 0x2000, 1},
            },
            {
                test_mem_reg{0x0000, 0x2000, 1},
            }
        ),

        /* merge after align to 4k [1/2] */
        make_regions_list_pair(
            {
                test_mem_reg{0x0000, 0x0fff, 1},
                test_mem_reg{0x1000, 0x2000, 1},
            },
            {
                test_mem_reg{0x0000, 0x2000, 1},
            }
        ),

        /* merge after align to 4k [2/2] */
        make_regions_list_pair(
            {
                test_mem_reg{0x0000, 0x1000, 1},
                test_mem_reg{0x1001, 0x2000, 1},
            },
            {
                test_mem_reg{0x0000, 0x2000, 1},
            }
        ),

        /* merge 3 regions */
        make_regions_list_pair(
            {
                test_mem_reg{0x0000, 0x1000, 1},
                test_mem_reg{0x1000, 0x2000, 1},
                test_mem_reg{0x2000, 0x3000, 1},
            },
            {
                test_mem_reg{0x0000, 0x3000, 1},
            }
        )
    )
);

INSTANTIATE_TEST_SUITE_P(

    full_overlap,
    mem_regions_test,

    Values(

        /*
         *  Full overlap (reg2.type > reg1.type)
         *
         *  +---------------------------------+
         *  |            region 1             |
         *  +---------------------------------+
         *            +---------------+
         *            |   region 2    |
         *            +---------------+
         */
        make_regions_list_pair(
            {
                test_mem_reg{0x0000, 0x8000, 1},
                test_mem_reg{0x3000, 0x4000, 2},
            },
            {
                test_mem_reg{0x0000, 0x3000, 1},
                test_mem_reg{0x3000, 0x4000, 2},
                test_mem_reg{0x4000, 0x8000, 1},
            }
        ),

        /*
         *  Full overlap (reg2.type < reg1.type)
         *
         *  +---------------------------------+
         *  |            region 1             |
         *  +---------------------------------+
         *            +---------------+
         *            |   region 2    |
         *            +---------------+
         */
        make_regions_list_pair(
            {
                test_mem_reg{0x0000, 0x8000, 2},
                test_mem_reg{0x3000, 0x4000, 1},
            },
            {
                test_mem_reg{0x0000, 0x8000, 2},
            }
        ),

        /*
         * Full overlap corner case (2a, reg2.type < reg1.type)
         *
         *  +---------------------------------+
         *  |            region 1             |
         *  +---------------------------------+
         *  +---------------------------------+
         *  |            region 2             |
         *  +---------------------------------+
        */
        make_regions_list_pair(
            {
                test_mem_reg{0x1000, 0x2000, 1},
                test_mem_reg{0x1000, 0x2000, 2},
            },
            {
                test_mem_reg{0x1000, 0x2000, 2},
            }
        ),

        /*
         * Full overlap corner case (2b, reg2.type < reg1.type)
         *
         *  +---------------------------------+
         *  |            region 1             |
         *  +---------------------------------+
         *  +---------------+
         *  |   region 2    |
         *  +---------------+
        */
        make_regions_list_pair(
            {
                test_mem_reg{0x0000, 0x4000, 1},
                test_mem_reg{0x0000, 0x2000, 2},
            },
            {
                test_mem_reg{0x0000, 0x2000, 2},
                test_mem_reg{0x2000, 0x4000, 1},
            }
        ),

        /*
         * Full overlap corner case (2b, reg2.type > reg1.type)
         *
         *  +---------------------------------+
         *  |            region 1             |
         *  +---------------------------------+
         *  +---------------+
         *  |   region 2    |
         *  +---------------+
        */
        make_regions_list_pair(
            {
                test_mem_reg{0x0000, 0x4000, 2},
                test_mem_reg{0x0000, 0x2000, 1},
            },
            {
                test_mem_reg{0x0000, 0x4000, 2},
            }
        ),

        /*
         * Full overlap corner case (2c, reg2.type < reg1.type)
         *
         *  +---------------------------------+
         *  |            region 1             |
         *  +---------------------------------+
         *                    +---------------+
         *                    |   region 2    |
         *                    +---------------+
        */
        make_regions_list_pair(
            {
                test_mem_reg{0x0000, 0x4000, 1},
                test_mem_reg{0x2000, 0x4000, 2},
            },
            {
                test_mem_reg{0x0000, 0x2000, 1},
                test_mem_reg{0x2000, 0x4000, 2},
            }
        ),

        /*
         * Full overlap corner case (2c, reg2.type > reg1.type)
         *
         *  +---------------------------------+
         *  |            region 1             |
         *  +---------------------------------+
         *                    +---------------+
         *                    |   region 2    |
         *                    +---------------+
        */
        make_regions_list_pair(
            {
                test_mem_reg{0x0000, 0x4000, 2},
                test_mem_reg{0x2000, 0x4000, 1},
            },
            {
                test_mem_reg{0x0000, 0x4000, 2},
            }
        )
    )
);


INSTANTIATE_TEST_SUITE_P(

    full_overlap_rev,
    mem_regions_test,

    Values(

        /*
         *  Full overlap (reg2.type > reg1.type)
         *
         *            +---------------+
         *            |   region 2    |
         *            +---------------+
         *  +---------------------------------+
         *  |            region 1             |
         *  +---------------------------------+
         */
        make_regions_list_pair(
            {
                test_mem_reg{0x3000, 0x4000, 2},
                test_mem_reg{0x0000, 0x8000, 1},
            },
            {
                test_mem_reg{0x0000, 0x3000, 1},
                test_mem_reg{0x3000, 0x4000, 2},
                test_mem_reg{0x4000, 0x8000, 1},
            }
        ),

        /*
         *  Full overlap (reg2.type < reg1.type)
         *
         *            +---------------+
         *            |   region 2    |
         *            +---------------+
         *  +---------------------------------+
         *  |            region 1             |
         *  +---------------------------------+
         */
        make_regions_list_pair(
            {
                test_mem_reg{0x3000, 0x4000, 1},
                test_mem_reg{0x0000, 0x8000, 2},
            },
            {
                test_mem_reg{0x0000, 0x8000, 2},
            }
        ),

        /*
         * Full overlap corner case (2b, reg2.type < reg1.type)
         *
         *  +---------------+
         *  |   region 2    |
         *  +---------------+
         *  +---------------------------------+
         *  |            region 1             |
         *  +---------------------------------+
        */
        make_regions_list_pair(
            {
                test_mem_reg{0x0000, 0x2000, 2},
                test_mem_reg{0x0000, 0x4000, 1},
            },
            {
                test_mem_reg{0x0000, 0x2000, 2},
                test_mem_reg{0x2000, 0x4000, 1},
            }
        ),

        /*
         * Full overlap corner case (2b, reg2.type > reg1.type)
         *
         *  +---------------+
         *  |   region 2    |
         *  +---------------+
         *  +---------------------------------+
         *  |            region 1             |
         *  +---------------------------------+
        */
        make_regions_list_pair(
            {
                test_mem_reg{0x0000, 0x2000, 1},
                test_mem_reg{0x0000, 0x4000, 2},
            },
            {
                test_mem_reg{0x0000, 0x4000, 2},
            }
        ),

        /*
         * Full overlap corner case (2c, reg2.type < reg1.type)
         *
         *                    +---------------+
         *                    |   region 2    |
         *                    +---------------+
         *  +---------------------------------+
         *  |            region 1             |
         *  +---------------------------------+
        */
        make_regions_list_pair(
            {
                test_mem_reg{0x2000, 0x4000, 2},
                test_mem_reg{0x0000, 0x4000, 1},
            },
            {
                test_mem_reg{0x0000, 0x2000, 1},
                test_mem_reg{0x2000, 0x4000, 2},
            }
        ),

        /*
         * Full overlap corner case (2c, reg2.type > reg1.type)
         *
         *                    +---------------+
         *                    |   region 2    |
         *                    +---------------+
         *  +---------------------------------+
         *  |            region 1             |
         *  +---------------------------------+
        */
        make_regions_list_pair(
            {
                test_mem_reg{0x2000, 0x4000, 1},
                test_mem_reg{0x0000, 0x4000, 2},
            },
            {
                test_mem_reg{0x0000, 0x4000, 2},
            }
        )
    )
);

INSTANTIATE_TEST_SUITE_P(

    partial_overlap,
    mem_regions_test,

    Values(

        /*
         *  Partial overlap (reg2.type > reg1.type)
         *
         *  +---------------------------------+
         *  |            region 1             |
         *  +---------------------------------+
         *                    +---------------------------+
         *                    |          region 2         |
         *                    +---------------------------+
         */
        make_regions_list_pair(
            {
                test_mem_reg{0x0000, 0x4000, 1},
                test_mem_reg{0x2000, 0x8000, 2},
            },
            {
                test_mem_reg{0x0000, 0x2000, 1},
                test_mem_reg{0x2000, 0x8000, 2},
            }
        ),

        /*
         *  Partial overlap (reg1.type > reg2.type)
         *
         *  +---------------------------------+
         *  |            region 1             |
         *  +---------------------------------+
         *                    +---------------------------+
         *                    |          region 2         |
         *                    +---------------------------+
         */
        make_regions_list_pair(
            {
                test_mem_reg{0x0000, 0x4000, 2},
                test_mem_reg{0x2000, 0x8000, 1},
            },
            {
                test_mem_reg{0x0000, 0x4000, 2},
                test_mem_reg{0x4000, 0x8000, 1},
            }
        ),

        /*
         *  Partial overlap (3a, reg2.type > reg1.type)
         *
         *  +----------------------------+
         *  |          region 1          |
         *  +----------------------------+
         *  +--------------------------------------------+
         *  |                  region 2                  |
         *  +--------------------------------------------+
         */
        make_regions_list_pair(
            {
                test_mem_reg{0x0000, 0x4000, 1},
                test_mem_reg{0x0000, 0x8000, 2},
            },
            {
                test_mem_reg{0x0000, 0x8000, 2},
            }
        ),

        /*
         *  Partial overlap (3a, reg1.type > reg2.type)
         *
         *  +----------------------------+
         *  |          region 1          |
         *  +----------------------------+
         *  +--------------------------------------------+
         *  |                  region 2                  |
         *  +--------------------------------------------+
         */
        make_regions_list_pair(
            {
                test_mem_reg{0x0000, 0x4000, 2},
                test_mem_reg{0x0000, 0x8000, 1},
            },
            {
                test_mem_reg{0x0000, 0x4000, 2},
                test_mem_reg{0x4000, 0x8000, 1},
            }
        )
    )
);
