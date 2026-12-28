# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, run in the same global
# context as their runner (run_interactive_test).

# The shell's line editor, with a line that is longer than a row. The editor
# keeps track of the cursor by itself and moves it with '\b' and the relative
# moves, so what it draws is right only if the terminal has the cursor where the
# editor thinks: above all at the right margin, that the line crosses here.
#
# After each step, the screen must show the prompt and then the line, with the
# cursor in its place. That is a block: the cell there looks like an empty one.
COLS = 80
PROMPT = "root@tilck:/# "

# The line, and the position of the cursor in it, after typing some keys
def edit(line, pos, keys):

    for key in re.findall(r"{[^}]+}|.", keys):

        if key == "{left}":
            pos = max(pos - 1, 0)
        elif key == "{right}":
            pos = min(pos + 1, len(line))
        elif key == "{home}":
            pos = 0
        elif key == "{end}":
            pos = len(line)
        elif key == "{delete}":
            line = line[:pos] + line[pos+1:]
        elif key == "{backspace}":
            line = line[:max(pos - 1, 0)] + line[pos:]
            pos = max(pos - 1, 0)
        elif key == "{ctrl-w}":
            start = len(re.sub(r"\S*\s*$", "", line[:pos]))
            line = line[:start] + line[pos:]
            pos = start
        else:
            line = line[:pos] + key + line[pos:]
            pos += 1

    return line, pos

# The rows of the screen for a text, with the cursor on the cell number `cur`
def rows_of(text, cur=None, cols=COLS):

    if cur is not None:
        text = text.ljust(cur + 1)
        text = text[:cur] + " " + text[cur+1:]

    return [ text[i:i+cols].rstrip() for i in range(0, len(text), cols) ]

words = "one two three four five six seven eight nine ten eleven twelve "
steps = [
    ("echo " + words + words)[:COLS - len(PROMPT) - 1],
    "A",                                      # the row is full
    "{backspace}",
    "{backspace}{backspace}",
    "BCD",
    "{left}",                                 # on the last column
    "{left}",
    "{right}{right}",
    "{left}{backspace}",                      # there is a character after it
    "EF",
    "{end}" + words,                          # two rows and more
    "{home}",
    "{right}{right}{right}{right}{right}xy",
    "{end}",
    "{left}" * 70,                            # to the row above
    "{ctrl-w}",
    "{ctrl-w}",
    "{delete}{delete}",
    "GHI",
    "{backspace}{backspace}{backspace}",
    "{end}{ctrl-w}{ctrl-w}",
    "{home}{delete}e{end}",
]

send_string_to_vm(r"{alt-f1}")
wait_for_shell_prompt()

# Alone on the screen, and then on the last row, where a longer line scrolls it
for start in [r"{ctrl-l}", r"for i in `seq 40`; do echo; done{ret}"]:

    line, pos = "", 0
    send_string_to_vm(start)
    wait_for_shell_prompt()

    for n, keys in enumerate(steps):

        line, pos = edit(line, pos, keys)
        expected = rows_of(PROMPT + line, len(PROMPT) + pos)

        # From the last prompt to the end of the screen
        def check(t, exp=expected, prompt=PROMPT.strip()):
            rows = screen_rows(t)
            first = max(i for i, r in enumerate(rows) if r.startswith(prompt))
            rest = rows[first:]
            return rest == exp + [""] * (len(rest) - len(exp))

        send_string_to_vm(keys)
        wait_for_screen("step {}, after {}:\n{}".format(
            n, start, "\n".join(expected)
        ), check)

    # The command must be the same line that was on the screen
    send_string_to_vm(r"{ret}")
    wait_for_shell_prompt()
    output = rows_of(" ".join(line.split()[1:]))
    wait_for_screen("\n".join(output),
                    lambda t, out=output: "\n".join(out) in
                                          "\n".join(screen_rows(t)))

# With '\b' as the erase key too, the editor still moves the cursor with it, and
# does not take away the characters that it goes over
send_string_to_vm(r"{ctrl-l}stty erase ^H{ret}")
wait_for_shell_prompt()
send_string_to_vm(r"echo one two{left}{left}{left}1")
wait_for_screen("echo one 1 wo, with the cursor on the t",
                lambda t: screen_last_line(t).endswith("echo one 1 wo"))
send_string_to_vm(r"{ret}")
wait_for_text("\n|one 1two ")
wait_for_shell_prompt()
send_string_to_vm(r"stty erase ^?{ret}")
wait_for_shell_prompt()
