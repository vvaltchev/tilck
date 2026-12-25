# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# Ctrl+Z at the prompt does nothing: the shell is the leader of its session, so
# its group is orphaned and nobody would continue it.
send_string_to_vm(r"{alt-f1}")
wait_for_shell_prompt()
send_string_to_vm(r"{ctrl-z}")
send_string_to_vm(r"echo res$((6*7)){ret}")
wait_for_text("res42")
wait_for_shell_prompt()

# In a job, it stops the whole group: see cmd_tty_ctrl_z().
send_string_to_vm(r"devshell -c tty_ctrl_z{ret}")
wait_for_text("Type abc and Ctrl+Z")
send_string_to_vm(r"abc{ctrl-z}")
wait_for_text("Type def and Enter")
send_string_to_vm(r"def{ret}")
wait_for_text("Type Ctrl+Z again")
send_string_to_vm(r"{ctrl-z}")
wait_for_text("tty_ctrl_z: OK")
wait_for_shell_prompt()
