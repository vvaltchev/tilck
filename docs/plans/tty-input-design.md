# The input side of the tty: the redesign

Status on 2026-12-29: all of it is implemented, steps 0 to 8, with ESC c and
the write that a signal ends. The design was decided by the owner, in seven
points. This file is the plan as it was built, and the log of the work. The
same content, written to be read, with diagrams and with the code of before next
to the new one: `tty-input-redesign.html`.

How the work is done: as for `io-cursor-plan.md`. An Opus agent writes the
code and the tests, one small self-contained commit at a time; the architect
session reviews every commit before the next step begins, and keeps this file
and the HTML document up to date.

Where it comes from: a design review of 2026-12-28, asked for by the owner
after a second fix was proposed on top of a first one for the same mechanism.
His words: "a core point in Tilck is that it does not have tricky code. The
implementation needs to be obviously correct to a reasonable reader ... I'd
rather have a much larger change refactoring the whole subsystem to fix
something BY DESIGN". The reviewer built the design once as a proof: the
local branch `exp-tty-proto` (one commit, not for merging: i386 only, unit
tests only made to compile, no style check, and it looks the line ends up
instead of recording them).

The history of the line editing, and what the terminal does for an erase, is
in `tty-canonical-editing-redesign.md`. Its section "The design now" describes
the code before this work, and is brought forward commit by commit.

## The problems today

"Today", here and in the rest of this file, is before this work: `exp-work` at
`6f7e1317d`. The numbers are the ones of the HTML document. Where each problem
has ended is in "The problems, at the end".

Cause A, a wait in the middle of a key. A typed byte is handled in three
stages: a section that stores the byte, then the echo, then a section that
stores the value which undoes that echo. On a serial tty the echo sleeps on
the terminal's write lock, behind a program's whole write.

1. The undo value of a byte is stored later than the byte, and a check by
   slot (`echo_slot`) decides whether it still counts. Right only while a tty
   has one source of typed bytes.
2. On a serial tty a key waits for the end of a program's write: Ctrl+C is
   not handled for up to 5.7 s (64 KB at 115200 baud), on any of the four
   ports, as one thread serves them all. By reading.
3. A serial key reads the termios in pieces, with a `tcsetattr()` possible in
   between.

Cause B, the boundaries of a line are not written down. One ring holds what
the readers can take and the line being typed, and plain bytes only.

4. The line ends are counted (`end_line_delim_count`), and recounted at each
   `tcsetattr()` by a scan of the ring.
5. In a full ring, the end of a line takes the place of the last typed byte.
6. ERASE takes bytes that were never a part of the line: what was typed
   before ICANON came on, and a terminal's reply. Measured against Linux.
7. What was typed in raw mode cannot be read after ICANON comes on, until
   the next Enter. Measured against Linux.
14. Where a finished line ends is judged again when it is read, under the
    termios of that moment: a Ctrl+D typed as data in raw mode is the end of
    the file for the next canonical reader, a changed EOL splits the lines
    again, and two lines come out as one or not depending on when the reader
    runs. Measured against Linux.

Who types waits for the readers (serial only: the keyboard cannot sleep).

8. A line of more than 1024 characters typed to `cat` stops a serial
   console's input for good: Enter, Ctrl+D and Ctrl+C do nothing after it.
   The thread that would handle the Enter is the one that waits for room.
   Measured.
9. Ctrl+C does nothing after 1 KB typed ahead on a serial console: `sleep 15`
   ended by itself 12.7 s after the Ctrl+C. Measured. By decision 7 this one
   stays, as on Linux, which does the same with its 4 KB.

What a reader takes, and how it sleeps.

10. A blocked `read()` wakes every 250 ms. The timeout covers a wake-up lost
    between the check and the sleep, and also a second thing: a reader that
    is stopped and continued while it sleeps is woken by neither signal, and
    finds out that it is in the background only at the next timeout.
11. One wake-up for the readers and for `poll()`, which wait on the same
    condition.
12. Without ICANON a `read()` returns one byte (or VMIN). Linux returns all
    that is there. Measured.
13. `poll()` with VMIN at 0 always says "readable". By reading.

Who runs where today: the keyboard's handlers run in its worker thread with
the preemption disabled from the first scancode to the echo
(`modules/kb8042/generic_x86/kb.c`); the serial ports' bottom half runs in
one worker thread for the four ports, with the preemption enabled; a reply of
the terminal is pushed right after the draw unit with its query, by whoever
writes, with the preemption disabled; a reader is a task in `read()`; `tcsetattr()` is one
section. On riscv64 the console is the serial one: every system test there
goes through the serial path.

## The decisions

All taken by the owner on 2026-12-28: the first six with the design, the
seventh after step 0, and the sixth changed after step 3. On 2026-12-29 the
third got its rule for a switch of ICANON, after a measure on Linux.

1. **No echo waits for a program's write**, on a serial tty as on the video
   one. "On other systems, the input doesn't wait for the output and the
   echo." The echo of a key is one unit, drawn at once, between two units of
   a program's write. The step that keeps an echo out of an escape sequence
   comes before the one that removes the wait (the architect's choice of
   order).
2. **SIGCONT wakes a task that sleeps on a condition.** So the timeout of a
   blocked `read()` goes.
3. **Where a line ends is recorded when it is typed**, not looked up when it
   is read. "I strongly prefer the recording approach." It is a part of this
   work, not a later one. **When ICANON comes on, what was recorded before is
   forgotten**, as on Linux: all that is pending is one line. The design had
   "a line stays the line that was typed" there too. That honors an ICANON
   that has been off since, it gives a different result for the same bytes by
   the mode in which they were typed, and there is no design reason to differ
   from Linux ("take approach B and follow Linux's behavior", 2026-12-29).
4. **The longest line stays 1023 characters.**
5. **A reply of the terminal with ICANON on is a part of the line**, as
   today. The system tests `tty_unread`, `tty_poll` and `tty_kbflush` rely on
   it to make a line without a keyboard.
6. **ESC c resets the terminal, and nothing of the tty.** It reset the
   termios and emptied the input from a program's output. The first decision
   was "out of this work"; the owner changed it on 2026-12-28: it has to do
   what is standard and expected. ECMA-48 and DEC define RIS as a reset of
   the device; the consoles of Linux and FreeBSD, read in their sources,
   reset their own state and touch neither the termios nor the input, nor
   (Linux) the keyboard mode of `KDSKBMODE`. So here: the screen, the
   cursor, the colors, the character sets, the tab stops, the scroll region
   and the terminal's modes, and nothing else. Who wants the termios back
   uses an ioctl, as `reset` does with `stty sane`.
