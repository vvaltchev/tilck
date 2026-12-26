/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

#if defined(__TILCK_KERNEL__) && !defined(__TILCK_HAL__)
    #ifndef CLANGD
        #error Never include this header directly. Include <tilck/kernel/hal.h>.
    #endif
#endif

#ifdef CLANGD
    /* style_check: disable typed_literal_suffix */
    #define get_stack_ptr()  ((ulong)0) // CLANGD-ONLY!
#endif

#include <tilck_gen_headers/config_kernel.h>
#include <tilck/common/basic_defs.h>
#include <tilck/common/page_size.h>
#include <tilck/kernel/arch/x86_64/asm_defs.h>

struct x86_64_regs {
    /* STUB struct */
    s32 int_num;
    u32 err_code;
    u64 rsp, rbp, rax, rip;
    u64 rflags;
    u64 userrsp;
    u32 custom_flags;
};

typedef struct x86_64_regs regs_t;

struct x86_64_arch_proc_members {
    /* STUB struct */
    ulong some_var; /* avoid error: empty struct has size 0 in C, 1 in C++ */
};

struct x86_64_arch_task_members {
    u16 fpu_regs_size;
    void *fpu_regs;
};

static ALWAYS_INLINE int regs_intnum(regs_t *r)
{
    NOT_IMPLEMENTED();
    return 0;
}

static ALWAYS_INLINE void set_return_register(regs_t *r, ulong value)
{
    r->rax = value;
}

static ALWAYS_INLINE ulong get_return_register(regs_t *r)
{
    return r->rax;
}

NORETURN static ALWAYS_INLINE void context_switch(regs_t *r)
{
    NOT_IMPLEMENTED();
}

/*
 * Not under UNIT_TEST_ENVIRONMENT: the gtests run on a host stack, not on a
 * kernel stack, so the cross-arch test version in hal.h takes over.
 */
#ifndef UNIT_TEST_ENVIRONMENT
static ALWAYS_INLINE ulong get_rem_stack(void)
{
    return (get_stack_ptr() & ((ulong)KERNEL_STACK_SIZE - 1));
}
#endif

static ALWAYS_INLINE void *regs_get_stack_ptr(regs_t *r)
{
    return TO_PTR(r->rsp);
}

static ALWAYS_INLINE void *regs_get_frame_ptr(regs_t *r)
{
    return TO_PTR(r->rbp);
}

static ALWAYS_INLINE void *regs_get_ip(regs_t *r)
{
    return TO_PTR(r->rip);
}

/* STUB: x86_64 exception handling is not implemented yet */
static ALWAYS_INLINE bool regs_in_usermode(regs_t *r)
{
    return false;
}

static ALWAYS_INLINE void regs_set_ip(regs_t *r, ulong value)
{
    r->rip = value;
}

static ALWAYS_INLINE ulong regs_get_usersp(regs_t *r)
{
    return r->userrsp;
}

static ALWAYS_INLINE void regs_set_usersp(regs_t *r, ulong value)
{
    r->userrsp = value;
}
