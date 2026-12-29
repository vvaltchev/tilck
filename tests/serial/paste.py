# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, runs in the same global
# context as its runner (run_serial_test).

# Much more than what the terminal can keep, 1024 bytes, typed in one go, as
# when the user pastes a file. What does not fit stays in the serial port, and
# nothing is lost: neither with a program that reads all the time, nor when
# nobody reads for a while. The echo of each byte comes when the byte goes in.
LINES = [b"%03d the quick brown fox jumps over the lazy dog" % n
         for n in range(200)]

TYPED = b"\r".join(LINES) + b"\r\x04"
OUTPUT = b"\r\n".join(LINES) + b"\r\n"

start_program("cat > /tmp/pasted")
type_and_expect(TYPED, OUTPUT + SHELL_PROMPT)
run_in_shell("cat /tmp/pasted", OUTPUT)

# Nobody reads for a second, then the shell takes the first line, one byte at a
# time, and then `cat` all the others
start_program('sh -c "sleep 1; read x; cat > /tmp/later"')
type_and_expect(TYPED, OUTPUT + SHELL_PROMPT)
run_in_shell("cat /tmp/later", b"\r\n".join(LINES[1:]) + b"\r\n")

# With ICANON off, each read() takes all that is there, and not just a line. The
# end of the file would be a character as any other: it's not typed.
start_program(f'sh -c "stty -icanon; echo raw; head -c {len(TYPED) - 1} '
              f'> /tmp/raw; stty icanon"')
expect(b"raw\r\n")
type_and_expect(TYPED[:-1], OUTPUT + SHELL_PROMPT)
run_in_shell("cat /tmp/raw", OUTPUT)
