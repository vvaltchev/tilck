# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# FAILS: a job in the background is stopped as it writes to the terminal. Then
# it's killed: the signal waits until the job is continued. On Linux it dies at
# that point, as its system call starts over and the signal comes first. On
# Tilck, `fg` has already put it in the foreground, so the system call goes on
# and the job dies after that: tty_wait_for_foreground() does not look at the
# pending signals after a stop. What is expected here is what Linux does.
require_job_control()

run_in_shell(r"stty tostop{ret}", ["stty tostop"])
run_in_shell(r"echo out &{ret}", [
    "echo out &",
    "[1]+ Stopped (tty output) echo out",
], job_notice=True)
run_in_shell(r"stty -tostop; kill %1{ret}", ["stty -tostop; kill %1"])
run_in_shell(r"fg{ret}", ["fg", "echo out", "Terminated"])

end_job_control_test()
