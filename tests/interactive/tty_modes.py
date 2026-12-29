# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# The modes of the terminal, as they show up on the screen. The unit tests of
# the console check all the cases, but not the framebuffer, nor a shell that
# goes on after a program that has used them.
send_string_to_vm(r"{alt-f1}")
wait_for_shell_prompt()

# What a program writes in some rows of the screen, and what they show then. The
# last one changes the tab stops: a reset puts them back.
cases = [

    # The saved cursor: ESC 7 and ESC 8
    (r"one\0337\033[2;5Htwo\0338 three", ["one three", "    two"]),

    # The insert mode
    (r"abcd\r\033[4hXY\033[4l12",        ["XY12cd"]),

    # No autowrap: the characters after the last column take its place
    (r"\033[?7l%090d\033[?7h",           ["0" * 79 + "7"]),

    # The graphics charset, for the characters that it does not have
    (r"\033(0AB12\033(B",                ["AB12"]),

    # The tab stops: just the one at column 5, and then the end of the row
    (r"\033[3g\033[6;5H\033H\r\tx\ty",   ["    x" + " " * 74 + "y"]),
]

text, expected = "", []

for seqs, rows in cases:
    text += rf"\033[{len(expected) + 1};1H{seqs}"
    expected += rows

# `cat` keeps the prompt away, and the cursor is far from the text
send_string_to_vm(rf"clear; printf '{text}\033[9;1H' 7; cat{{ret}}")
wait_for_screen("\n".join(expected),
                lambda t, exp=expected: screen_rows(t)[:len(exp)] == exp)
send_string_to_vm(r"{ctrl-c}")
wait_for_shell_prompt()
send_string_to_vm(r"printf '\033c'{ret}")
wait_for_shell_prompt()

# That reset is only for the terminal, and not for how the keyboard is read. The
# line that is typed before it is still there for `read`, and ECHO is still off:
# on the screen there is just what the shell writes.
def check_rows(expected):
    return lambda t: [ row for row in screen_rows(t) if row ] == expected

send_string_to_vm(r"stty -echo; sleep 2; printf '\033c'; read x; "
                  r"stty echo; echo got $x{ret}")
send_string_to_vm(r"abc{ret}")
wait_for_screen("just the line that was typed before the reset",
                check_rows(["got abc", "root@tilck:/#"]))

# The program with that name does it for both, with `stty sane` after ESC c
send_string_to_vm(r"stty raw -echo{ret}")
send_string_to_vm(r"reset{ret}")
wait_for_screen("just the prompt", check_rows(["root@tilck:/#"]))
send_string_to_vm(r"cat{ret}")
send_string_to_vm(r"xyz{ret}")
wait_for_screen("the echo of a line, and the line",
                check_rows(["root@tilck:/# cat", "xyz", "xyz"]))
send_string_to_vm(r"{ctrl-c}")
wait_for_shell_prompt()

# The alternate screen: whatever scrolls there, the main one comes back as it
# was, and its history too. BusyBox's vi uses that screen.
numbers = [ str(i) for i in range(1, 61) ]

programs = [
    r"printf '\033[?1049h'; seq 500; printf '\033[?1049l'",
    r"seq 500 > /tmp/n; vi /tmp/n",
]

for cmd in programs:

    send_string_to_vm(r"printf '\033[H\033[3J'; seq 60{ret}")
    wait_for_text("|60")
    wait_for_shell_prompt()
    send_string_to_vm(cmd + r"{ret}")

    if "vi" in cmd:
        wait_for_text("/tmp/n 1/500")
        send_string_to_vm(r"G")
        wait_for_text("/tmp/n 500/500")
        send_string_to_vm(r":q{ret}")

    def check_main(t, exp=numbers, cmd=cmd):
        rows = [ row for row in screen_rows(t) if row ]
        n = len(rows) - 2
        return rows[-2].endswith(cmd) and rows[:n] == exp[-n:]

    wait_for_screen("the main screen, with the numbers up to 60", check_main)

    # The history, from the first number on
    send_string_to_vm(r"{shift-pgup}" * 12)
    wait_for_screen("the numbers from 1 on",
                    lambda t, exp=numbers: screen_rows(t)[:20] == exp[:20])
    send_string_to_vm(r"{ret}")
    wait_for_shell_prompt()

send_string_to_vm(r"{ctrl-l}")
wait_for_shell_prompt()