7. **A serial port holds its bytes back while a reader can make room**, as
   on Linux; it does not drop them. The design had "a byte that does not fit
   is dropped" for every source. Step 0 measured what that does on a line
   with no speed, as QEMU's: the thread of the serial ports outranks every
   task, so a reader does not run while a burst lasts, and a paste of 1480
   bytes to `cat > file` was cut, with a reader there, where today all of it
   arrives. Linux, measured: with a reader nothing is lost; with nobody
   reading it keeps what does not fit out of a buffer full of lines, and a
   Ctrl+C after that is not seen; a line with no end that fills the buffer
   is dropped byte by byte, and Ctrl+C works. So problem 8 goes and problem
   9 stays as on Linux. The RTS line, to make it hold on a real cable too,
   is in `TODO.md`.

## The design

Two changes, and each removes a family of special cases.

- **A key is one step, with no wait inside.** With the preemption disabled:
  draw the echo, then store the byte together with what undoes that echo.
- **The boundaries are written down.** The last `line_len` bytes of the ring
  are the line being typed; everything before them can be read; and each
  finished line ends at a mark stored with its last byte.

### The structures

```
      first byte to read                          next free place
            |                                           |
            v                                           v
 -----------+--------------------------+----------------+-----------
   free     |  what a read() can take  |    the line    |   free
 -----------+-----------^---------^----+----------------+-----------
                        marks           <-- line_len -->

 line_undo[0 .. line_len-1]: for each byte of the line, in the order in
                             which they were typed, what undoes its echo
```

- The ring: `struct ringbuf`, 1024 places, as today. Each place has two bytes
  from step 7 on: the character, and its mark. So the two are stored, read and
  taken back together by construction, and there is no second array to keep in
  step (2 KB for each tty, in place of 1 KB and a separate array of bits).
- `line_len`: how many of the last bytes of the ring are the line.
- `line_undo[]`: a plain array used as a stack, 16 bits for each character
  that a line can have (2 KB).
- The marks. "A line ends with this byte", and "this place is an end of file:
  it ends a line and is not data". An empty line has no byte of its own to
  carry the first one, which is why there are two cases. One mark is enough
  for both: a marked 0 is an end of file.
- `input_cond`: where the readers and `poll()` wait.

All of it is allocated with the tty. Nothing else: no count of the lines, no
undo value per slot of the ring, no slot that waits, no second condition.

Who owns it: a handful of functions of `tty_input.c` are the only code that
touches these fields, and each one runs in a section with the preemption
disabled, or is one. No section sleeps. No interrupt handler calls them. On
one CPU that is mutual exclusion.

| Function | What it does |
|---|---|
| add a byte, with its undo value | appends it to the line, with its mark; when ICANON is off, or the byte ends a line, the line is committed |
| commit | `line_len = 0`, and wakes all the waiters |
| take back | removes the last bytes of the line, and undoes their echo: as many as the terminal undoes in one unit |
| ready | how many bytes can be read: all but the last `line_len` |
| has room | room for `n` bytes; the last free place is only for the end of a line |
| take | what a `read()` returns, from the part that can be read |
| reset | a flush: the ring is empty and `line_len` is 0 |
| on a change of the termios | when ICANON goes off, the line is committed; when it comes on, all that is pending becomes one line (below); wakes the waiters |

Their names are `tty_inbuf_add()`, `_commit()`, `_ready()`, `_has_room()`,
`_take()`, `_reset()`, `_on_termios_change()`, and `tty_take_back()`.

### A typed byte

One section for the whole key: the mapping of CR and NL; if it is a special
character, what that does (a signal with its echo and its flush, an erase, or
nothing); otherwise:

```c
static void tty_type(struct tty *t, u8 c)
{
    const bool canon = !!(t->c_term.c_lflag & ICANON);
    u16 undo;

    ASSERT(!is_preemption_enabled());

    if (!tty_inbuf_has_room(t, 1, canon && tty_is_line_delim_char(t, c)))
        return;                            /* dropped, and not echoed */

    undo = tty_draw_echo(t, c, tty_get_echo_type(t, c));
    tty_inbuf_add(t, c, undo);
}
```

The store looks at the room again, by itself. On a video terminal the echo goes
through the parser of the escape sequences as any text. With ECHOCTL off an
echo can be the last byte of a query that the user typed by hand, and then the
terminal replies from inside the echo, and the reply takes room. That is the
only way in which the room can go between the check and the store, and it is a
call that comes back in, not concurrency. The byte is then dropped, and there
is no echo to undo: the last byte of a sequence draws nothing. (The first
design undid that echo; a planted mistake showed that it was dead code.)

**The room.** A byte that does not end a line needs two free places, so after
it one is left; only the end of a line takes that one. So a line being typed
can always be ended, however long it is, and nobody ever waits for room: a
byte that does not fit is dropped and not echoed. `output_cond`, the loop
that waits and the `block` argument go away.

### A source that can hold its bytes back

The keyboard and the terminal's replies cannot wait: for them the rule above
is all there is. A serial port can: a byte that the driver has not read yet
stays in the UART (decision 7). So the driver asks before it takes a byte out
of the port, and nothing in the tty ever refuses a byte that was given to it.

```c
while (serial_read_ready(p)) {

    if (!tty_wants_input(dev->tty))
        return;             /* the interrupt of the port stays off */

    c = serial_read(p);
    tty_send_keyevent(dev->tty, make_key_event(0, c, true));
}

serial_set_irq(p, true);    /* all read: the next byte raises it */
```

- **The question.** The tty wants a byte when there is room for one that
  does not end a line, or when there is nothing to read. The second case is
  a buffer full of a line with no end: no reader can make room there, so the
  byte is taken, and the rule of the room drops it, unless it ends the line,
  erases or sends a signal. That is why a long line cannot stop a console
  (problem 8).
- **When the answer is no**, the driver's loop ends, and its thread is free
  for the other ports. Nobody sleeps. The tty remembers that it has refused.
- **Going on.** When a reader takes bytes, when the input is flushed, or
  when the termios change, and the tty has refused since the last time, it
  calls the function that the source registered for this tty
  (`tty_set_input_source()`), once for each refusal. The question and each
  of those changes are sections with the preemption disabled, so a refusal
  and what ends it cannot miss each other. The termios are in the list because
  they are a part of the question. Since step 6 new ones cannot end a refusal:
  what can be read stays so. Then the driver asks and is refused again, and the
  code does not rest on that argument.
- **Where the bytes are meanwhile.** In QEMU, the emulated UART's 16 bytes,
  and behind them QEMU's own input, which it does not read while that is
  full: nothing is lost. On a real line with no flow control the UART loses
  what comes after its 16 bytes: the same loss as a drop, in another place,
  and at 115200 baud it takes a reader that makes no room for 90 ms.
