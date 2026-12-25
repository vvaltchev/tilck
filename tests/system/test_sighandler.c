/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/syscall.h>

#include "devshell.h"
#include "test_common.h"

/*
 * What a process can do with its signal handlers. All of these tests pass on
 * Linux too.
 */

/*
 * The registers that a signal handler has interrupted are on the user stack,
 * above the handler's own frame, and rt_sigreturn() puts them back: here, the
 * handler changes them.
 */

enum forge_op {
    forge_set,             /* a word of the frame gets the value */
    forge_or,
    forge_and,
    forge_fill,            /* all the words get the value */
    forge_random,          /* the same, but the value is just the seed */
};

static struct {

    enum forge_op op;
    ulong val;
    int word;

} forge;

static volatile ulong *forge_stack_end;

/* True if the value looks like an address of our code */
static bool forge_is_text_addr(ulong val)
{
    extern char __executable_start[];
    extern char etext[];

    return IN_RANGE(val, (ulong)__executable_start, (ulong)etext);
}

static void forge_handler(int sig)
{
    volatile ulong *const frame = __builtin_frame_address(0);

#if defined(__i386__)
    volatile ulong *const begin = frame + 3;  /* ebp, return address, sig */
#elif defined(__x86_64__)
    volatile ulong *const begin = frame + 2;  /* rbp, return address */
#else
    volatile ulong *const begin = frame;
#endif

    volatile ulong *const w = begin + forge.word;
    ulong val = forge.val;

    if (forge.op >= forge_fill) {

        for (volatile ulong *p = begin; p < forge_stack_end; p++) {

            if (forge.op == forge_random)
                val = val * 1103515245 + 12345;

            *p = val;
        }

        return;
    }

    if (w >= forge_stack_end)
        return;

    if (forge.op == forge_set)
        *w = val;
    else if (!forge_is_text_addr(*w)) /* don't jump to some code of ours */
        *w = forge.op == forge_or ? *w | val : *w & val;
}

/*
 * Get a signal and, right after its handler, run a privileged instruction. No
 * matter what the handler has done to the registers, it must not succeed.
 */
static void forge_child(void)
{
    const int pid = getpid();
    ulong stack_var;

    forge_stack_end = &stack_var;
    signal(SIGUSR1, &forge_handler);

#if defined(__i386__)
    asmVolatile("int $0x80\n\t"
                "cli\n\t"
                :
                : "a" (SYS_kill), "b" (pid), "c" (SIGUSR1)
                : "memory");
#elif defined(__x86_64__)
    asmVolatile("syscall\n\t"
                "cli\n\t"
                :
                : "a" (SYS_kill), "D" (pid), "S" (SIGUSR1)
                : "rcx", "r11", "memory");
#elif defined(__riscv)
    {
        register ulong a0 asm("a0") = pid;
        register ulong a1 asm("a1") = SIGUSR1;
        register ulong a7 asm("a7") = SYS_kill;

        asmVolatile("ecall\n\t"
                    "csrr a0, sstatus\n\t"
                    : "+r" (a0)
                    : "r" (a1), "r" (a7)
                    : "memory");
    }
#endif

    _exit(1);
}

static bool forge_run(enum forge_op op, int word, ulong val)
{
    int pid, rc, wstatus;

    forge.op = op;
    forge.word = word;
    forge.val = val;

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid)
        forge_child();

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);

    if (WIFSIGNALED(wstatus))
        return true;

    printf("FAIL: op: %d, word: %d, value: %p: the child was not killed\n",
           op, word, (void *)val);
    return false;
}

/* Test that a signal handler cannot use rt_sigreturn() to get any privilege */
int cmd_sigframe1(int argc, char **argv)
{
    static const ulong bad_values[] = {
        0,
        (ulong)-1,
        0xffff,
        0x8,               /* i386: the selector of the kernel's code */
        0x10,              /* i386: the selector of the kernel's data */
        (ulong)-1 << (NBITS - 2), /* i386: an address of the kernel */
    };

    static const ulong bits[] = {
        0x100,             /* riscv: SPP */
        0x3000,            /* i386: IOPL */
        0x20000,           /* i386: VM */
        0x40000,           /* riscv: SUM */
    };

    int failures = 0;

    for (int word = 0; word < 48; word++) {

        for (int i = 0; i < ARRAY_SIZE(bad_values); i++)
            failures += !forge_run(forge_set, word, bad_values[i]);

        for (int i = 0; i < ARRAY_SIZE(bits); i++) {
            failures += !forge_run(forge_or, word, bits[i]);
            failures += !forge_run(forge_and, word, ~bits[i]);
        }
    }

    for (int i = 0; i < ARRAY_SIZE(bad_values); i++)
        failures += !forge_run(forge_fill, 0, bad_values[i]);

    for (int i = 0; i < 50; i++)
        failures += !forge_run(forge_random, 0, i);

    printf("Failures: %d\n", failures);
    return failures > 0;
}

static volatile double sigframe2_num = 1.5;

static void sigframe2_handler(int sig)
{
    sigframe2_num *= 2;
}

/*
 * Test that a process can use the FPU for the first time in a signal handler
 * and go on using it after that.
 */
int cmd_sigframe2(int argc, char **argv)
{
    int pid, rc, wstatus;

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        signal(SIGUSR1, &sigframe2_handler);
        kill(getpid(), SIGUSR1);
        sigframe2_num += 1;
        usleep(1000); /* let the kernel save the FPU registers */
        sigframe2_num *= 4;
        _exit(sigframe2_num != 16.0);
    }

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);

    if (WIFSIGNALED(wstatus))
        printf("FAIL: child killed by signal %d\n", WTERMSIG(wstatus));

    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
    return 0;
}
