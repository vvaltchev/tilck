# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, runs in the same global
# context as its runner (run_serial_test).

# What a program gets from a terminal in canonical mode: whole lines, and the
# end of the file. The Enter key sends a CR, and Ctrl+D is never echoed.
start_program("cat")
type_and_expect(b"one\r", b"one\r\n" + b"one\r\n")
type_and_expect(b"\r", b"\r\n" + b"\r\n")

# Ctrl+D ends a line that has something in it, and `cat` gets it as it is. With
# nothing before it, it's the end of the file.
type_and_expect(b"two\x04", b"two" + b"two")
type_and_expect(b"three\r", b"three\r\n" + b"three\r\n")
type_and_expect(b"\x04", SHELL_PROMPT)

# The lines that are typed before a program reads them are for the next one that
# does. Here, the first line is for the shell's `read`, that takes a byte at a
# time and leaves all the rest there, and then `cat` starts. It writes to a file
# and so, on the terminal, there is just the echo.
typed = [b"first", b"second", b"", b"a longer line, with\ttabs", b"last"]

start_program('sh -c "read x; cat > /tmp/lines"')
type_and_expect(b"\r".join(typed) + b"\r\x04",
                b"\r\n".join(typed) + b"\r\n" + SHELL_PROMPT)

run_in_shell("cat /tmp/lines", b"\r\n".join(typed[1:]) + b"\r\n")
