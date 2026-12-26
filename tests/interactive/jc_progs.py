# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# Job control typed in the shell: the programs that do something about the stop,
# and the ones that change the terminal. The jobs are scripts of the shell. They
# don't use its command `read`, which has a test of its own: see sh_read.
REQUIRES = ["job_control"]
begin_job_control_test()

def write_script(text, name="w"):
    cmd = f"echo '{text}' > {name}"
    run_in_shell(cmd + r"{ret}", [cmd])

write_script("while :; do sleep 1; done", "loop")

# Ctrl+Z is ignored, by the shell of the script and by what it runs
write_script('trap "" TSTP; echo up; cat; echo end')
transcript = ["sh w", "up"]
run_in_shell(r"sh w{ret}", transcript, at_prompt=False)
type_and_wait(r"{ctrl-z}", transcript + ["^Z"], at_prompt=False)
transcript += ["^Zline", "line"]
type_and_wait(r"line{ret}", transcript, at_prompt=False)
type_and_wait(r"{ctrl-d}", transcript + ["end"])
run_in_shell(r"jobs{ret}", ["jobs"])

# It has a handler, and it goes on after that
write_script('trap "echo trap" TSTP; echo up; . ./loop')
transcript = ["sh w", "up"]
run_in_shell(r"sh w{ret}", transcript, at_prompt=False)
transcript += ["^Ztrap"]
type_and_wait(r"{ctrl-z}", transcript, at_prompt=False)
transcript += ["^Ztrap"]
type_and_wait(r"{ctrl-z}", transcript, at_prompt=False)
type_and_wait(r"{ctrl-c}", transcript + ["^C"])
run_in_shell(r"jobs{ret}", ["jobs"])

# A handler for SIGCONT: it runs after the stop
write_script('trap "echo trap" CONT; echo up; . ./loop')
run_in_shell(r"sh w{ret}", ["sh w", "up"], at_prompt=False)
type_and_wait(r"{ctrl-z}", ["sh w", "up", "^Z[1]+ Stopped sh w"])
run_in_shell(r"fg{ret}", ["fg", "sh w", "trap"], at_prompt=False)
type_and_wait(r"{ctrl-c}", ["fg", "sh w", "trap", "^C"])
run_in_shell(r"jobs{ret}", ["jobs"])

# The program turns off the echo, and it's stopped in the middle. The shell does
# not touch that: the keys are not on the screen, until the program ends.
write_script("stty -echo; echo up; cat; stty echo; echo end")
transcript = ["sh w", "up"]
run_in_shell(r"sh w{ret}", transcript, at_prompt=False)

transcript += ["[1]+ Stopped sh w"]
type_and_wait(r"{ctrl-z}", transcript)

transcript += ["hidden"]
type_and_wait(r"echo hidden{ret}", transcript)

transcript += ["sh w"]
type_and_wait(r"fg{ret}", transcript, at_prompt=False)

transcript += ["secret"]
type_and_wait(r"secret{ret}", transcript, at_prompt=False)
type_and_wait(r"{ctrl-d}", transcript + ["end"])
run_in_shell(r"echo seen; rm w loop{ret}", ["echo seen; rm w loop", "seen"])

end_job_control_test()
