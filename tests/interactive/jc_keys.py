# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# Job control typed in the shell: the keys that send a signal, to a job and at
# the prompt. After each of them, the shell has to work as before.
REQUIRES = ["job_control"]
begin_job_control_test()

cat = run_reader_in_shell(r"cat")
type_and_wait(r"{ctrl-c}echo $?{ret}", cat + ["^C", "echo $?", "130"])

run_reader_in_shell(r"cat")
type_and_wait(r"{ctrl-backslash}echo $?{ret}", cat + [
    r"^\Quit",
    "echo $?",
    "131",
])

# At the prompt, with nothing typed and with half a line
run_in_shell(r"{ctrl-c}", ["^C"])
type_and_wait(r"echo ok{ret}", ["^C", "echo ok", "ok"])
run_in_shell(r"echo half{ctrl-c}", ["echo half^C"])
type_and_wait(r"echo ok{ret}", ["echo half^C", "echo ok", "ok"])

# There, these two do nothing
run_in_shell(r"{ctrl-z}{ctrl-backslash}echo ok{ret}", ["echo ok", "ok"])
run_in_shell(r"echo one{ctrl-z}two{ret}", ["echo onetwo", "onetwo"])

# Ctrl+C on a job ends the loop that runs it
cmd = "while true; do cat; done"
loop = run_reader_in_shell(cmd)
type_and_wait(r"{ctrl-c}", loop + ["^C"])
type_and_wait(r"echo ok{ret}", loop + ["^C", "echo ok", "ok"])

# Ctrl+Z does not: the shell goes on with the next command
cmd = "for i in 1 2; do cat; done"
loop = run_reader_in_shell(cmd)
type_and_wait(r"{ctrl-z}", loop + ["^Z"], at_prompt=False)
type_and_wait(r"two{ret}", loop + ["^Ztwo", "two"], at_prompt=False)
type_and_wait(r"{ctrl-z}", loop + [
    "^Ztwo",
    "two",
    "^Z[2]+ Stopped cat",
    "[1]- Stopped cat",
])
run_in_shell(r"fg{ret}", ["fg", "cat"], at_prompt=False)
type_and_wait(r"{ctrl-c}", ["fg", "cat", "^C"])
run_in_shell(r"fg{ret}", ["fg", "cat"], at_prompt=False)
type_and_wait(r"{ctrl-c}", ["fg", "cat", "^C"])

# In a list, a job that stops has not succeeded
cmd = "cat && echo yes || echo no"
and_or = run_reader_in_shell(cmd)
type_and_wait(r"{ctrl-z}", and_or + ["^Zno", "[1]+ Stopped cat"])
run_in_shell(r"fg{ret}", ["fg", "cat"], at_prompt=False)
type_and_wait(r"{ctrl-d}", ["fg", "cat"])

status = run_reader_in_shell(r"cat; echo $?")
type_and_wait(r"{ctrl-z}", status + ["^Z148", "[1]+ Stopped cat"])

# And after all of that, a job still stops and goes on
run_in_shell(r"fg{ret}", ["fg", "cat"], at_prompt=False)
type_and_wait(r"two{ret}", ["fg", "cat", "two", "two"], at_prompt=False)
type_and_wait(r"{ctrl-z}", [
    "fg",
    "cat",
    "two",
    "two",
    "^Z[1]+ Stopped cat",
])
run_in_shell(r"fg{ret}", ["fg", "cat"], at_prompt=False)
type_and_wait(r"{ctrl-d}", ["fg", "cat"])

end_job_control_test()
