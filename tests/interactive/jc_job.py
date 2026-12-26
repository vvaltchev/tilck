# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# Job control typed in the shell: one job. What each jc_* test expects is what
# the same BusyBox writes on Linux, on a pseudo terminal. A job is a process, or
# more, that the shell creates: `cat`, `sh`, `yes`, and anything with `&`. The
# commands that the shell runs by itself are not jobs: see jc_errors.
REQUIRES = ["job_control"]
begin_job_control_test()

# A job that reads the terminal
cat = run_reader_in_shell(r"cat")
type_and_wait(r"{ctrl-z}", cat + ["^Z[1]+ Stopped cat"])
run_in_shell(r"jobs{ret}", ["jobs", "[1]+ Stopped cat"])
run_in_shell(r"fg{ret}", ["fg", "cat"], at_prompt=False)
type_and_wait(r"two{ret}", ["fg", "cat", "two", "two"], at_prompt=False)
type_and_wait(r"{ctrl-d}", ["fg", "cat", "two", "two"])
run_in_shell(r"jobs{ret}", ["jobs"])

# A job that does not read it, and that ends when we want
run_in_shell(
    r"echo 'echo up; while [ ! -e go ]; do sleep 1; done' > w{ret}",
    ["echo 'echo up; while [ ! -e go ]; do sleep 1; done' > w"]
)
run_in_shell(r"sh w{ret}", ["sh w", "up"], at_prompt=False)
type_and_wait(r"{ctrl-z}", ["sh w", "up", "^Z[1]+ Stopped sh w"])
run_in_shell(r"bg{ret}", ["bg", "[1] sh w"])
run_in_shell(r"jobs{ret}", ["jobs", "[1]+ Running sh w"])
run_in_shell(r"touch go; sleep 2{ret}", [
    "touch go; sleep 2",
    "[1]+ Done sh w",
])

# The same, started in the background
run_in_shell(r"rm go{ret}", ["rm go"])
run_in_shell(r"sh w &{ret}", ["sh w &", "up"], at_prompt=None)
type_and_wait(r"{ret}", ["sh w &", "up"])
run_in_shell(r"jobs{ret}", ["jobs", "[1]+ Running sh w"])
run_in_shell(r"touch go; sleep 2; rm go w{ret}", [
    "touch go; sleep 2; rm go w",
    "[1]+ Done sh w",
])

# A job that is always running: it stops while it's in user mode, or in the
# middle of a write()
run_in_shell(r"yes > /dev/null{ret}", ["yes > /dev/null"], at_prompt=False)
type_and_wait(r"{ctrl-z}", [
    "yes > /dev/null",
    "^Z[1]+ Stopped yes 1>/dev/null",
])
run_in_shell(r"bg{ret}", ["bg", "[1] yes 1>/dev/null"])
run_in_shell(r"fg{ret}", ["fg", "yes 1>/dev/null"], at_prompt=False)
type_and_wait(r"{ctrl-z}", [
    "fg",
    "yes 1>/dev/null",
    "^Z[1]+ Stopped yes 1>/dev/null",
])

# A signal that kills waits for a stopped job to go on
run_in_shell(r"kill %1{ret}", ["kill %1"])
run_in_shell(r"jobs{ret}", ["jobs", "[1]+ Stopped yes 1>/dev/null"])
run_in_shell(r"fg{ret}", ["fg", "yes 1>/dev/null", "Terminated"])

end_job_control_test()
