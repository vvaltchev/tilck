# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# The editing of a line in canonical mode, as in tty_edit, in the places where
# only the terminal can know what the echo of a character has done: a tab near
# the end of a row, after it, and on the last row of the screen, a character
# with no cell of its own, a backspace that is echoed as it is.
SHELL = "root@tilck:/# "

# The rows of a text. After it, or on the cell number `cur`, is the cursor:
# when the last row is full, it's still on the last cell. That cell looks empty.
def rows_of(text, cur=None, cols=80):

    cur = len(text) if cur is None else cur
    cur = min(cur, max((len(text) - 1) // cols + 1, 1) * cols - 1)
    text = text.ljust(cur + 1)
    text = text[:cur] + " " + text[cur + 1:]
    return [ text[i:i + cols].rstrip() for i in range(0, len(text), cols) ]

# The last rows on the screen, after the one with `above`, are the expected ones
def wait_for_rows(what, above, expected):

    def check(t):
        rows = screen_rows(t)
        first = max(i for i, r in enumerate([above] + rows) if r == above)
        rest = rows[first:]
        return rest == expected + [""] * (len(rest) - len(expected))

    wait_for_screen(f"{what}:\n" + "\n".join(expected), check)

back = r"{backspace}"
x79 = "x" * 79
x75 = "x" * 75

# For each command: what comes before `cat`, and the keys with the line as the
# user sees it after them. It's None when there is a tab before the cursor. When
# there is a number, it's the cell where the cursor is.
tests = [

    # A tab that ends in the last column, then one after a full row, and then
    # one in the row after that
    ("", [
        (x75 + r"{tab}",               None),
        ("a" + back + "b" + back * 2,  x75),
        (r"{tab}{tab}c" + back * 3,    x75),
        ("12345" + r"{tab}{tab}",      x75 + "12345"),
        (back * 2 + "67",              x75 + "1234567"),
        (r"{tab}8" + back * 2,         x75 + "1234567"),
        (r"{tab}{ctrl-a}{tab}9",       None),
        (r"{ctrl-w}" + back * 4,       x75 + "123456"),
        (back * 2 + "Z",               x75 + "1234Z"),
        (r"{ctrl-u}ok",                "ok"),
    ]),

    # The same on the last row, where the line scrolls the screen
    ("seq 40; ", [
        (x75 + "1234567",              x75 + "1234567"),
        (r"{tab}8" + back * 2,         x75 + "1234567"),
        (r"{tab}{ctrl-a}" + back * 3,  x75 + "123456"),
        (r"{ctrl-u}",                  ""),
        (x75 + r"{tab}a" + back * 2,   x75),
        (r"{ctrl-u}ok",                "ok"),
    ]),

    # Without the autowrap, what comes after the last column goes over it
    (r"printf '\033[?7l'; ", [
        (x79 + "yzw",                  x79 + "w"),
        (back * 2,                     x79 + "w"),
        (back * 2,                     x79[1:]),
        ("k",                          x79[1:] + "k"),
        (r"{ctrl-u}ok",                "ok"),
    ]),

    # Without ECHOCTL, a backspace moves the cursor, and its erase moves it back
    ("stty -echoctl; ", [
        ("abc",                        "abc"),
        (r"{ctrl-h}{ctrl-h}",          ("abc", 1)),
        (back,                         ("abc", 2)),
        (back,                         "abc"),
        (r"{ctrl-h}" + back * 5,       ""),
        ("ok",                         "ok"),
    ]),
]

send_string_to_vm(r"{alt-f1}")
wait_for_shell_prompt()

for before, steps in tests:

    cmd = before + "cat"
    above = "40" if "seq" in cmd else (SHELL + cmd).rstrip()

    send_string_to_vm(r"{ctrl-l}" + cmd + r"{ret}")
    wait_for_rows(f"the start of `{cmd}`", above, [""])

    for keys, line in steps:

        send_string_to_vm(keys)

        if line is not None:
            text, cur = line if isinstance(line, tuple) else (line, None)
            wait_for_rows(f"after {keys}", above, rows_of(text, cur))

    send_string_to_vm(r"{ret}")
    wait_for_rows(f"the output of `{cmd}`", above, ["ok", "ok", ""])
    send_string_to_vm(r"{ctrl-c}")
    wait_for_shell_prompt()
    send_string_to_vm(r"printf '\033[?7h'; stty echoctl{ret}")
    wait_for_shell_prompt()

send_string_to_vm(r"{ctrl-l}")
wait_for_shell_prompt()
