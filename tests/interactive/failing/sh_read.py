# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# FAILS: the command `read` of the shell never gets a line from the terminal. It
# calls poll() and then read() for just one byte, for each character. On Tilck,
# the first read() moves the whole line in the buffer of the file handle, and
# after that poll() says that there is nothing to read: tty_read_ready_int()
# does not look at that buffer. What is expected here is what Linux does.
send_string_to_vm(r"{alt-f1}")
wait_for_shell_prompt()

run_in_shell(r"read x{ret}", ["read x"], at_prompt=False)
type_and_wait(r"hello{ret}", ["read x", "hello"])
run_in_shell(r"echo $x{ret}", ["echo $x", "hello"])

# Ctrl+Z does nothing to it, as the shell reads the line by itself, but what was
# typed before that is lost. Ctrl+C ends it.
run_in_shell(r"read x{ret}", ["read x"], at_prompt=False)
type_and_wait(r"ab{ctrl-z}cd{ret}", ["read x", "ab^Zcd"])
run_in_shell(r"echo $x{ret}", ["echo $x", "cd"])
run_in_shell(r"read x{ret}", ["read x"], at_prompt=False)
type_and_wait(r"ab{ctrl-c}", ["read x", "ab^C"])
