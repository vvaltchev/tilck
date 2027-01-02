/* SPDX-License-Identifier: BSD-2-Clause */
/* style_check: multi-include */

DEF_3(wrap, assert_failed, void, const char *, const char *, int)
DEF_2(wrap, not_reached, void, const char *, int)
DEF_2(wrap, not_implemented, void, const char *, int)
DEF_3(wrap, tilck_vprintk, void, u32, const char *, va_list)
DEF_0(wrap, printk_end_drawing, void)
DEF_0(wrap, get_rem_stack, ulong)
DEF_1(wrap, kmutex_lock, void, struct kmutex *)
DEF_1(wrap, kmutex_unlock, void, struct kmutex *)
DEF_2(wrap, fat_ramdisk_prepare_for_mmap, int, void *, size_t *)
DEF_1(wrap, wth_create_thread_for, int, void *)
DEF_1(wrap, wth_wakeup, void, void *)
#if KRN_TRACK_NESTED_INTERR
DEF_0(wrap, check_in_irq_handler, void)
#endif
DEF_2(wrap, general_kmalloc, void *, size_t *, u32)
DEF_3(wrap, general_kfree, void, void *, size_t *, u32)
DEF_1(wrap, kmalloc_get_first_heap, void *, size_t *)
DEF_1(wrap, pdir_destroy, void, pdir_t *)
DEF_1(wrap, asm_save_regs_and_schedule, bool, void *)
DEF_0(real, experiment_bar, bool)
DEF_1(real, experiment_foo, int, int)
DEF_0(real, get_sys_time, u64)
DEF_3(real, kcond_wait_sig_atomic, bool,
      struct kcond *, struct preempt_lock *, u32)
DEF_0(real, enable_preemption, void)
DEF_1(real, debug_preempt_lock_acquired, void, struct preempt_lock *)
DEF_1(real, handle_sys_trace_arg, int , const char *);
DEF_1(real, tracing_get_syscall_name, const char *, u32);
DEF_4(real, copy_str_from_user, int, void *, const void *, size_t, size_t *);
DEF_4(real, create_dev_file, int, const char *, u16, u16, void **);
DEF_3(real, copy_from_user, int, void *, const void *, size_t);
DEF_3(real, user_prepare_range, int, void *, size_t, bool);
DEF_4(real, bintree_find_internal, void *,
      void *, const void *, cmpfun_ptr, long);
DEF_1(real, find_addr_of_symbol, ulong, const char *);
DEF_3(real, load_elf_program, int,
      const char *, char *, struct elf_program_info *);
DEF_6(real, setup_process, int,
      struct elf_program_info *, struct task *, const char *const *,
      const char *const *, struct task **, regs_t *);
