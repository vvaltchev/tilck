# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# Job control typed in the shell: vim. It handles Ctrl+Z: it gives the terminal
# back as it was, it stops itself with its whole group (/usr/bin/vim is a script
# that runs it), and it draws its screen again when it's continued.
REQUIRES = ["job_control"]
begin_job_control_test()
just_run_vim_and_exit()

send_string_to_vm(r"{ctrl-l}vim /usr/lib/vim/samples/numbers.txt{ret}")
wait_for_screen("the file in vim",
                lambda t: re.search(r" 1,1 +\S+$", screen_rows(t)[-1]))

# Ctrl+L in vim clears the message of the last command from the last row
send_string_to_vm(r"{esc}:29{ret}{ctrl-l}")
screen = wait_for_screen(
    "line 29, with no message",
    lambda t: re.fullmatch(r" +29,1 +\S+", screen_rows(t)[-1])
)

for i in range(2):

    send_string_to_vm(r"{ctrl-z}")
    wait_for_shell_prompt()
    run_in_shell(r"jobs{ret}", [
        "jobs",
        "[1]+ Stopped vim /usr/lib/vim/samples/numbers.txt",
    ])

    send_string_to_vm(r"fg{ret}")
    wait_for_screen("the screen of vim, as it was",
                    lambda t, screen=screen: t == screen)

# It reads the keys, and it ends as usual
send_string_to_vm(r"{esc}:3{ret}")
wait_for_screen("line 3", lambda t: re.search(r"3,1 ", screen_rows(t)[-1]))
send_string_to_vm(r"{esc}:q{ret}")
wait_for_shell_prompt()

run_in_shell(r"echo ok{ret}", ["echo ok", "ok"])
end_job_control_test()
