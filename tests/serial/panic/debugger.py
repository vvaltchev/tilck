# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, runs in the same global
# context as its runner (run_serial_test).

# The debugger that the kernel runs after a panic, with the option -pk. There is
# no scheduler, and one task does everything: the debugger, and the job that the
# interrupt handler of the serial port queues, when the debugger waits for a
# line. Each line has to get its answer with no need of another key, also when
# the interrupt comes while the task is about to halt the CPU.
ANSWER = b"Unrecognized command '%s'\r\n> "

# Many lines in one go. How many of them have their echo before each answer
# depends on when they come. But a job never interrupts the debugger, so an echo
# is never in the middle of an answer: without the answers, all the echoes are
# there, one after the other.
def type_lines(lines, answer):

    echo = b"".join(l + b"\r\n" for l in lines)
    count = len(echo) + sum(len(answer % l) for l in lines)
    deadline = time.monotonic() + STEP_TIMEOUT
    console.send(b"".join(l + b"\r" for l in lines))

    while len(console.unread) < count:
        console.receive_more(deadline, f"{count} bytes")

    rest = console.unread

    for l in lines:
        rest = rest.replace(answer % l, b"", 1)

    if rest != echo:
        raise SerialTestFailure(
            Fail.some_tests_failed,
            f"The answers or the echoes are not whole.\nGot: {console.unread}"
        )

    console.unread = b""

# The kernel panics in a program that has the terminal, while it has lines to
# read: the first one is what the program waits for, before the panic. The others
# are not for the debugger.
start_program('sh -c "read x; exec devshell -c call_kfunc selftest_panic"')
send(b"\rone\rtwo\rthr")
wait_for(rb"KERNEL PANIC")
wait_for(rb"panic debugger ---\r\n> ")

# There is no program to interrupt anymore: just the line is lost
type_and_expect(b"reboot\x03", b"reboot^C\r\n> ")

# A line has at most 8 words. With more of them, no command runs, not even the
# one that the first word names.
line = b"first" + b" x" * 7
type_and_expect(line + b"\r", line + b"\r\n" + ANSWER % b"first")

line = b"help" + b" x" * 40
type_and_expect(line + b"\r",
                line + b"\r\nToo many words: 41, the limit is 8\r\n> ")

# A word that is missing, and an address where there is nothing
type_and_expect(b"resolve\r", b"resolve\r\nExpected a symbol\r\n> ")
send(b"print x32 0x10\r")
wait_for(rb"0x0*10: Read error at vaddr: 0x0*10\r\n> ")

# The two halves of a 64-bit number, and then all of it
send(b"print 2 x32 tilck_build_info\r")
m = wait_for(rb": ([0-9a-f]{8}) ([0-9a-f]{8}) \r\n> ")
send(b"print x64 tilck_build_info\r")
wait_for(rb": " + m.group(2) + m.group(1) + rb" \r\n> ")

for i in range(100):
    type_and_expect(b"one\r", b"one\r\n" + ANSWER % b"one")

for i in range(100):
    type_lines([b"line%02d" % n for n in range(60)], ANSWER)