- **The interrupt meanwhile: off.** The interrupt of a port is turned off
  in its handler, and on again by the driver's job when it has read all the
  bytes. After a refusal the job ends and leaves it off; the function that
  the tty calls turns it on, and the bytes that are still in the UART raise
  it: all begins again from the handler. Nothing is queued by the call. The
  first design here kept the interrupt pending while the port was held and
  had the call queue the job. That is wrong on a PC: COM1 and COM3 share an
  IRQ whose controller sees edges, so a port that keeps the line up makes
  the other one deaf (the implementing agent found it; the test is
  `held_port`). It also means that nothing has to be counted: a port has one
  job in the queue at most, and a second one only for the moment in which
  the tty calls while the job that was refused is still returning. A port
  with no tty (no memory for it at boot) has its interrupt turned off the
  first time that it comes, and it stays off. It rests on a 16550 raising its
  interrupt for bytes that came while it was off: so it is in QEMU on both
  architectures; for the real chips it is from the datasheet, not from a run.
- **A panic** calls the registered function in any case: no thread runs
  from there on, and a job that was in the middle would leave the port's
  interrupt off, with no input for the debugger.
- **What stays** (problem 9): with the buffer full of lines that no program
  reads, a Ctrl+C typed on that serial port stays in the port, behind bytes
  that nobody takes. As on Linux. The keyboard is not held, so on the screen
  Ctrl+C always works.

It also bounds the work of a thread that outranks every task: it stops when
the buffer is full, and goes on at the pace of the readers.

### An erase

In the same section as the rest of the key: take back the last bytes of the
line, as many as the terminal undoes in one unit, with their values, the last
one first; the terminal undoes them. For WERASE and KILL of a long line,
repeat: between two units the others get a turn, as between two units of a
write. How many values go in one unit is the terminal's knowledge, so
`undo_echo()` returns how many it has undone, and the tty takes back that
many. An erase stops when `line_len` is 0: it no longer looks for the
beginning of the line.

So the erase of a long line is the one thing for which a key is more than one
section, on a serial tty: a KILL of 1023 characters on a real line takes about
a quarter of a second. The keyboard's bottom half has the preemption disabled
by itself, for the whole key.

### The end of a line: recorded when typed

- A byte typed with ICANON that ends a line (NL, EOL, EOL2) is stored with
  the mark "a line ends with this byte". It is data: a reader gets it.
- An EOF typed with ICANON is stored as a 0 with the mark, and that is an end
  of file: it ends the line, and a canonical reader never gets it as data. The
  byte is 0, as on Linux, and not the character that was typed: that is what a
  `read()` with ICANON off gets there.
- Any other byte, and every byte typed without ICANON, is stored with no
  mark. The mark of a place is written each time a byte is stored there, in
  the same section, so no place ever has the mark of an earlier byte.
- **When ICANON goes off**, the line being typed is committed. The marks stay
  where they are, and nobody looks at them: a `read()` just takes the bytes.
- **When ICANON comes on, all that is pending is one line.** The marks of
  before are cleared and the last byte, if there is any, gets the mark "a line
  ends with this byte". One loop over what is pending, 1024 places at most, in
  the section of the change. So it does not matter in which mode those bytes
  were typed, and an ICANON of the past has no effect on what is read now. If
  the last place was an end of file it is still one: `abc^D`, off, on, is read
  as `abc`. An end of file in the middle is the byte 0 now. And a 0 that was
  typed as data, if it comes last, is an end of file: Linux does that too.
- Only `tty_set_termios()` changes the termios. It has the old ones and the new
  ones in one section: that is how a switch is seen, with no flag to keep.
- No other change of the termios touches the marks: as long as ICANON stays on,
  a line is the line that it was when it was typed, also with another VEOL or
  VEOF.
- A canonical `read()` takes bytes from the front, up to the size asked, and
  stops after the first marked byte, or at an end-of-file place, which it
  consumes without copying. If the size asked ends right before an
  end-of-file place, that place is consumed too, so that the next read does
  not see an empty line. It does not look at the special characters.

With ICANON on, what can be read is empty or ends with a mark: bytes typed
with ICANON are committed only by their line's end, and what was there before
got its mark when ICANON came on. So a canonical reader always finds a mark.

The measures on Linux are in the Log, before step 7.

### A reader, and what wakes it

What a reader can see: only the part before the line. Never a byte whose echo
has not been drawn, and never a byte that can still be erased.

What it takes: with ICANON, as above. Without ICANON, all that is there, up
to the size asked, when it is `min_len` bytes at least. That is VMIN, or the
size asked if it is less; with O_NONBLOCK one byte is enough; with VMIN at 0
that can be nothing, and then `poll()` says "not readable".

`min_len` is decided when the `read()` begins, and with ICANON on at that
moment it is 1. So a reader that sleeps does not care about a new VMIN: with a
new VMIN of 0 it would return 0 with no input, which is the end of the file for
its program. Until there is enough, nothing is taken: the bytes stay in the
terminal, for another reader or for a flush.

How it sleeps: the look and the sleep are one section.

```c
disable_preemption();

if (tty_inbuf_take(t, buf, len, min_len, &count)) {
    enable_preemption();
    break;
}

/* O_NONBLOCK: enable the preemption and return -EAGAIN */

kcond_wait_sig_atomic(&t->input_cond, KCOND_WAIT_FOREVER);
/* it returns with the preemption enabled */
```

Who commits does it with the preemption disabled too, so no wake-up can come
between the look and the sleep. `kcond_wait_sig_atomic()` is new: the
existing wait, entered with the preemption disabled already. `waitpid()` and
`poll()` sleep this way today, by hand.

What wakes it: each commit wakes all the waiters. They are a handful, and
each one checks again. So a reader and a task in `poll()` are both woken, and
a reader that is stopped does not have to pass its wake-up on.

SIGCONT: in `continue_stopped_task()`, a task that sleeps on a condition is
woken up, so that a reader that was stopped and continued looks again at the
foreground (D-197). A wait on a condition always checks again after a
wake-up, so for every other waiter it is one more of those: each user of
`kcond_wait*()` is read to confirm that, and they are named in the commit.
The other sleeps (`poll()`, `select()`, a timed sleep) are not touched.

Job control's hooks stay where they are. Threads: nothing here belongs to a
process; two threads that read one descriptor are two readers.

### The echo, and a program's write

`echo()` and `undo_echo()` draw one unit at once and take no lock, for any
caller. The two "can the caller sleep" branches of `term_echo_in_unit()` and
`term_undo_echo_in_units()` go away.

