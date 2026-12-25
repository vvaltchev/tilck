# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# The system tests of the terminals. The other runners give them a serial
# terminal: here they have a video one, which does not behave in the same way.
send_string_to_vm(r"devshell -c runall tty_setsid,tty_read{ret}")
wait_for_text("Tests passed 2/2")
