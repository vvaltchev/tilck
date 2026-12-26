# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# Job control typed in the shell: the `vi` of BusyBox. It's built without the
# code that handles the stop, so it's just stopped, with its screen and with its
# settings of the terminal: a newline does not go back to the first column. When
# it's continued, it draws nothing until Ctrl+L.
REQUIRES = ["job_control"]
begin_job_control_test()

def vi_is_on_screen(t):
    rows = screen_rows(t)
    return rows[0] == " first line" and rows[-1] == "- f 1/1 100%"

def shell_is_over_vi(t):

    rows = screen_rows(t)
    return (
        re.fullmatch(r"\[1\]\+ +Stopped +vi f", rows[0]) and
        re.fullmatch(r"~ +root@tilck:/tmp#", rows[1]) and
        rows[2] == "~" and
        rows[-1] == "- f 1/1 100%"
    )

# The line begins with a space, as the character under the cursor is not in the
# text of a screenshot
run_in_shell(r"echo ' first line' > f{ret}", ["echo ' first line' > f"])
send_string_to_vm(r"{ctrl-l}vi f{ret}")
wait_for_screen("the screen of vi", vi_is_on_screen)

send_string_to_vm(r"{ctrl-z}")
wait_for_screen("the shell's prompt over the screen of vi", shell_is_over_vi)

send_string_to_vm(r"fg{ret}")
wait_for_screen("the answer of `fg`",
                lambda t: re.fullmatch(r"~ +vi f", screen_rows(t)[2]))

send_string_to_vm(r"{ctrl-l}")
wait_for_screen("the screen of vi, again", vi_is_on_screen)

send_string_to_vm(r":q{ret}")
wait_for_shell_prompt()

# The terminal is in order
run_in_shell(r"cat f; rm f{ret}", ["cat f; rm f", "first line"])
end_job_control_test()
