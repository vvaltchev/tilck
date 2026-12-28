# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# The escape sequences that move whole rows, as they show up on the screen. The
# unit tests of the console check all the cases, but not the framebuffer: here,
# the rows move under the cursor, which then goes away and shows what is there.
# Each word begins with a different letter, to tell which row that cell is of.
send_string_to_vm(r"{alt-f1}")
wait_for_shell_prompt()

text = r"alpha\nbravo\ncharlie\ndelta\necho\nfoxtrot"

# With the whole screen as the scroll region, and with the rows from the second
# to the fourth, where the count is greater than them
all_rows, three_rows = r"\033[r", r"\033[2;4r"
cases = [
    (all_rows,   "M",   ["alpha", "bravo", "delta", "echo", "foxtrot", ""]),
    (all_rows,   "L",   ["alpha", "bravo", "", "charlie", "delta", "echo"]),
    (all_rows,   "S",   ["bravo", "charlie", "delta", "echo", "foxtrot", ""]),
    (all_rows,   "T",   ["", "alpha", "bravo", "charlie", "delta", "echo"]),
    (three_rows, "99M", ["alpha", "bravo", "", "", "echo", "foxtrot"]),
    (three_rows, "99L", ["alpha", "bravo", "", "", "echo", "foxtrot"]),
    (three_rows, "99S", ["alpha", "", "", "", "echo", "foxtrot"]),
    (three_rows, "99T", ["alpha", "", "", "", "echo", "foxtrot"]),

    # From the first of the three rows, ESC M moves them down
    (three_rows, r"2H\033M",
     ["alpha", "", "bravo", "charlie", "echo", "foxtrot"]),
]

for region, seq, expected in cases:

    # The cursor is on "charlie", and then below all of the text. There, `cat`
    # keeps the prompt away.
    send_string_to_vm(
        rf"clear; printf '{text}{region}\033[3;1H\033[{seq}\033[r\033[9;1H'; "
        r"cat{ret}"
    )
    wait_for_screen(f"{expected}, at the top",
                    lambda t, exp=expected: screen_rows(t)[:6] == exp)
    send_string_to_vm(r"{ctrl-c}")
    wait_for_shell_prompt()

# Without the screen and the history there is just the new prompt, also after
# trying to scroll back
send_string_to_vm(r"for i in `seq 60`; do echo $i; done; printf '\033[3J'{ret}")
wait_for_shell_prompt()
send_string_to_vm(r"{shift-pgup}{shift-pgup}")
time.sleep(0.5)
wait_for_screen("just the prompt",
                lambda t: "".join(screen_rows(t)) == "root@tilck:/#")

# After a reset, there is nothing left of a scroll region, a hidden cursor and
# the reverse video: the shell writes its prompt on an empty screen
send_string_to_vm(r"printf 'text\033[2;4r\033[?25l\033[7m\033c'{ret}")
wait_for_screen("just the prompt",
                lambda t: "".join(screen_rows(t)) == "root@tilck:/#")

# More parameters than the ones that a sequence can have
send_string_to_vm(r"{ctrl-l}printf '\033[" + ";" * 50 + r"mok\n'{ret}")
wait_for_screen("ok", lambda t: "ok" in screen_rows(t))
wait_for_shell_prompt()

# A row full of text, and then a tab, an erase and one more character
send_string_to_vm(r"{ctrl-l}printf '%080d\t\177y\n' 0{ret}")
wait_for_screen("79 zeros and a y",
                lambda t: "0" * 79 + "y" in screen_rows(t))
wait_for_shell_prompt()
send_string_to_vm(r"{ctrl-l}")
wait_for_shell_prompt()
