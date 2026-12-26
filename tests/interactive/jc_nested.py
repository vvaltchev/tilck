# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# Job control typed in the shell: a shell inside the shell, with jobs of its own
# and without. After each of them, the first shell has the terminal again.
REQUIRES = ["job_control"]
begin_job_control_test()

run_in_shell(r"sh{ret}", ["sh"])
cat = run_reader_in_shell(r"cat")
type_and_wait(r"{ctrl-z}", cat + ["^Z[1]+ Stopped cat"])
run_in_shell(r"exit{ret}", ["exit", "You have stopped jobs."])
type_and_wait(r"exit{ret}", ["exit", "You have stopped jobs.", "exit"])

# The same with Ctrl+D
run_in_shell(r"sh{ret}", ["sh"])
run_reader_in_shell(r"cat")
type_and_wait(r"{ctrl-z}", cat + ["^Z[1]+ Stopped cat"])
run_in_shell(r"{ctrl-d}", ["You have stopped jobs."])
type_and_wait(r"{ctrl-d}", ["You have stopped jobs."])

run_in_shell(r"jobs{ret}", ["jobs"])
run_reader_in_shell(r"cat")
type_and_wait(r"{ctrl-z}", cat + ["^Z[1]+ Stopped cat"])
run_in_shell(r"fg{ret}", ["fg", "cat"], at_prompt=False)
type_and_wait(r"{ctrl-c}", ["fg", "cat", "^C"])

# The inner shell stops itself: it's a job, as any other
run_in_shell(r"sh{ret}", ["sh"])
run_in_shell(r"echo in; kill -STOP $${ret}", [
    "echo in; kill -STOP $$",
    "in",
    "[1]+ Stopped (signal) sh",
])
run_in_shell(r"jobs{ret}", ["jobs", "[1]+ Stopped (signal) sh"])
run_in_shell(r"fg{ret}", ["fg", "sh"])
type_and_wait(r"echo in{ret}", ["fg", "sh", "echo in", "in"])
type_and_wait(r"exit{ret}", ["fg", "sh", "echo in", "in", "exit"])
run_in_shell(r"jobs{ret}", ["jobs"])

# A shell with no job control in the middle: it stops with its command, as they
# are in the same group, and it goes on after it
cmd = "sh -c 'cat; echo after'"
job = 'sh -c "cat; echo after"'
cat = run_reader_in_shell(cmd)
type_and_wait(r"{ctrl-z}", cat + [f"^Z[1]+ Stopped {job}"])
run_in_shell(r"fg{ret}", ["fg", job], at_prompt=False)
type_and_wait(r"two{ret}", ["fg", job, "two", "two"], at_prompt=False)
type_and_wait(r"{ctrl-d}", ["fg", job, "two", "two", "after"])

job = "(cat; echo after)"
cat = run_reader_in_shell(job)
type_and_wait(r"{ctrl-z}", cat + [f"^Z[1]+ Stopped {job}"])
run_in_shell(r"jobs{ret}", ["jobs", f"[1]+ Stopped {job}"])
run_in_shell(r"fg{ret}", ["fg", job], at_prompt=False)
type_and_wait(r"{ctrl-c}", ["fg", job, "^C"])

end_job_control_test()