So that an echo cannot land inside an escape sequence of a program's write:
**a unit of a write never ends inside an escape sequence.** When it would end
inside one that began after its first byte, it ends before that sequence, and
the sequence begins the next unit. What is looked for is the frame of a
sequence as the standard gives it (ESC and a final byte; ESC `[`, parameter
and intermediate bytes, a final byte; a control string up to its end), not
what the console does with it. It needs no state, it is one pass over a part
of the unit, and it works for both terminals. A sequence longer than a unit
is still cut: those are the strings, which draw nothing.

The same holds for a character of UTF-8, of up to four bytes (found with
step 4, not in the first design): the other side of a serial line usually
draws characters, and a unit of 64 bytes could end inside one.

What "at once" means for Ctrl+C during a long write: its echo, its signal and
the end of that write. A program's `write()` on a terminal ends after a unit
when the program has a signal to take, or has to stop, and returns how much
it has drawn. On a real line at 115200 baud, the rest of 64 KB would be up to
5.7 s. As on Linux, measured on a pseudo terminal, but for one thing: the
first unit is always drawn. A signal that comes before it, on Linux, gives
EINTR or starts the call over. Tilck starts nothing over, so an error there
would be one that programs do not expect. Only a program's write is like
that: what the kernel writes is all drawn, no matter which task does it. See
`tty_write_int()`.

### The transitions

- ICANON goes off with a line half typed: the line is committed, and its undo
  values are forgotten. As on Linux.
- ICANON comes on with bytes that nobody has read: they are one line, no matter
  how many lines were typed; they can be read at once, and ERASE does not reach
  them. As on Linux.
- ECHO goes off or on in the middle of a line: nothing. Each byte has the
  value of what its own echo did, which is 0 if it had none.
- A flush from another task (TCSETSF, KDSKBMODE): the ring is empty and
  `line_len` is 0, in one section. A key is one section too.
- Ctrl+C, Ctrl+\, Ctrl+Z: their echo, the flush and the signal are inside
  the key's section.
- A query typed by hand with ECHOCTL off: its reply comes inside the echo of
  the key, before the byte is stored; the store looks at the room by itself.
  ESC c typed like that resets the terminal, and changes nothing here.
- The buffer is full: a byte that does not end a line is dropped with no echo
  when one place is left. If it is full of lines that nobody reads,
  everything typed on the keyboard is dropped, and the special characters
  still work; a serial port keeps its bytes until a reader makes room.
- KD_GRAPHICS: no echo; the value is 0. As today.
- A panic: the same code, in the one task that goes on. The interrupt
  handlers queue their job as always, and the task runs the jobs when it
  waits (`kcond_wait_in_panic()`): nothing here runs from an interrupt
  handler, in panic or out of it.

### The invariants

- **N1.** The input changes only in sections with the preemption disabled,
  and no section sleeps.
- **N2.** A byte of the line and what undoes its echo are stored together,
  after the echo is drawn; there is no other store of an undo value.
- **N3.** A reader never takes a byte of the line, and who types never
  touches a byte that can be read.
- **N4.** What can be read does not change until it is read or flushed: not its
  bytes, ever, and where its lines end only when ICANON comes on, which makes
  one line of all of it. A commit is `line_len = 0`, copies nothing and cannot
  fail.
- **N5.** Without ICANON the line is empty.
- **N6.** A line being typed can always be ended.
- **N7.** The line and what the screen shows of it change together: an echo
  with its store, a take-back with its undo, each in one section.
- **N8.** Nobody sleeps for room: a byte given to the tty is stored or
  dropped at once, and a source that can hold its bytes back is called when
  there is room again. A reader that waits misses no commit.
- **N9.** A key is handled under one set of termios.
- **N10.** A byte and its mark are stored together; with ICANON on, what can
  be read is empty or ends with a mark.

## What a program sees, against Linux

Linux was measured in the sandbox with a pseudo terminal. After this work:

- Raw mode, 6 bytes typed, `read()` of 64: 6, as on Linux (today 1).
- VMIN = 0, nothing typed, `poll()`: not readable, as on Linux.
- VMIN = 5 and 3 bytes there: a `read()` of 64 waits, one of 3 returns, and one
  with O_NONBLOCK gets the 3, as on Linux.
- A program waits for a line, and another one sets the raw mode with VMIN = 0:
  the first one goes on waiting, as on Linux (today it gets the end of the
  file).
- VMIN = 5, a `read()` that waits with 3 bytes there, and a signal: EINTR, and
  the 3 bytes are for the next `read()`. On Linux it returns them, and another
  reader does not find them in the meantime: there, who waits has taken them
  already. This difference comes from the design: a reader that sleeps has
  nothing.
- VMIN over 64, and as many bytes there: a `read()` gets them. Linux returns 64,
  not even as many as VMIN. Not copied.
- "abc" typed in raw mode, then ICANON on: readable at once, as on Linux.
- "abc" half typed, ICANON off and on again, ERASE, "d", Enter: "abc", then
  "d\n", as on Linux (today "abd\n").
- Ctrl+D typed in raw mode, read with ICANON on: the byte 0x04, as on Linux
  (today the end of the file).
- VEOL changed after a line was typed: the line ends where it ended, as on
  Linux.
- Two lines typed with ICANON, then ICANON off and on again before anybody
  reads: one `read()` gets both, as on Linux. A shell with a line editor does
  that switch around each command, so what is typed ahead for a program comes
  like that.
- `abc` and Ctrl+D typed with ICANON, read with ICANON off: "abc" and a byte 0,
  as on Linux (today 0x04).
- A full buffer on a serial tty: with something to read, what is typed
  stays in the port until a reader makes room, as on Linux (today the
  thread of the four ports sleeps); full of a line with no end, what is
  typed is dropped and the line can be ended, as on Linux (today nothing
  more is taken, for good).
- Ctrl+C on a serial tty with 1 KB of lines that nobody reads: not seen, as
  on Linux with 4 KB. During a long write: handled at once, and the write ends
  there, as on Linux (see "The echo, and a program's write").
- A signal while a program waits for the end of another one's write to the
  same terminal: it does not end that wait, a known difference. Not measured
  on Linux. When the signal is for both of them, as Ctrl+C is, the write that
  is in progress ends early, and so does the wait.
- A line of 5000 characters: cut at 1023 and its end (Linux: 4095), and what
  is cut is not echoed (Linux echoes it). This difference stays, by decision
  4.

## What went away

