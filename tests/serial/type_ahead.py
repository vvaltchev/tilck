# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, runs in the same global
# context as its runner (run_serial_test).

# A command and some lines for it, all typed while another program runs. After
# that program, the shell reads the command with its line editor, with ICANON
# off, and turns it on again to run the command. Nothing is flushed. So, the
# program finds there lines that were typed before the last change of ICANON: as
# on Linux, all of them are one line now, and one read() gets them.
FIRST_READ = b"dd bs=64 count=1 2> /dev/null"

start_program("sleep 1")
type_and_expect(FIRST_READ + b"\rone\rtwo\r",
                FIRST_READ + b"\r\none\r\ntwo\r\n")
wait_for_shell_prompt()
wait_for(re.escape(FIRST_READ) + rb"\r\n")
expect(b"one\r\ntwo\r\n" + SHELL_PROMPT)

# It's all the same for a program that takes one byte at a time, as `read` does.
# The end of file is lost with that line: another one ends the last program.
start_program("sleep 1")
type_and_expect(b"read x; read y; echo \"<$x> <$y>\"\rone\rtwo\r",
                b"read x; read y; echo \"<$x> <$y>\"\r\none\r\ntwo\r\n")
wait_for(rb"\n<one> <two>\r\n")
wait_for_shell_prompt()

start_program("sleep 1")
type_and_expect(b"cat\rone\rtwo\r\x04", b"cat\r\none\r\ntwo\r\n")
wait_for_shell_prompt()
wait_for(rb"cat\r\n")
expect(b"one\r\ntwo\r\n")
type_and_expect(b"three\r", b"three\r\n" + b"three\r\n")
type_and_expect(b"\x04", SHELL_PROMPT)
