# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, runs in the same global
# context as its runner (run_serial_test).

# All the lines that the terminal can keep, 1024 bytes with their ends, for a
# program that does not read them. Whatever is typed after that is lost, but the
# keys that send a signal still do that.
LINE = b"0123456789abcdefghijklmnopqrstu"
COUNT = 1024 // (len(LINE) + 1)

start_program("sleep 1000")
type_and_expect((LINE + b"\r") * COUNT, (LINE + b"\r\n") * COUNT)
type_and_expect(b"lost" + b"\x03", b"^C")
wait_for_shell_prompt()
run_in_shell("echo ok", b"ok\r\n")
