# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# Job control typed in the shell: what does not work, as on Linux.
REQUIRES = ["job_control"]
begin_job_control_test()

run_in_shell(r"fg; bg{ret}", [
    "fg; bg",
    "<sh>: fg: No current job",
    "<sh>: bg: No current job",
])
run_in_shell(r"fg %9; kill %9; wait %9; echo $?{ret}", [
    "fg %9; kill %9; wait %9; echo $?",
    "<sh>: fg: %9: no such job",
    "<sh>: kill: %9: no such job",
    "<sh>: wait: %9: no such job",
    "2",
])
run_in_shell(r"sleep 100 & bg %1; jobs{ret}", [
    "sleep 100 & bg %1; jobs",
    "[1] sleep 100",
    "[1]+ Running sleep 100",
])
run_in_shell(r"fg 'sleep 100'; %1{ret}", [
    "fg 'sleep 100'; %1",
    "<sh>: fg: sleep 100: no such job",
    "<sh>: %1: not found",
])
run_in_shell(r"kill %1{ret}", [
    "kill %1",
    "[1]+ Terminated sleep 100",
], job_notice=True)

# A command that the shell runs by itself is not a job: `sleep` is one of them.
# The shell ignores Ctrl+Z, while Ctrl+C ends the command.
run_in_shell(r"sleep 2; echo end{ret}", ["sleep 2; echo end"], at_prompt=False)
type_and_wait(r"{ctrl-z}", ["sleep 2; echo end", "^Zend"])
run_in_shell(r"jobs{ret}", ["jobs"])
run_in_shell(r"sleep 100{ret}", ["sleep 100"], at_prompt=False)
type_and_wait(r"{ctrl-c}echo $?{ret}", ["sleep 100", "^C", "echo $?", "130"])

# Without job control, all the commands are in the group of the shell, that is
# orphaned: Ctrl+Z stops nobody
run_in_shell(r"set +m{ret}", ["set +m"])
run_reader_in_shell(r"cat")
type_and_wait(r"{ctrl-z}", ["cat", "one", "one", "^Z"], at_prompt=False)
type_and_wait(r"two{ret}", [
    "cat",
    "one",
    "one",
    "^Ztwo",
    "two",
], at_prompt=False)
type_and_wait(r"{ctrl-c}", ["cat", "one", "one", "^Ztwo", "two", "^C"])

# And when it's back, everything is as before
run_in_shell(r"set -m{ret}", ["set -m"])
cat = run_reader_in_shell(r"cat")
type_and_wait(r"{ctrl-z}", cat + ["^Z[1]+ Stopped cat"])
run_in_shell(r"fg{ret}", ["fg", "cat"], at_prompt=False)
type_and_wait(r"{ctrl-d}", ["fg", "cat"])

end_job_control_test()
