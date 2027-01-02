/* SPDX-License-Identifier: BSD-2-Clause */

#include <string>
#include <vector>
#include <gtest/gtest.h>

#include "kernel_init_funcs.h"
#include "mocking.h"

extern "C" {
    #include <tilck/kernel/errno.h>
    #include <tilck/kernel/process.h>
    #include <tilck/kernel/sched.h>
}

using namespace std;
using namespace testing;

/*
 * A loader for which /script is a script that runs /interp, /dynamic and
 * /other_arch are programs that it refuses, and any other file is a program,
 * and a setup_process() that notes what it was asked to run.
 */
class ExecveMock : public KernelSingleton {

public:

    pdir_t *const loaded_pdir = (pdir_t *)0x1000;   /* never accessed */
    vector<string> args;
    int setup_count = 0;

    int load_elf_program(const char *path,
                         char *hdr,
                         struct elf_program_info *pinfo) override
    {
        if (!strcmp(path, "/script")) {
            strcpy(hdr, "#!/interp opt\n");
            return -ENOEXEC;
        }

        pinfo->dyn_exec = !strcmp(path, "/dynamic");
        pinfo->wrong_arch = !strcmp(path, "/other_arch");

        if (pinfo->dyn_exec || pinfo->wrong_arch)
            return -ENOEXEC;

        pinfo->pdir = loaded_pdir;
        return 0;
    }

    int setup_process(struct elf_program_info *pinfo,
                      struct task *ti,
                      const char *const *argv,
                      const char *const *env,
                      struct task **ti_ref,
                      regs_t *r) override
    {
        setup_count++;
        EXPECT_EQ(pinfo->pdir, loaded_pdir);

        if (pinfo->pdir != loaded_pdir)
            return -EFAULT;

        while (*argv)
            args.push_back(*argv++);

        *ti_ref = &tp.main_task_obj;
        return 0;
    }

    struct task_and_process tp = {};
};

class first_execve_test : public Test {

protected:

    ExecveMock mock;
    struct task *const first = &mock.tp.main_task_obj;

    /* What execve() needs of the first process and of the current task */
    char kernel_stack[KERNEL_STACK_SIZE];
    struct misc_buf misc_buf = {};

    void SetUp() override {
        init_kmalloc_for_tests();
        first->pi = &mock.tp.process_obj;
        first->kernel_stack = kernel_stack;
        atomic_store(&first->state, TASK_STATE_RUNNING);
        init_task_lists(first);
        init_process_lists(first->pi);
        get_curr_task()->misc_buf = &misc_buf;
        force_enable_preemption();
    }

    void TearDown() override {
        disable_preemption();
        get_curr_task()->misc_buf = nullptr;

        if (atomic_load(&first->state) == TASK_STATE_RUNNABLE)
            task_change_state(first, TASK_STATE_SLEEPING);
    }
};

/*
 * A script as the first process: its interpreter is started, once. The mock
 * fails if it is asked to start a program that was never loaded.
 */
TEST_F(first_execve_test, script)
{
    const char *const argv[] = { "/script", "a", nullptr };

    EXPECT_EQ(first_execve(argv[0], argv), 0);
    EXPECT_EQ(mock.setup_count, 1);
    EXPECT_EQ(mock.args, (vector<string> { "/interp", "opt", "/script", "a" }));
}

/*
 * A first program that cannot run is an error for the caller, a kernel thread.
 * For a process, execve() kills it: here, there is no process yet.
 */
TEST_F(first_execve_test, program_that_cannot_run)
{
    for (const char *path : { "/dynamic", "/other_arch" }) {

        const char *const argv[] = { path, nullptr };

        EXPECT_EQ(first_execve(path, argv), -ENOEXEC) << path;
        EXPECT_EQ(mock.setup_count, 0);
    }
}
