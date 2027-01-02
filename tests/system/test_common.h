/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include "devshell.h"

void create_test_file(const char *path, int n);
int remove_test_file(const char *path, int n);
void remove_test_file_expecting_success(const char *path, int n);
bool running_on_tilck(void);
void not_on_tilck_message(void);
bool kernel_zeros_damaged(void);
void kernel_zeros_restore(void);
bool get_kernel_used_mem(long *val);
void check_mem_given_back(void (*func)(void *));

/* The devices that stop a process in the kernel: see test_fmmap.c */
bool slowmap_skip(void);
char *slowmap_open(int prot);
void slowmap_wait(void);
void slowmap_go(void);

/* Masks of signals: a bit for each of the signals from 1 to 31 */
#define SIG_BIT(sig)                 (1u << (sig))
#define ALL_BLOCKED                                            \
    (~(1u | SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP)))

void sigh_install(int sig, void (*handler)(int));
unsigned sigh_get_mask(void);
void sigh_set_mask(unsigned mask);
void sigh_check_mask(const char *when, unsigned expected);
void sigh_run(const char *what, void (*func)(void), int expected);
long sigh_syscall_on_stack(long n, long arg1, long arg2, void *sp);
int sigh_start_sender(void);
void sigh_stop_sender(int pid);

int test_sig(void (*child_func)(void *),
             void *arg,
             int ex_sig,
             int ex_code,
             int signal_to_send);
