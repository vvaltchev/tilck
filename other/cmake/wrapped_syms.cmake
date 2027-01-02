# SPDX-License-Identifier: BSD-2-Clause
cmake_minimum_required(VERSION 3.22)

set(
    WRAPPED_SYMS

    assert_failed
    not_reached
    not_implemented
    tilck_vprintk
    printk_end_drawing
    get_rem_stack
    kmutex_lock
    kmutex_unlock
    kcond_wait_sig_atomic
    enable_preemption
    debug_preempt_lock_acquired
    fat_ramdisk_prepare_for_mmap
    wth_create_thread_for
    wth_wakeup
    general_kmalloc
    general_kfree
    kmalloc_get_first_heap
    create_dev_file
    get_sys_time
    use_kernel_arg
    find_addr_of_symbol
    handle_sys_trace_arg
    tracing_get_syscall_name
    copy_str_from_user
    copy_from_user
    user_prepare_range
    bintree_find_internal
    load_elf_program
    setup_process

    experiment_bar
    experiment_foo
    check_in_irq_handler
)
