# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# Job control typed in the shell: the jobs in the background that use the
# terminal. The ones that read it, or change it, are stopped. The ones that
# write are not, unless the terminal has the flag `tostop`.
REQUIRES = ["job_control"]
begin_job_control_test()

run_in_shell(r"cat &{ret}", [
    "cat &",
    "[1]+ Stopped (tty input) cat",
], job_notice=True)
run_in_shell(r"jobs{ret}", ["jobs", "[1]+ Stopped (tty input) cat"])

# In the background it stops again, and in the foreground it reads
run_in_shell(r"bg{ret}", [
    "bg",
    "[1] cat",
    "[1]+ Stopped (tty input) cat",
], job_notice=True)
run_in_shell(r"fg{ret}", ["fg", "cat"], at_prompt=False)
type_and_wait(r"one{ret}", ["fg", "cat", "one", "one"], at_prompt=False)
type_and_wait(r"{ctrl-c}", ["fg", "cat", "one", "one", "^C"])

run_in_shell(r"echo out &{ret}", [
    "echo out &",
    "out",
    "[1]+ Done echo out",
], job_notice=True)

run_in_shell(r"stty tostop{ret}", ["stty tostop"])
run_in_shell(r"echo out &{ret}", [
    "echo out &",
    "[1]+ Stopped (tty output) echo out",
], job_notice=True)
run_in_shell(r"jobs{ret}", ["jobs", "[1]+ Stopped (tty output) echo out"])
run_in_shell(r"fg{ret}", ["fg", "echo out", "out"])
run_in_shell(r"stty -tostop{ret}", ["stty -tostop"])
run_in_shell(r"echo out &{ret}", [
    "echo out &",
    "out",
    "[1]+ Done echo out",
], job_notice=True)

# A change of the settings stops the job, no matter what the flag is. Only the
# signal KILL ends it while it's stopped, and the settings are not changed.
run_in_shell(r"stty -echo &{ret}", [
    "stty -echo &",
    "[1]+ Stopped (tty output) stty -echo",
], job_notice=True)
run_in_shell(r"kill %1; jobs{ret}", [
    "kill %1; jobs",
    "[1]+ Stopped (tty output) stty -echo",
])
run_in_shell(r"kill -9 %1{ret}", [
    "kill -9 %1",
    "[1]+ Killed stty -echo",
], job_notice=True)
run_in_shell(r"echo seen{ret}", ["echo seen", "seen"])

end_job_control_test()
