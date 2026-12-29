# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, runs in the same global
# context as its runner (run_serial_test).

# More bytes than what a terminal can keep, 1024, and nobody who reads them: the
# rest stays in the port. That must not stop the other port, that has the same
# IRQ. Here, what comes from COM3 is also what makes the reader of the console
# begin, and then nothing has been lost.
LINES = [ b"%03d the quick brown fox" % n for n in range(200) ]
TYPED = b"\r".join(LINES) + b"\r\x04"
OUTPUT = b"\r\n".join(LINES) + b"\r\n"

LINE_LEN = len(LINES[0]) + 1
KEPT = 1024 + 1024 // LINE_LEN  # the length of the echo: a newline is CR LF

start_program('sh -c "read x < /dev/ttyS2; cat > /tmp/typed"')
type_and_expect(TYPED, OUTPUT[:KEPT])
com3.type_and_expect(b"go\r", b"go\r\n")
expect(OUTPUT[KEPT:] + SHELL_PROMPT)
run_in_shell("cat /tmp/typed", OUTPUT)

# The other way around: nobody reads from COM3, and the console goes on
com3.type_and_expect(TYPED, OUTPUT[:KEPT])
run_in_shell("echo ok", b"ok\r\n")
