# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, runs in the same global
# context as its runner (run_serial_test).

# The keys that send a signal. Their echo comes back at once, and what was typed
# before them is lost: otherwise, the shell would get it, before the next
# command.
CTRL_C = b"\x03"
CTRL_BACKSLASH = b"\x1c"

# To a program that reads. It has to be there before Ctrl+\: the shell ignores
# that signal, until it becomes that program. See start_program().
for key, echo in [(CTRL_C, b"^C"), (CTRL_BACKSLASH, b"^\\")]:
    start_program("cat")
    type_and_expect(b"one\r", b"one\r\n" + b"one\r\n")
    type_and_expect(b"abc", b"abc")
    type_and_expect(key, echo)
    wait_for_shell_prompt()

# To a program that does not, after some lines that nobody has read
start_program("sleep 1000")
type_and_expect(b"one\rtwo\rthree", b"one\r\ntwo\r\nthree")
type_and_expect(CTRL_C, b"^C")
wait_for_shell_prompt()
run_in_shell("echo ok", b"ok\r\n")
