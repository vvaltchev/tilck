# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# The system tests that map /dev/fb0. They run with all the others too, but in a
# machine with no screen, where they do nothing. In the first one, a process
# ends with the framebuffer still mapped.
send_string_to_vm(r"{alt-f1}")
wait_for_shell_prompt()
run_in_shell(r"ls /dev/fb0{ret}", ["ls /dev/fb0", "/dev/fb0"])

for name in ["fmmap18", "fmmap20", "fmmap25"]:
    cmd = f"devshell -c {name} >/tmp/out && echo passed"
    run_in_shell(cmd + r"{ret}", [cmd, "passed"])

run_in_shell(r"rm /tmp/out{ret}", ["rm /tmp/out"])
