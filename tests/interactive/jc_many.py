# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# Job control typed in the shell: more than one job, and their names. `sleep` is
# a command of the shell itself: here it's a job because of the `&`.
REQUIRES = ["job_control"]
begin_job_control_test()

run_in_shell(r"sleep 101 & sleep 102 & sleep 103 &{ret}", [
    "sleep 101 & sleep 102 & sleep 103 &",
])
run_in_shell(r"jobs{ret}", [
    "jobs",
    "[3]+ Running sleep 103",
    "[2]- Running sleep 102",
    "[1] Running sleep 101",
])
run_in_shell(r"jobs %1; jobs %+; jobs %-; jobs %%; jobs %?102{ret}", [
    "jobs %1; jobs %+; jobs %-; jobs %%; jobs %?102",
    "[1] Running sleep 101",
    "[3]+ Running sleep 103",
    "[2]- Running sleep 102",
    "[3]+ Running sleep 103",
    "[2]- Running sleep 102",
])

# The last one that was stopped becomes the current one: `%+`
run_in_shell(r"fg %2{ret}", ["fg %2", "sleep 102"], at_prompt=False)
type_and_wait(r"{ctrl-z}", ["fg %2", "sleep 102", "^Z[2]+ Stopped sleep 102"])
run_in_shell(r"jobs{ret}", [
    "jobs",
    "[2]+ Stopped sleep 102",
    "[3]- Running sleep 103",
    "[1] Running sleep 101",
])
run_in_shell(r"bg %2{ret}", ["bg %2", "[2] sleep 102"])

run_in_shell(r"kill %3{ret}", [
    "kill %3",
    "[3]- Terminated sleep 103",
], job_notice=True)
run_in_shell(r"jobs{ret}", [
    "jobs",
    "[2]+ Running sleep 102",
    "[1]- Running sleep 101",
])
run_in_shell(r"fg %?101{ret}", ["fg %?101", "sleep 101"], at_prompt=False)
type_and_wait(r"{ctrl-c}", ["fg %?101", "sleep 101", "^C"])

# The stop signals, each with its name
run_in_shell(r"kill -STOP %2{ret}", [
    "kill -STOP %2",
    "[2]+ Stopped (signal) sleep 102",
], job_notice=True)
run_in_shell(r"bg{ret}", ["bg", "[2] sleep 102"])
run_in_shell(r"kill -TSTP %2{ret}", [
    "kill -TSTP %2",
    "[2]+ Stopped sleep 102",
], job_notice=True)
run_in_shell(r"bg{ret}", ["bg", "[2] sleep 102"])
run_in_shell(r"kill -TTIN %2{ret}", [
    "kill -TTIN %2",
    "[2]+ Stopped (tty input) sleep 102",
], job_notice=True)

# SIGTERM waits until the job goes on
run_in_shell(r"kill %2; jobs{ret}", [
    "kill %2; jobs",
    "[2]+ Stopped (tty input) sleep 102",
])
run_in_shell(r"kill -CONT %2{ret}", [
    "kill -CONT %2",
    "[2]+ Terminated sleep 102",
], job_notice=True)
run_in_shell(r"jobs{ret}", ["jobs"])

# How a job ends, and wait
run_in_shell(r"sh -c 'exit 3' &{ret}", [
    "sh -c 'exit 3' &",
    '[1]+ Done(3) sh -c "exit 3"',
], job_notice=True)
run_in_shell(r"sleep 1 & sleep 1 & wait; echo ok{ret}", [
    "sleep 1 & sleep 1 & wait; echo ok",
    "ok",
    "[2]+ Done sleep 1",
    "[1]+ Done sleep 1",
])

# Ctrl+C ends `wait`, and not the job
run_in_shell(r"sleep 100 &{ret}", ["sleep 100 &"])
run_in_shell(r"wait %1{ret}", ["wait %1"], at_prompt=False)
type_and_wait(r"{ctrl-c}", ["wait %1", "^C"])
run_in_shell(r"jobs{ret}", ["jobs", "[1]+ Running sleep 100"])
run_in_shell(r"kill %1{ret}", [
    "kill %1",
    "[1]+ Terminated sleep 100",
], job_notice=True)

end_job_control_test()
