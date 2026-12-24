# SPDX-License-Identifier: BSD-2-Clause

import gdb # pylint: disable=import-error
from . import base_utils as bu
from . import tasks

class printer_struct_task:

    def __init__(self, val):
        self.val = val

    def children(self):

        task = self.val
        pi = task['pi']
        state_regs = "(null)"

        if pi['pid'] != 0:
            pi_str = f"(struct process *) {bu.fixhex32(int(pi))}"
        else:
            pi_str = "<kernel_process_pi>"

        if task['state_regs']:
            state_regs = task['state_regs'].dereference()

        return [
            ("tid                 ", task["tid"]),
            ("pi                  ", pi_str),
            ("state               ", tasks.get_task_state(task)),
            ("kthread_name        ", task["kthread_name"]),
            ("is_main_thread      ", task["is_main_thread"]),
            ("running_in_kernel   ", task['running_in_kernel']),
            ("stop_pending        ", task['stop_pending']),
            ("vfork_stopped       ", task['vfork_stopped']),
            ("traced              ", task['traced']),
            ("kernel_stack        ", task['kernel_stack']),
            ("args_copybuf        ", task['args_copybuf']),
            ("misc_buf            ", task['misc_buf']),
            ("wstatus             ", task['wstatus']),
            ("slice_used          ", task['ticks']['slice_used']),
            ("slice               ", task['ticks']['slice']),
            ("total_ticks         ", task['ticks']['total']),
            ("total_kernel_ticks  ", task['ticks']['total_kernel']),
            ("wakeup_at_tick      ", task['primary_timer']['wakeup_at_tick']),
            ("timer_ready         ", task['timer_ready']),
            ("wobj                ", task['wobj']),
            ("state_regs          ", state_regs),
        ]

    def to_string(self):
        return bu.fmt_type("struct task", self.val)

bu.register_tilck_regex_pp(
    'task', '^task$', printer_struct_task
)