`input_echo[]` by slot, `echo_slot`, `tty_inbuf_push()`, `_pop()`,
`_wait_for_echo()`, `_set_echo()`, `_try_write()`, `_write_elem()`;
`end_line_delim_count` and `tty_inbuf_recount_delims()`; the line end that
takes the place of the last byte, and the search for a line end in
`tty_take_back()`; `output_cond`, the `block` argument and the loop that
waits for room; the 250 ms timeout and the wake-up that a stopped reader
passed on; the write lock and the "can the caller sleep" branches of the
echo; the reader's look at the special characters; the unit test of the late
store. Also `tty_on_termios_change()`, `tty_write_text()`, and the functions of
the ring that only the tty used: `ringbuf_write_elem1()`,
`ringbuf_read_elem1()`, `ringbuf_read_bytes()`. None of these functions and
fields is in the code anymore, nor in a comment.

## The problems, at the end

| # | Problem | Now | What shows it |
|---|---|---|---|
| 1 | The undo value is stored late | gone: the echo first, then one store | `a_key_is_one_step` |
| 2 | A serial key waits for a program's write | gone: an echo takes no lock | `an_echo_does_not_wait_for_a_write`; serial `write_keys` |
| 3 | A serial key reads the termios in pieces | gone: a key is one section | `a_key_is_one_step` |
| 4 | The line ends are counted and recounted | gone: `elems - line_len` | the random test; `another_eol_and_the_line_that_is_being_typed` |
| 5 | A line end takes the place of a byte | gone: one place is kept for it | `line_longer_than_the_buffer`; serial `long_line` |
| 6 | ERASE takes what was never in the line | gone for what was typed before ICANON came on. A reply stays a part of the line, by decision 5 | `erase_does_not_reach_what_comes_before_the_line`; `a_query_that_is_typed` |
| 7 | Raw input is stuck when ICANON comes on | gone | `a_switch_of_icanon`; `tty_unread` |
| 8 | A long line stops a serial console | gone | serial `long_line`; `a_long_line_does_not_stop_the_source` |
| 9 | Ctrl+C does nothing after 1 KB typed ahead | stays, by decision 7, as on Linux | no test: `held_port` shows that the bytes stay in the port |
| 10 | A blocked `read()` wakes every 250 ms | gone: no timeout | `tty_wakeup`; `tty_sigttin` for SIGCONT |
| 11 | One wake-up for the readers and `poll()` | gone: all are woken | `tty_wakeup` |
| 12 | A raw `read()` returns one byte | gone | `vmin`; `tty_vmin`; serial `paste` |
| 13 | `poll()` with VMIN at 0 says "readable" | gone | `vmin`; `tty_vmin` |
| 14 | A line's end is judged again when read | gone: a mark | `what_was_typed_with_other_termios`; serial `type_ahead` |

The random test is `any_sequence_of_operations`: it has 4, 5, 6, 7, 12, 13 and
14, in any order, against a model.

## The tests, and where each property is real

The lesson of June 2026: 304 unit tests passed with a backspace that did
nothing, because a unit test drives the tty with nobody reading at the same
time. So each property is tested where it is real.

- What the structure does (the room, the cut of a long line, the lines and
  the EOF, the marks, the hand-over of ICANON, VMIN): sequential by nature.
  Unit tests, and one random test, `any_sequence_of_operations`: the operations
  in any order against a model of the lines, compared after each step.
- What is echoed and what an erase draws, on the screen: the interactive
  runner (`tty_edit`, `tty_undo`, `sh_edit`, `sh_read`, there before).
- The same on a serial line, as bytes, and problem 8: a runner that types on
  the serial line of a VM and compares the bytes that come back (step 0:
  `tests/runners/run_serial_test`). With decision 7 also: more than the
  buffer typed in one go, with a reader, with a reader that comes later, and
  with ICANON off, arrives whole (`paste`). And what is typed ahead for a
  program, with a shell in between (`type_ahead`).
- A reader and who types at the same time (a blocked `read()` that gets its
  line, two readers, a reader and a `poll()`, new termios for a reader that
  sleeps): the system tests `tty_wakeup` and `tty_vmin`, which type without a
  keyboard as `tty_unread` does.
- A reader that is stopped, continued, moved to the background:
  `tty_sigttin`, `tty_ctrl_z`, the `jc_*` interactive tests, there before.
- A key typed while a program writes: on both consoles (`tty_write_keys`, and
  the serial `write_keys`, that types Ctrl+C and Ctrl+Z too).
- What a program sees against Linux. The design wanted system tests that run on
  both. In the end each table was measured on Linux with a probe, in the
  sandbox, and its values are in the unit tests
  `what_was_typed_with_other_termios`, `a_switch_of_icanon` and `vmin`, and in
  the system tests `tty_unread` and `tty_vmin`. The probes are not in the tree:
  the tables in the Log are.
- The panic, where a key runs in the only task there is: the serial test
  `debugger`.

## The order of the work

Each step builds, passes the tests and the style check, and comes with its
part of `tty-canonical-editing-redesign.md`.

All done on 2026-12-29, with ESC c (decision 6) and the write that a signal
ends, which are not among the steps. The Log has what each one found.

0. **The tests that judge the rewrite**: the serial runner with the scenarios
   that pass today, the system test of the blocked reader with a bound that
   today's code meets, the random unit test against today's functions where
   they exist.
1. **Nobody sleeps for room**: a serial port holds its bytes back while a
   reader can make room, and the tty calls it when there is some (decision
   7). Problem 8.
2. **A wait in the section of its check; SIGCONT wakes a task that waits on
   a condition; the read sleeps that way and each store wakes all.** Three
   commits, in this order. Problems 10, 11.
3. **A unit of a write does not end inside an escape sequence.** It closes
   the `TODO.md` entry about the keyboard's echo.
4. **An echo and its undo are one unit, drawn at once**; `undo_echo()`
   returns how many values it has undone. Problem 2.
5. **The line is the end of the ring, and each byte comes with what undoes
   its echo**: `line_len`, `line_undo[]`, echo first, a key in one section.
   Problems 1, 3.
6. **What can be read is counted, not looked for.** Problems 4, 5, 6, 7.
7. **The end of a line is recorded when it is typed**: the marks. Problem 14.
8. **Without ICANON a read takes what is there; `poll()` with VMIN at 0.**
   Problems 12, 13.

Why this order: 1 and 2 are defects with their own tests and do not depend on
the design. 3 comes before 4 so that there is no commit at which a serial
echo can break an escape sequence. After 4 nothing can run in the middle of a
key, so 5 removes the late store when it has become dead code. 6 and 7 change
what a program can see and are apart for that reason. 8 is independent.

## What is not proven

The prototype had left some things open: the erase in units, the units made of
whole escape sequences, the marks, the other builds and the panic. All of them
are built, and run in CI's configurations. What is still open:

- SIGCONT and the other waits on a condition: read one by one. The terminal
  (`tty_sigttin`) and the pipes (`sigcont_pipe`) have a test, the locks and the
  tracer do not.
