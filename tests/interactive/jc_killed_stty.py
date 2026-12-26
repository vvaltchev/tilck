# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# A job in the background is stopped as it changes the terminal. Then it's
# killed: the signal waits until the job is continued, and it comes before what
# the job was about to do. On Linux its system call starts over and the signal
# is taken first; on Tilck the call fails with EINTR, see
# tty_wait_for_foreground(). For a signal that kills, that is the same: the job
# does nothing after `fg`.
REQUIRES = ["job_control"]
begin_job_control_test()

run_in_shell(r"stty tostop &{ret}", [
    "stty tostop &",
    "[1]+ Stopped (tty output) stty tostop",
], job_notice=True)
run_in_shell(r"kill %1{ret}", ["kill %1"])
run_in_shell(r"fg{ret}", ["fg", "stty tostop", "Terminated"])
run_in_shell(r"stty -a | grep -o '.tostop'{ret}", [
    "stty -a | grep -o '.tostop'",
    "-tostop",
])

end_job_control_test()
