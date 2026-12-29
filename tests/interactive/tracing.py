# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# The tracer, reached from the debug panel. They run on the second terminal,
# while the shell to trace is on the first one. We know that shell by its pid.
send_string_to_vm(r"{alt-f1}")
wait_for_shell_prompt()
t = run_in_shell(r"echo $${ret}", ["echo $$", "<pid>"])
pid = shell_transcript(t)[1]

# Switch to tty2 and start the shell, if it's not there yet
send_string_to_vm(r"{alt-f2}{ret}")
wait_for_shell_prompt()

# Enter in the debug panel
send_string_to_vm(r"dp{ret}")
wait_for_text("TilckDebugPanel")

# Select the tasks tab
send_string_to_vm(r"5")
t = wait_for_screen("the tasks", lambda t: re.search(r"\|  pid .+ cmdline", t))
pids = re.findall(r"^\|  \|  (\d+) ", t, re.M)

# Enter in select mode, go down to the shell and mark it as TRACED: then, there
# is a `t` after its state
send_string_to_vm(r"{ret}" + r"{down}" * pids.index(pid) + "t")
wait_for_screen(
    f"the process {pid} marked as traced",
    lambda t, pid=pid: re.search(rf"\|  {pid} +\|.+\| \w+t +\|  1 +\|", t)
)

# Enter in tracing mode
send_string_to_vm(r"{ctrl-t}")
t = wait_for_screen("the tracer", lambda t: re.search(r"Trace expr: \S", t))
expr = re.search(r"Trace expr: (\S+)", t)[1]

# Leave out the log messages of the kernel, which are not only about the shell
send_string_to_vm(r"k0{ret}")
wait_for_text("Printk lvl: 0")

# While the shell runs `ls`, trace just one system call. So, the screen shows it
# no matter how many times the shell calls it and what else the shell does.
for name in ["open", "wait4", "close", "poll", "writev"]:

    # Write its name in place of the current expression and start the tracing:
    # after that, the tracer has no prompt
    send_string_to_vm("e" + r"{backspace}" * len(expr) + name + r"{ret}{ret}")
    wait_for_screen(
        "the tracing active",
        lambda t: not re.match(r"(expr)?>", screen_last_line(t))
    )
    expr = name

    # Switch to tty1 and run the command
    send_string_to_vm(r"{alt-f1}ls{ret}")
    wait_for_shell_prompt()

    # Switch back to tty2 and check the tracing output
    regex = rf"\[{int(pid):05}\] (CALL|ENTER) {name}\("
    send_string_to_vm(r"{alt-f2}")
    wait_for_screen(regex, lambda t, regex=regex: re.search(regex, t))

    # Stop the tracing
    send_string_to_vm(r"{ret}")
    wait_for_screen("the prompt of the tracer",
                    lambda t: screen_last_line(t) == ">")

# Exit from tracing mode, back to the debug panel
send_string_to_vm(r"q")
wait_for_text("TilckDebugPanel")

# Exit from the debug panel
send_string_to_vm(r"q")
wait_for_shell_prompt()

# Back to tty1, where the next test expects to be
send_string_to_vm(r"{alt-f1}")
wait_for_shell_prompt()
