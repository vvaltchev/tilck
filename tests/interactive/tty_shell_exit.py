# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# Job control typed in the shell: the end of a shell that has jobs. After that,
# init runs another shell on the same terminal.
#
# NOTE: this test is not a jc_* one because it has to run after `tracing`, that
# looks for the first shell of the terminal at its place in a list of processes.
REQUIRES = ["job_control"]
begin_job_control_test()

# The pid of the only job, as the shell gives it
def get_job_pid():
    t = run_in_shell(r"jobs -p{ret}", ["jobs -p", "<pid>"])
    return shell_transcript(t)[1]

# Waits for the next shell. If it has the terminal, its prompt comes after Enter
def go_to_next_shell():
    wait_for_text("Press ENTER to run the shell")
    send_string_to_vm(r"{ret}")
    wait_for_shell_prompt()

# With a stopped job, the first time the shell just says so. The job is killed
# by the SIGHUP that it gets when the shell exits, because nobody is left who
# could continue it.
cat = run_reader_in_shell(r"cat")
type_and_wait(r"{ctrl-z}", cat + ["^Z[1]+ Stopped cat"])
pid = get_job_pid()
run_in_shell(r"exit{ret}", ["exit", "You have stopped jobs."])

# Another command in the middle, and it says that again
run_in_shell(r"echo ok{ret}", ["echo ok", "ok"])
run_in_shell(r"exit{ret}", ["exit", "You have stopped jobs."])
send_string_to_vm(r"exit{ret}")
go_to_next_shell()

run_in_shell(rf"kill -0 {pid} 2>/dev/null; echo $?" + r"{ret}",
             [f"kill -0 {pid} 2>/dev/null; echo $?", "1"])
run_in_shell(r"jobs{ret}", ["jobs"])

# The new shell has job control too
run_in_shell(r"cd /tmp{ret}", ["cd /tmp"])
run_reader_in_shell(r"cat")
type_and_wait(r"{ctrl-z}", cat + ["^Z[1]+ Stopped cat"])
run_in_shell(r"fg{ret}", ["fg", "cat"], at_prompt=False)
type_and_wait(r"{ctrl-c}", ["fg", "cat", "^C"])

# A job that runs in the background gets nothing, and goes on
run_in_shell(r"sleep 1000 &{ret}", ["sleep 1000 &"])
pid = get_job_pid()
send_string_to_vm(r"exit{ret}")
go_to_next_shell()

run_in_shell(rf"kill -0 {pid}; echo $?" + r"{ret}",
             [f"kill -0 {pid}; echo $?", "0"])
run_in_shell(rf"kill {pid}" + r"{ret}", [f"kill {pid}"])

end_job_control_test()
