# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# Keys that are typed while a program writes: the echo of a key is drawn between
# two units of a write, that are of 80 bytes at most. Here, that limit is in the
# middle of the second escape sequence of each write. The echo must not go
# there: the sequence would be broken, and the rest of it would be on the screen
# as text. It goes before the sequence, right after the zeros. The cursor is not
# shown, or there would never be two screens that are the same.
def check_first_row(regex):
    return lambda t: re.fullmatch(regex, screen_rows(t)[0])

send_string_to_vm(r"{alt-f1}")
wait_for_shell_prompt()
send_string_to_vm(r"clear; printf '\033[?25l'; x=`printf %070d 0`; "
                  r"while true; do printf '\033[1;1H'$x'\033[10;1H'; done{ret}")

# There can be more than one echo, when some keys are handled together
wait_for_screen("the zeros", check_first_row("0{70}"))
wait_for_screen("the zeros, and echoes after them", check_first_row("0{70}k+"),
                keys="k" * 20)

# Many more keys, and then there can be only echoes after the zeros. The one of
# Ctrl+C can be there too.
send_string_to_vm("k" * 100)
send_string_to_vm(r"{ctrl-c}")
wait_for_shell_prompt()
wait_for_screen("the zeros, and just echoes after them",
                check_first_row(r"0{70}[k^C]+"))

send_string_to_vm(r"printf '\033[?25h'; clear{ret}")
wait_for_shell_prompt()
