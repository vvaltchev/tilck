# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, runs in the same global
# context as its runner (run_serial_test).

# The shell's line editor gets the keys one by one, in raw mode, and writes the
# echo by itself. How it does that is its own matter: what counts here is that
# it gets all the keys. The arrows and the others are escape sequences.
LEFT = b"\033[D"
HOME = b"\033[1~"
END = b"\033[4~"

send(b"cho one two" + LEFT * 3 + b"1" + HOME + b"e" + END + b"3 4\x7f\r")
wait_for(rb"\none 1two3\r\n")
wait_for_shell_prompt()

# Its command `read` wants a terminal in canonical mode, but it calls poll() and
# then read() for just one byte, as many times as the characters of the line.
send(b'echo ready; read x; echo "<$x>"\r')
wait_for(rb"\nready\r\n")
type_and_expect(b"hello, worlds\x7f\r",
                b"hello, worlds\b \b\r\n" b"<hello, world>\r\n" + SHELL_PROMPT)
