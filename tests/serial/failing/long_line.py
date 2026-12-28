# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, runs in the same global
# context as its runner (run_serial_test).

# A line that is longer than what the terminal can keep, 1024 characters with
# its end, for a program that waits for it. What does not fit is lost and has no
# echo, and the line can still be ended: the program gets what comes before.
MAX_LINE = 1024

start_program("cat")
type_and_expect(b"a" * (MAX_LINE + 100), b"a" * MAX_LINE)
type_and_expect(b"\r", b"\r\n" + b"a" * (MAX_LINE - 1) + b"\r\n")

# The next line is as any other
type_and_expect(b"ok\r", b"ok\r\n" + b"ok\r\n")

# The other ways to get out of such a line: to erase it, and to end the program
type_and_expect(b"b" * (MAX_LINE + 100), b"b" * MAX_LINE)
type_and_expect(b"\x15" b"ok\r", b"\b \b" * MAX_LINE + b"ok\r\n" + b"ok\r\n")
type_and_expect(b"c" * (MAX_LINE + 100), b"c" * MAX_LINE)
type_and_expect(b"\x03", b"^C")
wait_for_shell_prompt()
run_in_shell("echo ok", b"ok\r\n")
