# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, runs in the same global
# context as its runner (run_serial_test).

# The debugger of the kernel, when a program starts it on a system that works:
# it has to go back to that program, and leave the terminal as it was.
BANNER = b"--- Tilck's runtime debugger ---\r\n> "

start_program(r'sh -c "debugger; echo status: \$?"')
expect(BANNER)
type_and_expect(b"resolve nothing\r",
                b"resolve nothing\r\nSymbol 'nothing' not found\r\n> ")

send(b"help\r")
wait_for(rb"The system is running: `quit` goes back to it\.\r\n\r\n> ")
send(b"mmap\r")
wait_for(rb"\r\n00\) 0x[0-9a-f]+ - .*\r\n(.*\r\n)+> ")
type_and_expect(b"quit\r", b"quit\r\nstatus: 0\r\n" + SHELL_PROMPT)

# In the middle of a command that writes a lot: it ends within a line
start_program("debugger")
expect(BANNER)
send(b"print 1000000 x8 tilck_build_info\r")
wait_for(rb"(0x[0-9a-f]+: .*\r\n){100}")
send(b"\x03")
wait_for(rb"\^C(.*\r\n){1,3}" + re.escape(SHELL_PROMPT))
run_in_shell("echo ok", b"ok\r\n")
