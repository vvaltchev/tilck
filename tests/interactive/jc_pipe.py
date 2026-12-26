# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# Job control typed in the shell: the pipelines. A pipeline is one job, with all
# its processes in one group.
REQUIRES = ["job_control"]
begin_job_control_test()

cat2 = run_reader_in_shell(r"cat | cat")
type_and_wait(r"{ctrl-z}", cat2 + ["^Z[1]+ Stopped cat | cat"])
run_in_shell(r"jobs; jobs -l{ret}", [
    "jobs; jobs -l",
    "[1]+ Stopped cat | cat",
    "[1]+ <pid> Stopped cat",
    "<pid> | cat",
])
run_in_shell(r"fg{ret}", ["fg", "cat | cat"], at_prompt=False)
type_and_wait(r"two{ret}", ["fg", "cat | cat", "two", "two"], at_prompt=False)
type_and_wait(r"{ctrl-c}", ["fg", "cat | cat", "two", "two", "^C"])
run_in_shell(r"jobs{ret}", ["jobs"])

# Three processes, and the end of the input instead of Ctrl+C
cat3 = run_reader_in_shell(r"cat | cat | cat")
type_and_wait(r"{ctrl-z}", cat3 + ["^Z[1]+ Stopped cat | cat | cat"])
run_in_shell(r"jobs -l{ret}", [
    "jobs -l",
    "[1]+ <pid> Stopped cat",
    "<pid> | cat",
    "<pid> | cat",
])
run_in_shell(r"fg{ret}", ["fg", "cat | cat | cat"], at_prompt=False)
type_and_wait(r"two{ret}", [
    "fg",
    "cat | cat | cat",
    "two",
    "two",
], at_prompt=False)
type_and_wait(r"{ctrl-d}", ["fg", "cat | cat | cat", "two", "two"])
run_in_shell(r"jobs{ret}", ["jobs"])

# The first process has ended, and it was the leader of the group: the group is
# still there, as long as it has another process
run_in_shell(r"true | cat{ret}", ["true | cat"])
run_in_shell(r"echo 'echo up; while :; do sleep 1; done' > w{ret}", [
    "echo 'echo up; while :; do sleep 1; done' > w",
])
run_in_shell(r"true | sh w{ret}", ["true | sh w", "up"], at_prompt=False)
type_and_wait(r"{ctrl-z}", [
    "true | sh w",
    "up",
    "^Z[1]+ Stopped true | sh w",
])
run_in_shell(r"jobs -l{ret}", [
    "jobs -l",
    "[1]+ <pid> Stopped true",
    "<pid> | sh w",
])
run_in_shell(r"bg{ret}", ["bg", "[1] true | sh w"])
run_in_shell(r"jobs{ret}", ["jobs", "[1]+ Running true | sh w"])
run_in_shell(r"fg{ret}", ["fg", "true | sh w"], at_prompt=False)
type_and_wait(r"{ctrl-c}", ["fg", "true | sh w", "^C"])
run_in_shell(r"rm w{ret}", ["rm w"])

end_job_control_test()
