# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, runs in the same global
# context as its runner (run_serial_test).

# A program that waits for a line, when another one takes the terminal out of
# the canonical mode: what is typed can be read from then on, also if the line
# has no end. Nothing more is typed: the change alone has to wake up `cat`.
start_program('sh -c "(sleep 1; stty -icanon < /dev/tty) & exec cat"')
type_and_expect(b"abc", b"abc" + b"abc")

# From here on, each byte is for `cat` as soon as it's typed
type_and_expect(b"d", b"d" + b"d")
type_and_expect(b"\x03", b"^C")
wait_for_shell_prompt()
