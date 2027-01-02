/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_debug.h>
#include <tilck/common/basic_defs.h>
#include <tilck/common/string_util.h>

#include <tilck/kernel/syscalls.h>
#include <tilck/kernel/self_tests.h>
#include <tilck/kernel/elf_utils.h>
#include <tilck/kernel/user.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/gcov.h>
#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/debugger.h>

typedef int (*tilck_cmd_func)(ulong, ulong, ulong, ulong);
static int tilck_sys_run_selftest(const char *user_selftest);
static int tilck_sys_debugger(void);
static int tilck_call_fn_0(const char *fn_name);
static int tilck_get_var_long(const char *var_name, long *buf);
static int tilck_busy_wait(ulong n);

static void *tilck_cmds[TILCK_CMD_COUNT] = {

    [TILCK_CMD_RUN_SELFTEST] = tilck_sys_run_selftest,
    [TILCK_CMD_GCOV_GET_NUM_FILES] = tilck_sys_gcov_get_file_count,
    [TILCK_CMD_GCOV_FILE_INFO] = tilck_sys_gcov_get_file_info,
    [TILCK_CMD_GCOV_GET_FILE] = tilck_sys_gcov_get_file,
    [TILCK_CMD_QEMU_POWEROFF] = debug_qemu_turn_off_machine,
    [TILCK_CMD_SET_SAT_ENABLED] = set_sched_alive_thread_enabled,
    [TILCK_CMD_DEBUG_PANEL] = NULL,
    [TILCK_CMD_TRACING_TOOL] = NULL,
    [TILCK_CMD_PS_TOOL] = NULL,
    [TILCK_CMD_DEBUGGER_TOOL] = tilck_sys_debugger,
    [TILCK_CMD_CALL_FUNC_0] = NULL,
    [TILCK_CMD_GET_VAR_LONG] = NULL,
    [TILCK_CMD_BUSY_WAIT] = NULL,

    /* Installed by the debugpanel module on load (NULL otherwise). */
    [TILCK_CMD_DP_GET_TASKS] = NULL,
    [TILCK_CMD_DP_GET_HEAPS] = NULL,
    [TILCK_CMD_DP_GET_KMALLOC_CHUNKS] = NULL,
    [TILCK_CMD_DP_GET_IRQ_STATS] = NULL,
    [TILCK_CMD_DP_GET_MEM_MAP] = NULL,
    [TILCK_CMD_DP_GET_MEM_GLOBAL_STATS] = NULL,
    [TILCK_CMD_DP_GET_MTRRS] = NULL,
    [TILCK_CMD_DP_TRACE_SET_FILTER] = NULL,
    [TILCK_CMD_DP_TRACE_GET_FILTER] = NULL,
    [TILCK_CMD_DP_TASK_SET_TRACED] = NULL,
};

void register_tilck_cmd(int cmd_n, void *func)
{
    ASSERT(0 <= cmd_n && cmd_n < TILCK_CMD_COUNT);
    VERIFY(tilck_cmds[cmd_n] == NULL);

    tilck_cmds[cmd_n] = func;
}

static int tilck_sys_run_selftest(const char *u_selftest)
{
    struct self_test *se;
    char buf[96];
    int rc;

    if (!KERNEL_SELFTESTS)
        return -EINVAL;

    rc = copy_str_from_user(buf, u_selftest, sizeof(buf) - 1, NULL);

    if (rc != 0)
        return -EFAULT;

    if (!strcmp(buf, "runall")) {
        return se_runall();
    }

    se = se_find(buf);

    if (!se)
        return -EINVAL;

    printk("Running self-test: %s\n", buf);
    return se_run(se);
}

static int tilck_sys_debugger(void)
{
    if (!KERNEL_RUNTIME_DEBUGGER)
        return -EINVAL;

    return runtime_debugger();
}

int sys_tilck_cmd(int cmd_n, ulong a1, ulong a2, ulong a3, ulong a4)
{
    tilck_cmd_func func;

    if (!IN_RANGE(cmd_n, 0, TILCK_CMD_COUNT))
        return -EINVAL;

    *(void **)(&func) = tilck_cmds[cmd_n];

    if (!func)
        return -EINVAL;

    return func(a1, a2, a3, a4);
}
