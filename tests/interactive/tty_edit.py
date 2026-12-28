# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# The editing of a line by the terminal, in canonical mode: `cat` and `read` get
# nothing until the end of the line. After each step, the screen must show the
# line as it is by then, after the prompt that the program wrote, and the rest
# of the screen as it was. At the end, the program must get the same line.
#
# The unit tests check the same things, but not with a program that reads while
# the line is typed, as here.
SHELL = "root@tilck:/# "

# The rows of a text. After it, there is the cursor: when the last row is full,
# it's still on the last cell, and that cell looks like an empty one.
def rows_of(text, cursor=False, cols=80):

    rows = [ text[i:i + cols] for i in range(0, max(len(text), 1), cols) ]

    if cursor and len(rows[-1]) == cols:
        rows[-1] = rows[-1][:-1]

    return [ row.rstrip() for row in rows ]

# Wait until the screen has the rows in `expected`, from the first one on, and
# nothing else, unless `more` is True
def wait_for_rows(what, expected, more=False):

    text = "\n".join(expected)

    def check(t):
        rows = screen_rows(t)
        rest = rows[len(expected):]
        return rows[:len(expected)] == expected and (more or not any(rest))

    wait_for_screen(f"{what}:\n{text}", check)

back = r"{backspace}"
x79 = "x" * 79

# Some keys, and the line as it has to be after them. It's None where there is a
# tab in it, as its width depends on the prompt too.
lines = [

    # Characters, and then more erases than them: never what is before the line
    [
        ("abc",                  "abc"),
        (back + "d",             "abd"),
        (back * 6,               ""),
        ("ok",                   "ok"),
    ],

    # Control characters, two cells each, and tabs
    [
        (r"a{ctrl-a}",           "a^A"),
        (back,                   "a"),
        (r"b{up}",               "ab^[[A"),
        (back * 3 + "c",         "abc"),
    ],
    [
        (r"ab{tab}" + back,      "ab"),
        (r"c{tab}{tab}" + back,  "abc"),
        (back + "d",             "abcd"),
    ],

    # The last word, and the whole line
    [
        (r"one two  {ctrl-w}",   "one"),
        (r"3{tab}{ctrl-a}4",     None),
        (r"{ctrl-w}{ctrl-w}5",   "one 5"),
        (r"{tab}{ctrl-a}",       None),
        (r"{ctrl-u}{ctrl-u}",    ""),
        (r"{ctrl-w}ok",          "ok"),
    ],
]

# A full row: a tab has no cells there, and its erase takes nothing away. After
# it, the line goes on, and then comes back from the next row.
long_line = [
    (x79 + "y",                  x79 + "y"),
    (r"{tab}{tab}",              x79 + "y"),
    (back * 2,                   x79 + "y"),
    (back + "z",                 x79 + "z"),
    ("0123456789",               x79 + "z0123456789"),
    (back * 12 + "z",            x79[1:] + "z"),
    (r"{ctrl-u}ok",              "ok"),
]

# A command, the prompt that it writes, the text around the line in its output
cat = ("cat", "", "", "")
read = ("printf 'name: '; read n; echo \"<$n>\"", "name: ", "<", ">")

send_string_to_vm(r"{alt-f1}")
wait_for_shell_prompt()

for cmd, prompt, begin, end in [cat, read]:

    for steps in lines + [long_line] if cmd == "cat" else lines:

        rows = rows_of(SHELL + cmd)
        send_string_to_vm(r"{ctrl-l}" + cmd + r"{ret}")
        wait_for_rows(f"the start of `{cmd}`", rows + rows_of(prompt, True))

        for keys, line in steps:

            send_string_to_vm(keys)

            if line is not None:
                wait_for_rows(f"after {keys}",
                              rows + rows_of(prompt + line, True))

        rows += rows_of(prompt + line) + rows_of(begin + line + end)
        send_string_to_vm(r"{ret}")
        wait_for_rows(f"the output of `{cmd}`", rows, more=True)
        send_string_to_vm(r"{ctrl-c}")
        wait_for_shell_prompt()

send_string_to_vm(r"{ctrl-l}")
wait_for_shell_prompt()