- Nothing was run on a real serial line, nor on a real UART. The times at
  115200 baud are computed, and that a port raises its interrupt for the bytes
  that came while it was off is from the datasheet.
- x86_64 is only built.
- Two statements about Linux are from memory, not measured: where its echo
  goes during a write, and what a reply does with ICANON. A third one, that
  its terminal reset does not touch the termios, was read in its source.
- No test sees that the erase of a long line gives way between two units.

## Out of this work

Recorded by the review, and not touched: the escape sequence of a function
key is pushed one byte at a time and a full ring cuts it in the middle; a
file of `/dev/tty0` finds its tty again at each call, so a reader that
sleeps stays on the tty where it began; VTIME is not supported (here it
would be the timeout of the reader's wait); START and STOP are taken out of the
input with IXON and do nothing else; when a session loses its terminal the
input is not flushed and the readers are not woken; a `read()` has 1 KB on the
kernel's stack. IUTF8 is not supported: ERASE takes back one byte. A signal
does not end the wait for another program's write.

## Log

- 2026-12-28: the design review, the prototype on `exp-tty-proto`, and the
  six decisions. Recorded here, in `tty-input-redesign.html` and in the
  roadmap.
- 2026-12-28, step 0. The serial runner found a defect of the serial driver, on
  a PC with no COM3, which is almost any of them. IRQ 4 is for COM1 and COM3.
  When it came with COM1's data taken already, COM3 was asked if it had some,
  and an address with no UART says always yes: the thread that serves the four
  ports read from there forever, and the console had no input until the next
  boot. With more VMs than CPUs, 2 to 4 boots of 100 ended like that. Now the
  handler asks the UART if it has an interrupt pending.
- 2026-12-28, step 0. The serial runner is there: `tests/runners/run_serial_test`
  and the tests in `tests/serial`, a new type of tests for `run_all_tests`, so CI
  runs them on i386 and riscv64 with nothing to change. Problems 8 and 9 are two
  tests in `tests/serial/failing`, `long_line` and `full_input`: with step 1 they
  move one level up.
- 2026-12-28, step 0. The system test `tty_wakeup`: how long a blocked `read()`
  takes to get its line. Problem 11 is measured now: with a task in `poll()`
  there before it, the line comes after 250 ms, each time. The limit of the test
  is 500 ms, until step 2.
- 2026-12-28, step 0. The random unit test, `any_sequence_of_operations`: keys,
  replies, flushes and reads, against a model of the lines. The model has the
  rule of today for a full buffer, where the end of a line takes the place of
  the byte before it: step 6 changes that in the model too. It has no change of
  ICANON yet, for the same reason: it comes with steps 6 and 7.
- 2026-12-28, step 1 is on hold. It would lose a part of what is typed faster
  than a program reads it, as a text of more than 1 KB pasted on QEMU's serial
  console: today that waits for the reader. The owner has to choose.
- 2026-12-28, step 2, the first of three commits: `kcond_wait_sig_atomic()`. All
  the waits on a condition are one function that is entered with the preemption
  disabled. The two that were there disable it, this one finds it disabled.
- 2026-12-28, step 2, the second commit: SIGCONT wakes up a task that sleeps on
  a condition. The reader that is continued in the background stops at once: it
  took 196 ms in `tty_sigttin`. The users of `kcond_wait*()` are in the commit's
  message, one by one. `sigcont_pipe` is the test that was missing for pipes.
- 2026-12-28, step 2, the last commit: `read()` sleeps with no timeout, and all
  the tasks that wait are woken up. Problems 10 and 11. The timeout covered two
  more things that nobody had written down. A change of the termios can give
  something to read, and did not wake up anybody: the serial test `modes`. And
  a serial key looked at ICANON once before the byte was stored and once after,
  to decide if to wake up a reader: now the store does it. Also the check for a
  stop is in the section of the sleep. In the prototype it was before it, and a
  stop and its SIGCONT could come in between, unseen. `tty_wakeup` has a limit
  of 100 ms, for the best of 5 rounds. On the build of CI's interactive job,
  without KVM, with one CPU of the host for that VM and other four, the best was
  0 ms and the worst 3 ms.
- 2026-12-28, step 3: a unit of a write does not end inside an escape sequence.
  The frame of a sequence is known by `term_unit_len()`, in `term_aux.c`, where
  the units are made. The parser of the console is not the place for it: it
  knows what the sequences do, and the serial terminal has none. The `TODO.md`
  entry about the keyboard's echo is gone. The interactive test
  `tty_write_keys` types while a program writes: before this step, it left `;1H`
  on the screen. The test for a serial console comes with step 4, as until then
  its echo waits for the whole write.
- 2026-12-28, step 1, the driver of the serial ports first. COM1 and COM3 have
  the same IRQ, and when both had an interrupt, COM3 had no input: the first
  handler ended the walk, and the interrupt controller of a PC does not tell a
  second time. That was there before this work. It would have been worse with
  decision 7, as a port that holds its bytes back has always an interrupt
  pending. Now the interrupt of a port is off from when it comes until its bytes
  are read, and one handler looks at both ports. The counter of the jobs is
  gone. The test is `both_ports`, in `tests/serial/two_ports`: the VMs of the
  tests in that directory have a second serial port, on a PC only.
- 2026-12-28, step 1, with decision 7. The driver of the serial ports asks
  before it takes a byte, with `tty_wants_input()`, and nobody sleeps for room
  anymore: `output_cond`, the `block` argument and the loop are gone. After a
  no, the interrupt of the port stays off, and what the tty calls turns it on:
  the bytes that are there raise it, and all begins again from there. That's
  instead of a job in the queue. Problem 8: `long_line` passes. `full_input`
  asked for problem 9, that stays, and is not there anymore. The new test
  `paste` types 9 KB in one go, for a program that reads and for one that comes
  later: it passes also before this step, as the thread waited for room.
  `held_port` does not: it has a program that reads from COM3 while the console
  is full. Two more things than in the section about the design. A change of
  the termios calls the driver too: when the buffer is full of bytes with no
  end of line and a program turns ICANON on, there is nothing to read anymore,
  and only who types can go on. And a panic calls it in any case, as the thread
  of the driver does not run anymore.
- 2026-12-28, ESC c, after decision 6 was changed. From a program's output, it
  resets the terminal and nothing of the tty: the termios, the input and the
  mode of the keyboard stay as they are. As the standards say, and as the
  consoles of Linux and FreeBSD do, read in their sources. The unit tests that
  used it to have a new tty call `reset_tty()`. BusyBox's `reset` runs `stty
  sane` after it, and so it still gives back a shell that works: that is in the
  interactive test `tty_modes`.
- 2026-12-28, the review of steps 1 to 3, by the architect. The section "A
  source that can hold its bytes back" is rewritten: the port's interrupt is
  off while it is held, and the tty's call turns it on (the first design, a
  pending interrupt and a queued job, made the other port of the same IRQ
  deaf). Decision 6 is changed and done. The HTML document is Draft 5.
- 2026-12-28, the debugger that runs after a panic, found while testing step
  1 with a planted panic: a typed line could stay unread until the next key,
  on both architectures. In panic the driver's work runs in the interrupt
  handler, so its signal could come between the reader's look and its halt.
  Now, in panic, a signal is counted and the wait halts only if none came
  since the last wait returned (`kcond_wait_in_panic()`,
  `enable_interrupts_and_halt()`). With -pk a panic no longer turns the VM
  off before the debugger, so there is a serial test for it: `debugger`, in
  `tests/serial/panic`.
- 2026-12-28, the same debugger, in CI: that test failed in two riscv64 jobs
  (GCC 12.4 with UBSAN). In panic the interrupt handler did the driver's
  whole job, and so it changed the ring while the reader was taking a line:
  updates of the count of the line ends were lost (lines left unread), or of
  the count of the bytes (an assertion, and a second panic). Reproduced with
  CI's image: 21 runs of 160. Fixed by design: in panic the handlers queue
  their job as always, and the task runs the queued jobs when it waits; the
  panic branches of the serial and keyboard drivers are gone, and the jobs
  queued before the panic are dropped. The test also checks that no echo
  lands inside an answer.
- 2026-12-28, before step 4: a unit of a write does not end inside a character
  of UTF-8 either. The design did not have this. Up to here, the echo of a
  serial tty waited for the end of a write, and only printk() could be in the
  middle of a character. From step 4 on, each key typed during a write could
  break one on the terminal of the other side.
- 2026-12-28, step 4, the echo. It takes no lock on a serial tty either, and
  `term_echo_in_unit()` is gone. Problem 2. The serial test `write_keys` types
  during writes of 52 KB. At most, an echo comes 160 bytes after its key on
  i386, 220 on riscv64, and 1300 on i386 without KVM. Before, each of them came
  between two writes. Not changed, and not in the design: a signal does not end
  a write that is in progress. Ctrl+C is handled at once, but a program that
  writes 64 KB in one go on a real serial line still ends when the write does,
  up to 5.7 seconds later.
- 2026-12-28, step 4, the erase. `undo_echo()` is one unit that takes no lock,
  and returns how many echoes it has undone. The tty takes back that many
  characters in the same section: N7 holds for an erase from here on. WERASE is
  two steps, the blanks and the word, with no state in between. Between two
  sections of a long erase, a serial tty can give way to a thread with a higher
  priority; the keyboard cannot, as its bottom half has the preemption disabled
  for the whole key.
- 2026-12-28, the review of step 4, by the architect: accepted, three
  commits. Two things that the design did not have. A unit of a write does
  not end inside a character of UTF-8 either: without the wait, any key
  typed during a write could break one on the terminal of the other side.
  And "Ctrl+C during a long write: at once" is true for the echo and for the
  signal, not for the end of the write: reported to the owner as open. One
  question about the caller is left in the erase: between two sections it
  calls the scheduler if the preemption is enabled and somebody asked for
  the CPU, as a write does between two units; the keyboard has the
  preemption disabled for the whole key.
- 2026-12-28, after step 4: a signal, or a stop, ends a program's write on a
  terminal after a unit. Decided by the owner. Measured on Linux 7.3, on a
  pseudo terminal that nobody reads: with some bytes written, write() returns
  how many, with any handler and also after SIGSTOP or Ctrl+Z and SIGCONT; with
  none, it fails with EINTR after a handler, and starts over with SA_RESTART and
  after a stop. The second half is not like that here, on purpose: Tilck does
  not start a system call over, so the first unit is always drawn, and a write
  never fails for a signal. In `write_keys`, on both architectures, no byte of
  the text comes after the echo of Ctrl+C or of Ctrl+Z, and `fg` writes the
  rest.
- 2026-12-28, step 5. The line is the last `line_len` bytes of the ring, with
  `line_undo[]` for them only; the echo is drawn first, and a key is one section
  for any driver. Problems 1 and 3. The random test against the model passes
  as it was. A hole in the order of the steps: the values are only for the
  line, so an erase cannot reach what was typed before ICANON came on already
  from here on. That's one half of problem 6; the other half, reading it at
  once, is still for step 6. Until step 6 there are also the count of the line
  ends and its recount. When a new line end is in the middle of the line, the
  recount makes the line shorter, and moves its values: that goes away with it.
  The erase of a long line ends the section of the key after each draw unit, on
  a serial tty: a KILL of 1023 characters on a real line would be a quarter of a
  second with the preemption disabled.
- 2026-12-28, the review of step 5, by the architect: accepted, one commit.
  CI was green before it on both branches: all eleven workflows on master at
  `a356ea707` (the kernel ones a second time on the images that Actions
  rebuilt), and the three kernel ones on exp-work at `75dd27dea`, with step 4
  and the write that a signal ends.
- 2026-12-28, step 6. What can be read is `elems - line_len`: the count of the
  line ends, its recount and the line end that takes the place of a character
  are gone. The last free place is for the end of a line. Problems 4, 5, 7, and
  with step 5 all of 6. The model of the random test changes in two places, for
  a full buffer: `add()` and `reply()`. Its changes of ICANON come with step 7,
  when the end of a line is recorded. A change of the termios can't end a
  refusal of `tty_wants_input()` anymore: nothing that can be read goes back to
  the line. The tty still calls the driver there, which asks and is refused
  again, so that nobody has to know that.
- 2026-12-28, before step 7: the measure on Linux 7.3, on a pseudo terminal. ^D
  is the VEOF character, "off" and "on" are changes of ICANON, and each string
  is what one read() of 64 bytes gets.

  | typed, and then | Linux |
  |---|---|
  | with ICANON: `abc^D`, off | `abc\0` |
  | with ICANON: `^D`, off | `\0` |
  | with ICANON: `abc^Ddef\n`, off | `abc\0def\n` |
  | without: `abc`, on | `abc`, at once |
  | without: `abc`, on, `def\n` | `abc`, `def\n` |
  | without: `ab\ncd`, on | `ab\ncd` |
  | without: `a^Db`, on | `a^Db`: it's data |
  | with ICANON: `abc`, off, on, ERASE, `d\n` | `abc`, `d\n` |
  | with ICANON: `one\ntwo\n`, off, on | `one\ntwo\n`: one line |
  | with ICANON: `one\n`, off, `xy`, on | `one\nxy`: one line |
  | with ICANON: `abc^Ddef\n`, off, on | `abc\0def\n`: one line |
  | with ICANON: `abc^D`, off, on | `abc` |
  | VEOL is x: `axb\n`, VEOL is 0 | `ax`, `b\n` |
  | `axb\n`, VEOL is x | `axb\n` |
  | `ax`, VEOL is x | nothing yet, then `ax\n` after Enter |
  | `abc^D`, VEOF is y | `abc` |
  | VEOF is y: `aby`, VEOF is ^D | `ab` |

  Three rows are not what the section "The end of a line: recorded when typed"
  says: the ones with "one line". Linux forgets where the lines end when ICANON
  comes on, and all that is pending is one line. Here, the lines would stay the
  ones that were typed. Step 7 waits for a decision on that.
- 2026-12-29, the review of step 6, by the architect: accepted, one commit. And
  the owner's decision on those three rows: as Linux. When ICANON comes on, the
  marks of before are cleared and all that is pending is one line. The same rule
  for the byte of an end of file: 0, as on Linux. The architect had proposed to
  keep the lines as they were typed, with no design reason that holds. Decision
  3, the section "The end of a line: recorded when typed", the transitions and
  N4 say it now.
- 2026-12-29, step 7: more measures on Linux 7.3, on a pseudo terminal, as in
  the table above. `0` is a byte 0 that is typed as data (Ctrl+@).

  | typed, and then | Linux |
  |---|---|
  | without ICANON: `ab0`, on | `ab` |
  | without: `0`, on | an end of file |
  | without: `a0b`, on | `a\0b` |
  | without: `a00`, on | `a\0` |
  | without: `ab0`, on, `c\n` | `ab`, `c\n` |
  | with ICANON: `ab0\n` | `ab\0\n` |
  | with ICANON: `ab0`, off, on | `ab` |
  | with ICANON: `^D`, off, on | an end of file |
  | with ICANON: `^D^D`, off, on | `\0` |
  | with ICANON: `abc^D^D`, off, on | `abc\0` |
  | with ICANON: `abc^D`, off, `d`, on | `abc\0d` |
  | with ICANON: `one\ntwo\n^D`, off, on | `one\ntwo\n`, and no end of file |
  | with ICANON: `one\ntwo\n`, off, on, reads of 5 | `one\nt`, `wo\n` |
  | with ICANON: `one\ntwo\n`, off, on, `three\n` | `one\ntwo\n`, `three\n` |
  | `one\ntwo\n`, the same termios again, or ECHOE off | `one\n`, `two\n` |
  | `one\ntwo\n`, TCSAFLUSH | nothing |

  So on Linux a 0 that comes last when ICANON comes on is an end of file, also
  when it was data. That's what one mark gives, with no case of its own.
- 2026-12-29, step 7, two commits. The first one: only `tty_set_termios()`
  changes the termios. The second one: the marks. Problem 14. One mark for each
  place, and the end of file is a marked 0. When ICANON comes on, a loop leaves
  a mark only on the last byte. The reader does not look at the special
  characters anymore. The random test against the model has the switches of
  ICANON, as promised at step 0. The serial test `type_ahead` is what happens in
  real use: a command and its lines, typed while another program runs.
- 2026-12-29, the review of step 7, by the architect: accepted, two commits.
  One effect in real use: a Ctrl+D that is typed ahead, and that the shell
  reads with its line editor, is a 0 now, and BusyBox's shell ignores it.
  Before, it ended the shell. The same shell gets the same byte on Linux.
- 2026-12-29, step 8: the measure on Linux 7.3, on a pseudo terminal without
  ICANON and with VTIME 0. A read() is of 64 bytes, if not said. "Ready" is what
  poll() and select() say.

  | VMIN | what is there | Linux |
  |---|---|---|
  | 1 | `abcdef` | ready; `abcdef` |
  | 1 | `abcdef`, read() of 3 | `abc`, `def` |
  | 1 | nothing | not ready; it waits, or EAGAIN with O_NONBLOCK |
  | 5 | `abc`, then `d`, then `ef` | not ready; it waits, then `abcdef` |
  | 5 | `abc`, read() of 3, or of 2 | `abc`, or `ab`, at once |
  | 5 | `abcdefgh` | ready; `abcdefgh` |
  | 5 | `abc`, O_NONBLOCK | `abc`, then EAGAIN |
  | 0 | nothing, O_NONBLOCK or not | not ready; 0 |
  | 0 | `abc`, O_NONBLOCK or not | ready; `abc` |
  | 255 | 254 bytes, then one more | not ready, then ready |
  | 1, 0, or 64 | 200 bytes, read() of 256 | 200 bytes |
  | 65 or more | 200 bytes, read() of 256 | 64 bytes |

  And a read() that waits already, while something changes:

  | it waits with | then | Linux |
  |---|---|---|
  | VMIN 5, `abc` there | VMIN is 1, `d`, `e` | it waits up to `abcde` |
  | VMIN 1 | VMIN is 0, `a` | it waits, then `a` |
  | ICANON | off, with VMIN 0, `a` | it waits, then `a` |
  | VMIN 1 | ICANON, `a`, Enter | it waits, then `a\n` |
  | VMIN 5, `abc` there | a signal | `abc` |
  | VMIN 5, `abc` there | another read(), O_NONBLOCK | EAGAIN for that one |

  All the rows are the same here, but for three. With VMIN over 64, a read() on
  Linux returns 64 bytes, and not even as many as VMIN: here it gets all of
  them. And the last two: on Linux, who waits has taken the three bytes already.
  Here they stay in the terminal until there are five. So a signal gives EINTR
  and the bytes are for the next read(), and another reader finds them.
- 2026-12-29, step 8. Problems 12 and 13. How many bytes a read() waits for is
  min(VMIN, size), decided when it begins. That also closes a case that nobody
  had seen: a program that sets VMIN to 0 gave a false end of the file to the
  others that were waiting. The system test `tty_vmin` has the readers that
  wait, and `paste` has a part with ICANON off.
- 2026-12-29, the end of the work. The functions of the ring that only the tty
  used are gone. This file was read again next to the code, from its top. What
  was not true anymore: the undo of a dropped echo in `tty_type()`, the reason
  why the driver is called on a change of the termios, and the lists of what is
  not proven, of the tests and of what is out of this work. Problem 6 is gone
  only for what was typed before ICANON came on: a reply is still a part of the
  line, by decision 5. "The design now", in `tty-canonical-editing-redesign.md`,
  has the whole input side now.
- 2026-12-29, the review of step 8 and of the whole, by the architect:
  accepted, three commits. The two differences of a `read()` that waits for more
  than one byte stay: they come from the design, where a reader that sleeps has
  taken nothing, and a program finds the bytes with its next `read()`. CI was
  green on `87504de86`, with steps 6 and 7.
