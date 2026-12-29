# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# The system tests of the terminals. The other runners give them a serial
# terminal: here they have a video one, which does not behave in the same way.
# The last two need the framebuffer too.
send_string_to_vm(
    r"devshell -c runall tty_setsid,tty_read,tty_kbflush,tty_dp_fb,"
    r"tty_gfxdeath,tty_unread,tty_poll,tty_wakeup{ret}"
)
wait_for_text("Tests passed 8/8")

# By itself: with the others, the screen would change for more than the runner
# waits for a stable one
send_string_to_vm(r"clear; devshell -c runall tty_vmin{ret}")
wait_for_text("Tests passed 1/1")
