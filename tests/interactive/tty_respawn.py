# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# A program takes the foreground of the first terminal and ends without giving
# it back. The shell, which has no job control, is in the background then: at
# the first key its read fails and it exits, as on Linux. The next one, that
# init runs there, must be able to read.
send_string_to_vm(r"{alt-f1}")
wait_for_shell_prompt()
send_string_to_vm(r"clear{ret}")
wait_for_shell_prompt()

send_string_to_vm(r"devshell -c tty_take_fg{ret}")
wait_for_shell_prompt()
send_string_to_vm(r"{ret}")
wait_for_text("Press ENTER to run the shell")
send_string_to_vm(r"{ret}")
wait_for_shell_prompt()

send_string_to_vm(r"echo res$((6*7)){ret}")
wait_for_text("res42")
wait_for_shell_prompt()
