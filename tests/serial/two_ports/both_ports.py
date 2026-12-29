# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, runs in the same global
# context as its runner (run_serial_test).

# The two ports with the same IRQ, and somebody who types on both at the same
# time. When the interrupts of both are there together, none of them is lost:
# otherwise, one of the ports would wait for the next byte to wake up.
start_program('sh -c "cat < /dev/ttyS2 > /dev/ttyS2 & exec cat"')

for n in range(200):

    typed = b"line %d\r" % n
    output = b"line %d\r\n" % n * 2

    send(typed)
    com3.send(typed)
    expect(output)
    com3.expect(output)
