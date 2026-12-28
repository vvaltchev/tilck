# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# The cell of the screen under the cursor. The framebuffer console keeps a copy
# of the pixels that the cursor covers, and puts them back when the cursor
# blinks, moves or gets hidden. When the screen changes under the cursor, that
# copy must change as well, or what was there before comes back.
#
# In this build the cursor does not blink: hiding it or moving it away shows the
# same cell that a blink would show.
send_string_to_vm(r"{alt-f1}")
wait_for_shell_prompt()

# The user scrolls back, to rows that have some text at the cursor's position
text = "12345678901234567890"
send_string_to_vm(f"for i in `seq 60`; do echo {text}; done" + r"{ret}")
wait_for_shell_prompt()
send_string_to_vm(r"{shift-pgup}")
wait_for_screen(f"{text} on the last row",
                lambda t, text=text: screen_rows(t)[-1] == text)
send_string_to_vm(r"{shift-pgdn}")
wait_for_shell_prompt()

# A line written from the cursor's position on the last row: its newline scrolls
# the screen and leaves the cursor on an empty row. The shell does just that for
# `fg`, when it writes the job's name. Here, `cat` keeps the prompt away.
send_string_to_vm(r"echo hello; printf '\033[?25l'; cat{ret}")
wait_for_screen("hello, and then an empty row, at the bottom",
                lambda t: screen_rows(t)[-2:] == ["hello", ""])
send_string_to_vm(r"{ctrl-c}")
wait_for_shell_prompt()
send_string_to_vm(r"printf '\033[?25h'{ret}")
wait_for_shell_prompt()

# A program scrolls the text under the cursor and then moves the cursor away
send_string_to_vm(r"clear; printf 'one\ntwo\nthree\nfour\nfive\n"
                  r"\033[3;1H\033[S\033[9;1H'; cat{ret}")
wait_for_screen("two, three, four and five, at the top",
                lambda t: (screen_rows(t)[:5] ==
                           ["two", "three", "four", "five", ""]))
send_string_to_vm(r"{ctrl-c}")
wait_for_shell_prompt()

# After a full row the cursor is still on the last column, over the last of the
# 80 zeros
send_string_to_vm(r"clear; printf '%080d' 0; cat{ret}")
wait_for_screen("79 zeros and the cursor",
                lambda t: screen_rows(t)[0] == "0" * 79)
send_string_to_vm(r"{ctrl-c}")
wait_for_shell_prompt()
send_string_to_vm(r"{ctrl-l}")
wait_for_shell_prompt()
