# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# A job in the background is stopped as it writes to the terminal. Then it's
# killed: the signal waits until the job is continued, and it comes before what
# the job was about to do. On Linux its system call starts over and the signal
# is taken first; on Tilck the call fails with EINTR, see
# tty_wait_for_foreground(). For a signal that kills, that is the same: the job
# does nothing after `fg`.
REQUIRES = ["job_control"]
begin_job_control_test()

run_in_shell(r"stty tostop{ret}", ["stty tostop"])
run_in_shell(r"echo out &{ret}", [
    "echo out &",
    "[1]+ Stopped (tty output) echo out",
], job_notice=True)
run_in_shell(r"stty -tostop; kill %1{ret}", ["stty -tostop; kill %1"])
run_in_shell(r"fg{ret}", ["fg", "echo out", "Terminated"])

end_job_control_test()
