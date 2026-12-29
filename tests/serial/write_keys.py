# SPDX-License-Identifier: BSD-2-Clause
# pylint: skip-file
#
# NOTE: this file, as all the others in this directory, runs in the same global
# context as its runner (run_serial_test).

# Keys that are typed while a program writes. Their echo, the erase of it, and
# the signal of the last one, don't wait for the end of the write. And they are
# never inside an escape sequence, nor inside a character of UTF-8.
#
# A write is drawn in units of 64 bytes at most. This piece of text was found by
# trying many of them: when it's repeated, that limit comes to be inside each of
# the sequences and inside characters of two, three and four bytes.
PIECE = "da\033[mdg€😀éég\033[1;44m\033[31mé".encode()
ITEM = (rb"\033\[[0-9;]*m|\xc3\xa9|\xe2\x82\xac|"
        rb"\xf0\x9f\x98\x80|[adg]")
TEXT = PIECE * 1600         # one write(), that can have 64 KB at most

KEYS = b"k\x7f" * 10 + b"\x03"
ECHO = rb"k|\x08 \x08|\^C"

octal = "".join(chr(b) if 0x20 <= b < 0x7f else f"\\{b:03o}" for b in PIECE)

run_in_shell(f'awk "BEGIN {{ while (i++ < {len(TEXT) // len(PIECE)}) '
             f'printf \\"{octal}\\" }}" > /tmp/text', b"")

def fail(msg):
    raise SerialTestFailure(Fail.some_tests_failed, msg)

# Where the echoes are: how many bytes of a write there are before each one. The
# number is 0 between a write and the next one.
offsets = {b"k": [], b"\b \b": [], b"^C": []}

for _ in range(5):

    start_program(f'sh -c "while true; do '
                  f'dd if=/tmp/text bs={len(TEXT)} 2> /dev/null; done"')

    begin = len(console.output) - len(console.unread)

    # One key each few KB that come. What is on its way to here is less than two
    # writes: so, when we type, some program is still writing.
    for i, key in enumerate(KEYS):

        deadline = time.monotonic() + STEP_TIMEOUT

        while len(console.output) < begin + (i + 1) * 4000:
            console.receive_more(deadline, "more text")

        send(bytes([key]))

    # The shell writes a newline and the prompt, after the end of the last write
    wait_for_shell_prompt()
    end = len(console.output) - len(console.unread)
    output = console.output[begin:end - len(b"\r\n" + SHELL_PROMPT)]
    text = re.sub(ECHO, b"", output)

    if len(text) % len(TEXT) or text != TEXT * (len(text) // len(TEXT)):
        fail("The text is not the one of a number of writes")

    if not re.fullmatch(rb"(?:" + ITEM + rb"|" + ECHO + rb")*", output):
        fail("An echo is inside an escape sequence or a character")

    echoes = list(re.finditer(ECHO, output))
    before = 0

    if len(echoes) != len(KEYS):
        fail(f"There are {len(echoes)} echoes")

    for m in echoes:
        offsets[m[0]].append((m.start() - before) % len(TEXT))
        before += len(m[0])

for echo, where in offsets.items():

    msg_print(f"{echo} after {where} bytes, of {len(TEXT)}")

    # By chance, a few of them can come between two writes
    if not any(where):
        fail(f"{echo} is always between two writes")
