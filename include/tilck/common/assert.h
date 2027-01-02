/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * NOTE: there's no #pragma once in this header. It is supposed to be included
 * more than once, when necessary.
 *
 * Q: Why having a separate header for ASSERT instead of just using panic.h ?
 *
 * A: Because an ASSERT macro is defined in gnuefi as well. Because of that,
 *    the EFI bootloader cannot build. Currently, panic.h includes automatically
 *    assert.h in all the cases except where NO_TILCK_ASSERT is defined. Because
 *    ASSERTs are used in headers as well, in order to include gnuefi headers
 *    is necessary to #undef ASSERT and re-define it after including the gnuefi
 *    headers by including this header again.
 */

#pragma once
#include <tilck/common/basic_defs.h>

NORETURN void assert_failed(const char *expr, const char *file, int line);

/* What a failed ASSERT knows of itself */
struct assert_info {
    ulong ip;               /* where it is, in the code */
    const char *expr;
    const char *file;
    int line;
};

#if defined(__i386__) && defined(__TILCK_KERNEL__) && \
   !defined(UNIT_TEST_ENVIRONMENT)

    /*
     * In the kernel, an ASSERT that fails uses no stack: maybe there is none
     * left. It jumps to asm_assert_failed(), which goes on as panic() does,
     * with the address of a struct assert_info in EAX. As this is not a call,
     * it's the struct that says where the ASSERT is: just one register is lost.
     */
    #define ASSERT_FAILED(expr)                                       \
        do {                                                          \
            asmVolatile("1:\n\t"                                      \
                        "movl $2f, %%eax\n\t"                         \
                        "jmp asm_assert_failed\n\t"                   \
                        ".pushsection .rodata.assert, \"a\"\n\t"      \
                        ".balign 4\n"                                 \
                        "2:\n\t"                                      \
                        ".long 1b, %c0, %c1, %c2\n\t"                 \
                        ".popsection"                                 \
                        : /* no output */                             \
                        : "i" (expr), "i" (__FILE__), "i" (__LINE__)  \
            );                                                        \
            __builtin_unreachable();                                  \
        } while (0)

#else

    #define ASSERT_FAILED(expr) assert_failed(expr, __FILE__, __LINE__)

#endif

#ifdef ASSERT
    #undef ASSERT
#endif

#ifndef NDEBUG

    #define ASSERT(x)                                                 \
        do {                                                          \
            if (UNLIKELY(!(x)))                                       \
                ASSERT_FAILED(#x);                                    \
        } while (0)

#else

    #define ASSERT(x) do { /* nothing */ } while (0)

#endif

