# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, runs in the same global
# context as its runner (run_serial_test).

# The editing of a line by the terminal, in canonical mode. `cat` gets nothing
# until the end of the line. Up to there, what comes back is the echo of what is
# typed, and what undoes it: on a serial line that's just bytes. A line begins
# in the first column, as the terminal has to know in order to erase a tab.
ERASE = b"\x7f"
WERASE = b"\x17"
KILL = b"\x15"

CELL = b"\b \b"                         # the erase of a cell
LAST_CELL = b"\033[80G\033[K"           # the same, for the last one of a row

# Some keys and what comes back for them, and then the line that `cat` gets
lines = [

    # Characters, and then more erases than them
    ([
        (b"abc",                     b"abc"),
        (ERASE + b"d",               CELL + b"d"),
        (ERASE * 6,                  CELL * 3),
        (b"ok",                      b"ok"),
    ], b"ok"),

    # Control characters, two cells each
    ([
        (b"a\x01",                   b"a^A"),
        (ERASE,                      CELL * 2),
        (b"b\033[A",                 b"b^[[A"),
        (ERASE * 3 + b"c",           CELL * 4 + b"c"),
    ], b"abc"),

    # Tabs: up to the next column that is a multiple of 8
    ([
        (b"ab\t",                    b"ab\t"),
        (ERASE,                      b"\b" * 6),
        (b"c\t\t",                   b"c\t\t"),
        (ERASE * 2 + b"d",           b"\b" * 8 + b"\b" * 5 + b"d"),
    ], b"abcd"),

    # The last word, and the whole line
    ([
        (b"one two  " + WERASE,      b"one two  " + CELL * 5),
        (b"3\t\x01" b"4" + WERASE,   b"3\t^A4" + CELL * 3),
        (WERASE + b"5",              b"\b" * 3 + CELL + b"5"),
    ], b"one 5"),
    ([
        (b"one\t\x01",               b"one\t^A"),
        (KILL,                       CELL * 2 + b"\b" * 5 + CELL * 3),
        (KILL + WERASE + ERASE,      b""),
        (b"ok",                      b"ok"),
    ], b"ok"),

    # A full row, and a line that goes on after it. The bytes for KILL are what
    # we send, not what is right on any terminal: with 80 columns, a backspace
    # does not go back to the row above. See the top of serial_term.c.
    ([
        (b"x" * 79 + b"y",           b"x" * 79 + b"y"),
        (ERASE + b"z",               LAST_CELL + b"z"),
        (b"0123456789",              b"0123456789"),
        (ERASE * 5,                  CELL * 5),
        (KILL,                       CELL * 85),
        (b"ok",                      b"ok"),
    ], b"ok"),
]

start_program("cat")

for steps, line in lines:

    for keys, echo in steps:
        type_and_expect(keys, echo)

    type_and_expect(b"\r", b"\r\n" + line + b"\r\n")

type_and_expect(b"\x04", SHELL_PROMPT)
