# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# The console draws a terminal only when it's on the screen and in text mode.
# The first one is on the screen here, and not the second one.
send_string_to_vm(r"{alt-f1}")
wait_for_shell_prompt()
send_string_to_vm(r"devshell -c runall tty_gfxmode{ret}")
wait_for_text("Tests passed 1/1")
wait_for_shell_prompt()

# After that, tty2, which was not on the screen, must still work: go there while
# it's in graphics mode. Its text shows up when it goes back to text mode.
send_string_to_vm(r"devshell -c tty_gfx_alt{ret}")
wait_for_text("Press ALT + F2")
send_string_to_vm(r"{alt-f2}")
wait_for_text("Hello from tty2")

send_string_to_vm(r"{alt-f1}")
wait_for_text("tty_gfx_alt: OK")
wait_for_shell_prompt()
