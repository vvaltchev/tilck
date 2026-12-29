# TTY canonical line-editing redesign — plan & post-mortem

## The design now (2026-12-29)

This section is about the input side of a tty as it is: what is typed, its echo,
the editing of a line, and what a program reads. Its design, with the reasons,
the measures on Linux and the log of the work, is in `tty-input-design.md`.

What follows this section is the history: how the line editing got to work, and
what went wrong before that. Two parts of it are not true anymore:

- The way in which an erase reached the screen. The tty wrote the erase
  character itself on the terminal, as if it was text, and the console's parser
  took that byte for an erase. So a program that wrote the same byte erased text
  too, `stty erase` changed what the bytes of the programs did, and a serial
  terminal, which has no parser, erased nothing.
- The map of the tabs (`tabs_buf`). It had a byte for each cell of the screen,
  to know where a typed tab began. The terminal says that by itself now.

**The way of a byte**, from who types to who reads. It's all in
`kernel/tty/tty_input.c`, but for the two ends.

```
 keyboard      --> its worker thread --+
                                       +--> a key --> the input --> read()
 serial ports  --> their one worker  --+      |       of the tty    poll()
                   thread                     v           ^
                                        its echo, on      |
 a program that asks something,         the terminal      |
 as where the cursor is  --> the terminal replies --------+
```

- A driver gives each byte to `tty_send_keyevent()`. The keyboard gives keys to
  `tty_keypress_handler()`, which makes bytes of them: an arrow is an escape
  sequence, so more than one. In the medium raw mode, they are the scancodes.
- CR and NL are changed first, as IGNCR, ICRNL and INLCR say.
- Then the special characters: `tty_ctrl_handlers[]` has what each one does.
  The ones that send a signal have their echo, empty the input, unless NOFLSH is
  set, and send it. The ones that erase change the line.
- Any other byte goes to `tty_type()`: if there is room for it, its echo is
  drawn, and then it's stored in the input. When it ends a line, or without
  ICANON, the readers can take it.
- A terminal that a program has asked something, as where the cursor is, replies
  with `tty_send_reply()`. It's input as if somebody had typed it, but with no
  echo and no special characters. With ICANON, it's a part of the line that is
  being typed: a program that wants a reply turns ICANON off before.

The input is a ring of 1024 places, the length of the line that is being typed,
and what undoes the echo of each byte of that line. Nothing is allocated while a
key is handled. All of that changes only in sections with the preemption
disabled, that never sleep. No interrupt handler does it. With one CPU, there is
no need for a lock. In a panic no thread runs, and the only task there is runs
the jobs of the drivers while it waits: the code is the same.

**The line discipline owns the line.**

- The line that is being typed is the last bytes of the input ring: `line_len`
  is how many they are. No reader takes them. All the bytes before them are for
  the readers, and nobody can edit those. When the end of the line is typed,
  `line_len` is 0: the line is for the readers, and the next one is empty.
- Without ICANON there is no line: each byte is for the readers as soon as it's
  typed. When ICANON goes off, what was typed of the line is too. So, a switch
  never hides something from the readers, and an erase never reaches what was
  typed before it.
- Where a line ends is recorded when its end is typed. Each place of the ring
  has a byte and a mark, `struct tty_input_elem`: the two are stored, read and
  taken back together. A marked byte is the end of a line. If it's 0, it's an
  end of file, which is not data. A reader with ICANON stops at the first mark,
  and does not look at the termios: another VEOL or VEOF is only for what is
  typed after it. A reader without ICANON does not look at the marks, and gets
  the 0.
- When ICANON comes on, all that nobody has read becomes one line, no matter
  how it was typed: only its last byte has a mark. That's what Linux does. See
  `tty_inbuf_on_termios_change()`. A shell with a line editor turns ICANON off
  and on around each command: so, the lines that were typed ahead for a program
  come with one `read()`.
- Only `tty_set_termios()` changes the termios. It knows the old ones and the
  new ones, so nobody has to remember if ICANON was on.
- ERASE takes its last character back. WERASE takes back the last word: the
  blanks at the end, spaces and tabs, and then what is there up to the previous
  blank. KILL takes back the whole line. They are editing commands, handled
  with the other special characters: they never go in the ring, so no program
  reads them.
- For each byte of the line, `line_undo` has what it takes to undo its echo: 16
  bits, that come from the terminal, and that only the terminal understands.
  It's 0 for what was never echoed: the reply to a query, or what was typed with
  ECHO off. The flags of the termios can change in the middle of a line: that
  does not matter.
- What a program writes changes nothing of all this. ESC c resets the terminal:
  the screen, the cursor, the colors, the character sets, the tab stops, the
  scroll region and the modes. The termios, the input and the mode of the
  keyboard are of the tty: they change with an ioctl, as `stty sane` does.

**The terminal says what each echo has done, and undoes it.** There are two
operations for that in `struct term_interface`: `echo()` draws what a typed byte
shows, and returns those 16 bits, and `undo_echo()` gets them back, for the last
byte first. One call can have many of them, and it's one draw unit: the terminal
undoes as many as it can, and returns how many. In the same section, the tty
takes back that many characters of the line. So the line and what the screen
shows of it go away together. The erase of a long line, by WERASE or KILL, takes
many of those sections. See `tty_take_back()`.

Why like that: the discipline knows no column, and what an echo does depends
on it. A tab takes from none to all of the cells of a row. A character can be
the one that goes on the next row or, without the autowrap, one that goes over
the last cell and has no cell of its own. A backspace that is echoed as it is
moves the cursor by none, one or two columns. The terminal knows all that when
it happens: later, nobody can tell. The first design looked for it later, in the
map of the tabs. That was only for the tabs, it had to follow each change of the
screen, and it cost a store in memory for each character that anybody wrote.

**What a read gets.** With ICANON, a line, or the part of it that it asks for.
Without it, all that is there, up to what it asks for, when there are VMIN bytes
at least. It never waits for more than it asks for, and with O_NONBLOCK one byte
is enough. With VMIN at 0 it does not wait, and returns 0 when there is nothing,
while poll() and select() say that there is nothing to read. How many bytes a
read waits for is decided when it begins, as on Linux: the ones that sleep
already don't care about a new VMIN. Until there are enough, the bytes stay in
the terminal: a reader that sleeps has nothing of its own. So a signal gives
EINTR, and the next read finds them.

**What is not there.** VTIME: it's as if it were 0. START and STOP, with IXON:
they are taken out of the input, and do nothing. REPRINT and LNEXT, the same.
ECHOPRT. IUTF8: an erase takes back one byte, also of a character that has more
of them.

**A reader sleeps until there is something for it**, with no timeout. It looks
at the input and goes to sleep in one section with the preemption disabled.
Whatever can give something to read wakes up all the tasks that wait, in a
section too: the end of a line, any byte without ICANON, a change of the
termios. SIGCONT wakes a reader up as well, as it can be in the background after
a stop. See `tty_read_int()`.

**A line can always be ended.** The last free place of the ring is only for a
byte that ends a line. So the longest line has 1023 characters and its end, and
the program gets just what has an echo. See `tty_inbuf_has_room()`.

**Nobody sleeps for room.** A byte that does not fit is dropped, and has no
echo. But a serial port can hold its bytes back: they stay in the UART until its
driver reads them. So, the driver asks before it takes each one, with
`tty_wants_input()`. The answer is no when there is no room and there is
something to read, as a reader can make room. Then the job of the driver is
over, and the tty calls the driver when a reader takes something, when the input
is flushed, or when the termios change. If the buffer is full of a line with no
end, no reader can take anything, and the answer is yes: what does not fit is
dropped, while the end of the line, an erase and a signal go through. The
keyboard does not ask, and neither do the replies of the terminal: they cannot
wait.

**A key is one step**, for any driver: a section with the preemption disabled,
from the look at the termios on. The echo is drawn first, and then the byte goes
in the ring together with what undoes that. So nobody ever sees one of them
without the other, and the termios don't change in the middle of a key. Only the
erase of a long line takes more than one section. That's because of its drawing:
on a real serial line, up to a quarter of a second. Between two of them, a
serial tty gives way to a thread with a higher priority.

One thing can happen inside the echo. With ECHOCTL off, a typed byte can be the
last one of a query for the terminal, and then the reply comes from there: it's
in the input before that byte. If it leaves no room for the byte, that is
dropped. See `tty_type()`.

**No echo waits for a program's write**, and no erase of it. Each is a draw unit
that takes no lock, on both terminals. During a write, it's drawn between two
units of it: they have 80 bytes at most on the screen, and 64 on a serial line.
So a key is handled when it comes, Ctrl+C too, and one thread is enough for the
four serial ports. On the other hand, during a write of more than one unit with
no newline, a typed key can be echoed in the middle of that text, on both.

**A signal ends a program's write**, and so does a stop, after a unit. The
program gets how much was drawn, and writes the rest if it's still there. So
Ctrl+C and Ctrl+Z don't wait for a long text on a slow line. At least one unit
is always drawn: a write never fails for a signal, as nothing here would start
it over. It's the tty that asks for all that, for a program's write: see
`tty_write_int()`. The messages of the kernel are all drawn, also when the
current task has a signal pending.

**A unit never ends inside an escape sequence**, so an echo does not break one.
Neither does what printk() writes, on a serial line. When a unit would end
there, it ends before the sequence, which begins the next one: that's
`term_unit_len()`. It looks at the frame of the sequences, as the standards give
it, and not at what they do: so it's the same for the two terminals, and for a
sequence that nobody knows. The same goes for a character of UTF-8, which has up
to four bytes. Our console draws a cell for each of them, but the other side of
a serial line can draw a character. Two cases are left. A sequence that is
longer than a unit is cut: in practice it's a control string, as the title of a
window, that draws nothing. And a program can split a sequence, or a character,
between two writes: then, an echo can go in the middle.

**What comes back from outside is checked.** A program can write on the terminal
in the middle of a line, and then the cursor is not where the line has left
it. A value that does not fit with where the cursor is does nothing, and no
value takes the cursor, or a write, out of the screen. In those cases:

- a character clears as many cells as it had, before the cursor. A tab moves the
  cursor back by the columns that it had, also when the program has written over
  its cells
- when the cursor is in the first column, nothing is erased: the row above is
  not a part of the line, unless the terminal has said so

The video terminal (`modules/console/term_echo.c.h`):

- For the cells: how many (1 or 2), if the first one was after a full row, and
  the colors that they had before. The cursor goes back also to the end of the
  row above, and is there as it was: the next character goes on the next row.
- For a move: by how many columns, on which side, and if it was down by a row.
- What an escape sequence does, when it's typed with ECHOCTL off, is not undone.
  Neither is the change of charset of SO and SI, nor the text that was under the
  echo: a character that is typed over another one leaves an empty cell.
- The tab stops (ESC H, CSI g) only say where the next tab goes.

The serial terminal (`modules/serial/serial_term.c`):

- It has the same, without the colors, from the column that it keeps track
  of. It knows it from the bytes that it sends. It counts on 80 columns, on a
  tab stop every 8 of them, and on one in the last column.
- It sends backspace, space, backspace for each cell. After the 80th cell of a
  row, the cursor of the other side is still there, or after it when that
  terminal is wider: to erase that cell, it sends its number and an erase of the
  rest of the row, which is right for both.
- After an escape sequence or a byte over 127, it does not know the column until
  the next CR: then a tab, or a backspace, counts as one column.

The serial terminal cannot know how wide the other side is, and on a wider one
the row goes on where our count begins again. So, its erase is exact only in
part (`TODO.md` has an entry for asking the other side its size). Here, the
columns are from 0. It's exact for:

- a line of text and tabs that stays within the first 80 cells of a row, on 80
  columns or more. With more than 80, no tab from the column 72 on
- text without tabs up to the 159th cell, on a wider terminal, when it does not
  get to the last column there, and does not go on again after an erase that
  took it back before the 80th cell

On a wider terminal, it's not exact for:

- a tab typed in the columns 72 to 79. There, it goes to the stop at 80, while
  79 is the last column for us. Its erase is one backspace less than it takes: 7
  of them from 72, 1 from 78, none from 79. After the 80th cell, a tab goes to
  88, and its erase is nothing
- the 160th cell of a line, and each 80 after that. Its erase is `ESC [80G`,
  `ESC [K`, as for the 80th: the cursor goes to the column 79, and the cells
  from there on are erased
- the cell in the last column there, as the 100th with 100 columns. Its erase is
  backspace, space, backspace, that erases the cell before that one
- what is typed after a line of more than 80 cells was erased up to a cell
  before the 80th: our column is not the one there, up to the next CR. After 120
  cells and 79 erases, for example, a tab goes from 41 to 48, and its erase is 8
  backspaces. With 80 more characters in place of the tab, the erase of the last
  one is the one of the 80th cell

And, on exactly 80 columns, for:

- a line longer than 80 cells: only what is in its last row is erased, as a
  backspace does not go up
- a backspace, or a carriage return, typed after the 80th cell with ECHOCTL off.
  Its erase is `ESC [81G`, that leaves the cursor on the last cell: the next
  character is written over that one, and not in the next row

These cases come from the model of the other side in the unit tests, and not
from a real terminal.

**The flags** (termios(3)). The line changes in the same way in all of the
cases: the flags tell what is shown, when there was something to erase.

| Character        | Flags                          | What is shown             |
|------------------|--------------------------------|---------------------------|
| any of the three | no ECHO                        | nothing                   |
| ERASE, WERASE    | ECHO, ECHOE                    | the erase, as above       |
| ERASE, WERASE    | ECHO                           | the character: `^?`, `^W` |
| KILL             | ECHO, ECHOE, ECHOK, ECHOKE     | the erase, as above       |
| KILL             | ECHO, ECHOK, not all the other | `^U` and a new line       |
| KILL             | ECHO, not ECHOK                | `^U`                      |

ERASE and KILL are recognized with ICANON, and WERASE with ICANON and IEXTEN.
Otherwise, they are characters as any other. ECHOPRT is not supported: it's
accepted, and it does nothing.

---

## The history

Status: **RESOLVED (2026-06-05)** — implemented on `exp-work`, verified live and
across configs. See the RESOLUTION section directly below; the rest of the
document is kept as the post-mortem and reference.

This document is the spec / post-mortem. It is intentionally exhaustive.

---

## RESOLUTION (2026-06-05)

Step 0 (verify-first) found the real root cause, and it was **not** a
fundamental architecture problem: the ~250 ms ring drain was a **regression from
my own commit `6a10c2cbb`** ("Fix lost-wakeup race in tty_read_int()"). That
commit swapped `KCOND_WAIT_FOREVER` for a ~250 ms timeout but kept the 2019 wait
predicate `tty_inbuf_is_empty()`. Under `FOREVER` a canonical reader only ever
woke on a *delimiter* signal (`input_cond` is signalled only on a line delimiter
in canonical mode), so regular chars accumulated in `input_ringbuf` until ENTER.
With the periodic timeout the reader wakes every ~250 ms and the loose
"ring non-empty" predicate drains the half-typed line into `read_buf` early.

Q1 confirmed it live: slow backspace edited only the screen (`cat` got `abc` for
`ab`+pause+⌫+`c`); fast backspace edited the buffer (`cat` got `gi`).

**Fix** (the `[tty] tty_read_int: wait for data-ready` commit): wait on
`tty_read_ready_int()` (the real read-ready
condition == exactly what `input_cond` signals: a completed line in canonical,
`VMIN` in raw) instead of `tty_inbuf_is_empty()`, in both the block loop and the
`O_NONBLOCK` `EAGAIN` gate. `input_ringbuf` again holds the whole canonical line
until ENTER, so VERASE/backspace edits it reliably.

With the foundation correct, the first attempt's commits are **correct as
written** (the `if (ret)` erase bound is reliable now, so `col_offset` removal
works). They were re-applied on top of the fix and **verified LIVE** — the step
the first attempt skipped:
- `^A` control char + ⌫ → both caret cells erased; `cat` got the line without it.
- tab + ⌫ → tab byte dropped, cursor jumps the full tab width.
- extra ⌫ at the input start → no-op, prompt/previous line untouched (no col_offset).
- 90-char wrapped line → erased across the wrap.

plus 102 console gtests, i386 release+UBSAN, riscv64+UBSAN, style clean, and the
interactive suite (tracing/vim1/vim2/ls, which require `BOOT_INTERACTIVE=0` +
`MOD_fb=1`).

So §6.1 (the discipline column tracker) and §6.3 Option B turned out
**unnecessary** — the single predicate fix restored the reliable ring and
everything else fell out. §11's lesson stands: the gtests are blind to this
(they drive the discipline synchronously, with no `read()` draining), so live
testing was essential.

The first attempt (reverted, not retained as a branch) is summarised in §2; its
corrected versions are this series' current `[tty]` / `[console]` commits.

---

## 1. Goal

Make Tilck's canonical-mode line editing correct and Linux-faithful, and remove
the `col_offset` hack from the **video term** — moving any needed input-position
tracking into the **tty line discipline** (this was the user's explicit
preference: *"if col_offset needs to stay, but moved into the tty file, that's
great"*).

Concretely, the end state should deliver, with no per-cell screen metadata
waste and no regressions:

1. **Control-char caret erase.** A control byte echoes in caret notation
   (`^X`, two cells) under `ECHOCTL`. Backspacing it must clear **both** cells,
   not leave a stray `^`. An UP-arrow (`ESC [ A`, echoed `^[[A`) must erase
   cleanly with three backspaces.
2. **Exact tab erase.** Backspacing a tab must return the cursor to exactly
   where the tab began (better than Linux, which re-derives and can overshoot).
3. **Tab marks consistent across scroll/clear** (no stale marks on reused rows).
4. **Backspace wraps to the previous row** for a line that wrapped.
5. **`col_offset` removed from the video term** (the user's main ask), replaced
   by a reliable mechanism that does **not** depend on `input_ringbuf`.

NON-negotiable constraints (from CLAUDE.md): boot time sacred, hot-path latency
sacred, BSD-2-Clause originality (reimplement n_tty ideas from scratch, never
copy Linux code/identifiers), Tilck coding style.

---

## 2. The failed attempt (what was tried)

The first attempt was five commits (reverted, then re-applied correctly after
the fix — see RESOLUTION). What each did:

- **C1** — `[tty] canon mode: erase caret-echoed control chars fully`.
  Rewrote `tty_inbuf_drop_last_written_elem()` to (a) *unwrite first* to recover
  the dropped byte via `ringbuf_unwrite_elem(&input_ringbuf, &c)`, then (b) echo
  VERASE `tty_echo_width(c)` times **only `if (ret)`** (only if a byte was
  actually unwritten). Added helpers `tty_char_echoed_as_caret()` /
  `tty_echo_width()`. **This is the commit that broke backspace** — see §4.
- **C2** — `[console] store tab width in tabs_buf; drop the col_offset
  hack`. Changed `tabs_buf` from `bool*` to `u8*`, stored the tab's *width* at
  its last cell, made the term backspace jump back by that width, and **deleted
  `col_offset` entirely** (field, `term_action_set_col_offset`, the
  `a_set_col_offset` opcode, the `set_col_offset` term-interface slot + serial
  no-op, and the discipline's `set_col_offset(-1)` call in `tty_read_int`).
- **C3** — `[console] keep tabs_buf consistent across scroll and clear`.
  `buf_copy_row()`/`ts_buf_clear_row()` carry the tab row; main scroll shifts
  `tabs_buf` up one row.
- **C4** — `[console] backspace wraps to the previous row`. Term
  backspace, at the left margin, steps to `(r-1, cols-1)`.
- **C5** — `[tests] console: cover canonical line-editing end to end`.

All 304 gtests passed. i386 release+UBSAN and riscv64+UBSAN built clean.
Interactive regression (tracing/vim/ls/dp) passed. **And backspace was still
broken** — because the gtests and those regressions never exercise the real
canonical-erase path (see §8). The user caught it immediately on real hardware
behaviour.

---

## 3. The canonical input architecture (verified facts)

All paths in `kernel/tty/tty_input.c` unless noted. Function names are stable;
line numbers drift — search by name.

### 3.1 Keypress → discipline

- `kb` IRQ → `tty_keypress_handler_int()`. If `ke.print_char == 0` it's a
  non-printable key → `tty_handle_non_printable_key()` (arrows etc. emit an ANSI
  seq). Backspace has `print_char == 0x7f` (non-zero) so it goes the normal way.
- → `tty_send_keyevent()` → CR/NL translation → `tty_handle_special_controls()`
  (signals: VINTR/VEOF/VSUSP… — **not** VERASE) → if `ICANON`,
  `tty_keypress_handle_canon_mode()`.
- `tty_keypress_handle_canon_mode()`:
  ```c
  if (c == c_cc[VERASE])
      tty_inbuf_drop_last_written_elem(t);   // erase path
  else {
      tty_inbuf_write_elem(t, c, block);     // writes input_ringbuf + echoes
      if (line_delim) { end_line_delim_count++; kcond_signal_one(input_cond); }
  }
  ```
  KEY: **VERASE is consumed here. It is never written to `input_ringbuf`.** So
  the read path (below) never sees a VERASE byte.
- `tty_inbuf_write_elem()` writes the byte to `input_ringbuf` **and** echoes it
  via `tty_keypress_echo()`. Regular chars **do not** signal `input_cond`.

### 3.2 Echo → term

- `tty_keypress_echo(t, c)`: `ECHONL`/`ECHO` gates; in `ICANON`: VEOF skipped;
  `ECHOK`+VKILL; **`ECHOE`+(VERASE|VWERASE) → writes the raw VERASE byte (0x7f)
  to the term** and returns; else caret branch
  `(c < ' ' || c == 0x7F) && ECHOCTL && c != '\t','\n',VSTART,VSTOP` → writes
  `"^" , c+0x40`; else writes `c` literally.
- The term's filter dispatches the written byte. `tty_update_default_state_tables()`
  (`modules/console/console_def_state.c.h`) sets, dynamically,
  `def_state_funcs[c_cc[VERASE]] = tty_def_state_verase` (overrides the static
  `def_state_funcs[0x7f] = tty_def_state_ignore`). `tty_def_state_verase` emits
  `term_make_action_del_prev_char()` → `a_del_generic`/`TERM_DEL_PREV_CHAR` →
  `term_action_del()` → `term_internal_write_backspace()` in
  `modules/console/video_term.c`. So the **screen erase is driven by echoing
  the VERASE byte to the term**, not by the unwrite.
- `'\b'` (0x08) is separately `def_state_funcs['\b'] = tty_def_state_backspace`
  → non-destructive `move_cursor_rel(0,-1)`. Different from VERASE.
- The term action queue runs the per-char filter + action and finally
  `move_cursor(t->r, t->c, …)` once at the end of the write action
  (`modules/console/term_actions.c.h`, end of `term_action_write`). A backspace
  that changes `t->r`/`t->c` redisplays the cursor correctly.

### 3.3 Default termios (`kernel/tty/tty_ioctl.c`)

`c_lflag = ISIG|ICANON|ECHO|ECHOE|ECHOK|ECHOCTL|ECHOKE|IEXTEN`.
`c_cc[VERASE] = 0x7f`. **ECHOE is on**, so the VERASE echo takes the
`ECHOE`-write-verase branch (not the caret branch). The Backspace key delivers
0x7f, matching VERASE.

### 3.4 The read side — WHERE THE EDITABLE LINE ACTUALLY LIVES

`tty_read_int()` and `tty_internal_read_single_char_from_kb()`:

- A canonical `read()` blocks in `while (tty_inbuf_is_empty(t)) kcond_wait(input_cond,
  …, KRN_TIMER_HZ/4)`. Regular chars **don't** signal `input_cond`, so the
  reader wakes either on a line-delimiter signal **or on the ~250 ms timeout**
  (`KRN_TIMER_HZ/4`; KRN_TIMER_HZ is 250 → ~250 ms).
- On wake, the drain loop
  `while (!inbuf_empty && read_buf_used < TTY_READ_BS && read_single_char(…)) {}`
  moves each byte **out of `input_ringbuf` into the per-handle cooked buffer
  `eh->read_buf`** (`read_single_char` does `read_buf[read_buf_used++] = c`).
  `read_single_char` only special-cases **line delimiters**; it has no notion of
  VERASE (VERASE never reaches `input_ringbuf`).
- `tty_internal_should_read_return()` keeps the cooked line until a delimiter,
  then `tty_flush_read_buf()` returns it to userspace.

**Consequence (the crux):** `input_ringbuf` is a *transient staging buffer*.
Within ~250 ms of typing, the bytes are moved into `eh->read_buf`. So when a
backspace arrives after any pause, **`input_ringbuf` is empty** and the
characters being edited are sitting in `read_buf` — which the discipline's
`drop_last`/`unwrite` cannot touch.

This was confirmed live with a `DBG DROP empty` print: after typing `abc` into
`cat` and pausing, `ringbuf_unwrite_elem` returned `false` (empty ring).

---

## 4. Root cause of the regression

The original `tty_inbuf_drop_last_written_elem()` was:

```c
tty_keypress_echo(t, c_cc[VERASE]);                 // (A) ALWAYS echo → screen erase
ret = ringbuf_unwrite_elem(&input_ringbuf, NULL);   // (B) best-effort unwrite
return ret;
```

It worked because **(A) is unconditional**: every VERASE echoes the VERASE byte
to the term, which always does `del_prev_char` → erases a screen cell. The
**`col_offset` floor in the term** (`term_internal_write_backspace`:
`if (!t->c || t->c <= col_offset) return;`) is what kept that unconditional
erase from eating the prompt. The unwrite (B) is genuinely best-effort: it only
removes the byte if it's still in `input_ringbuf` (i.e. typed within the last
~250 ms).

The flawed C1 changed (A) to fire **only `if (ret)`** — only when the unwrite
found a byte. Because `input_ringbuf` is normally empty by the time you
backspace (§3.4), `ret == false`, so **no echo, no screen erase** → "backspace
does nothing". C2 then removed `col_offset`, so even restoring an unconditional
echo would over-erase the prompt.

In short: **C1 tied the visible erase to a buffer that is drained out from under
the editor, and C2 removed the only reliable erase bound.** The unit tests
passed because they drive the discipline synchronously via `feed_key()`, where
nothing drains `input_ringbuf`, so `ret` is always true — a false-confidence
blind spot (see §8).

Bonus realisation: C1's premise ("recover the dropped byte to size the
caret/tab erase width") is unsound for the same reason — the byte usually isn't
in `input_ringbuf` anymore. Width-sizing must come from somewhere reliable
(§6).

---

## 5. Open questions — VERIFY FIRST, before writing any code

Do these on the **baseline** (`06d6049b`) so we design against reality:

- **Q1 — Does baseline backspace edit the *buffer* or only the *screen*?**
  In `cat`: type `abXc` as `a`,`b`, *pause >300 ms*, backspace, `c`, ENTER.
  Does `cat` echo back `ac` (buffer edited) or `abc`/`ab?c` (only the screen was
  erased)? Repeat with a fast burst (`ab`+BS+`c` within ~100 ms). This tells us
  whether baseline has a latent *buffer* bug for slow backspace (likely yes,
  given §3.4) and whether the design must also fix `read_buf` editing or only
  preserve the existing (screen-correct, buffer-best-effort) behaviour.
- **Q2 — Confirm the ~250 ms drain window** by timing how long after a keystroke
  `input_ringbuf` still holds it (temporary `printk` of `ringbuf_get_elems`).
- **Q3 — Where should width-correct caret/tab erase live?** Options in §6;
  decide after Q1 tells us if the discipline can see the line at all.
- **Q4 — Does `read_single_char` ever need to handle VERASE** (i.e. should
  VERASE be cooked into `read_buf` editing) for a *correct* buffer? See §6
  Option B.

Capture answers in this file before coding.

---

## 6. The correct design

Two concerns that the flawed attempt conflated:

1. **Screen erase + bound** — must always erase the right number of cells and
   never cross the input start. The reliable source of "where input started" is
   the **terminal cursor column at `read()` start**, not `input_ringbuf`.
2. **Buffer edit** — removing the char from the line that `read()` returns.

### 6.1 Bound: reliable input-position tracking in the discipline

Replace `col_offset` (term-side) with a discipline-side tracker, exactly per the
user's "col_offset moved to the tty":

- Add a term-interface getter `get_curr_col()` (the value `vterm_get_curr_col()`
  already computes; just expose it). Used by the discipline at canonical
  `read()` start to learn the input-start column.
- In `struct tty`, track `canon_start_col` (set at read start) and a running
  `echo_col` advanced as bytes echo. On VERASE, only erase while
  `echo_col > canon_start_col`; decrement `echo_col` by the erased width.
- This bound is **independent of `input_ringbuf`** and survives the drain.

Caveat already discovered: wrapping. `echo_col` is a logical column; for lines
that wrapped, the physical column differs. Decide whether to track physical
(mod `cols`, needs `cols` from the term) or accept logical for the v1 and refine
later. For a single-row prompt+input (the overwhelming common case) logical ==
physical.

### 6.2 Width-correct caret/tab erase

The discipline cannot reliably see the bytes (drained). Two viable homes:

- **Term-side (recommended for caret pairs).** Have the term know a cell is the
  2nd half of a caret pair, the way `tabs_buf` knows tab spans. This is small,
  current-screen metadata (the kind already accepted for tabs). Backspace lands
  on the trailing cell and erases the pair. This avoids the discipline needing
  the byte. Reconsider whether a single `u8 cellmeta` map can encode BOTH "tab
  width" and "caret-pair" (e.g. distinct nonzero codes) to avoid two arrays.
- **Discipline-side via `echo_col`.** If the discipline tracks `echo_col` and
  the per-byte echoed width as it echoes (a small per-line width stack reset at
  read start / each delimiter — NOT `input_ringbuf`), it can emit the right
  number of `\b`-equivalent erases. This keeps the term dumb but adds a small
  discipline-side structure. Weigh vs. the user's "no wasted buffer".

Pick after Q1/Q3. The **tab-width-in-`tabs_buf`** idea from C2 (storing width,
`u8` not `bool`) and the **C3 scroll-consistency** work are correct and
**should be salvaged** regardless — they are term-side and independent of the
discipline bug.

### 6.3 Buffer correctness (if Q1 shows it's broken)

If baseline only erases the screen for slow backspace, the *correct* fix is to
make the editable line live in one place until the delimiter:

- **Option A — keep cooking, edit `read_buf` too.** The hard part: VERASE is
  consumed in the discipline and never cooked, and `read_buf` is per-handle
  (the discipline can't reach it). Would require routing erase intent into the
  read path. Complex; likely not worth it.
- **Option B — don't drain until a delimiter.** Make the canonical reader keep
  bytes in `input_ringbuf` until a line delimiter, so all editing (insert +
  VERASE unwrite) happens in one buffer and is always correct. Risk:
  `input_ringbuf` overflow on a very long unterminated line (size `TTY_INPUT_BS`)
  and re-justifying the ~250 ms drain timeout that exists for missed wakeups.
  This is the cleanest model but touches `tty_read_int` carefully. **Probably
  the right long-term direction**, but verify the timeout rationale
  (`kb_worker_thread` missed-wakeup comment in `tty_read_int`) before changing
  drain behaviour, and re-test riscv64-without-KVM boot (the comment warns the
  slice/timeout interacts with boot timing).
- **Option C — accept baseline behaviour.** Screen-correct, buffer-best-effort
  (works within the drain window). Lowest risk; doesn't fix a latent bug but
  doesn't regress. Acceptable for a first landing if Q1 shows baseline already
  behaves this way and the user is OK with it.

Recommended sequencing: land §6.1 + §6.2 (restores and improves the **visible**
behaviour with a reliable bound) first; treat §6.3 Option B as a separate,
later, well-tested change.

---

## 7. Implementation plan (commit by commit)

Each commit compiles in all configs, passes gtests, **and is verified live**
(§8) before moving on. Small, single-responsibility, fine-grained.

0. **Investigate (no code).** Answer Q1–Q4 (§5). Write findings into §5 of this
   doc. This decides §6.2/§6.3.

1. **Expose `get_curr_col()` on the term interface.** Add the slot + the video
   implementation (reuse `vterm_get_curr_col`) + serial no-op. No behaviour
   change. (Mirror how `set_col_offset` was wired, but read-only.)

2. **Discipline input-column tracker.** Add `canon_start_col` + `echo_col` to
   `struct tty`; set `canon_start_col` at canonical `read()` start (where the
   old `set_col_offset(-1)` was); advance `echo_col` in the echo path. Don't yet
   change erase behaviour. Add a `STATIC`-exposed accessor so gtests can assert
   the tracked column (STATIC + test-header pattern).

3. **Make VERASE erase use the tracker, not `input_ringbuf`.** Echo VERASE while
   `echo_col > canon_start_col` (bounded), decrement `echo_col`. Keep the
   best-effort `input_ringbuf` unwrite for buffer correctness within the window
   (don't gate the echo on it). This is the commit that *restores* working
   backspace **without** `col_offset`.

4. **Width-correct caret erase** (the original C1 goal, done right per §6.2).
   Verify arrows/control chars erase fully, live.

5. **Remove `col_offset` from the term** (now that the discipline bounds erase):
   field, action, opcode, interface slot, serial no-op. (This is the user's
   headline ask; it comes *after* the tracker proves out, not before.)

6. **Tab width in `tabs_buf`** (salvage C2's term part): `bool*`→`u8*`, store
   width, exact jump-back. Independent of the bound work.

7. **`tabs_buf` scroll/clear consistency** (salvage C3).

8. **Backspace row-wrap** (salvage C4) — now safe because the tracker bounds it.

9. **(Optional, separate) buffer correctness** per §6.3 Option B, if Q1 warrants
   and the user wants it. Heavy testing; its own risk budget.

10. **Tests** — unit where meaningful, but every commit ALSO live-verified.

Order rationale: restore correctness (1–4) before removing the old mechanism
(5), so there is never a window where the tree is "compiles + gtests pass" but
backspace is broken on hardware.

---

## 8. Testing strategy — MANDATORY, and why the last attempt fooled us

**The gtests cannot catch this class of bug.** `console_test.cpp` drives input
via `feed_key()` → the discipline **synchronously**; nothing runs `tty_read_int`,
so `input_ringbuf` is never drained and `ret` is always true. 304 green gtests
coexisted with a completely broken backspace. **Live verification is required
for every commit that touches the canonical input/echo/erase path.**

### 8.1 Live test harness (this works; use it)

```bash
./scripts/cmake_run -DBOOT_INTERACTIVE=0 -DMOD_fb=0 && make -j     # headless text mode
tmux kill-session -t tilck 2>/dev/null; rm -f /tmp/qmon
tmux new-session -d -s tilck -x 110 -y 40
tmux send-keys -t tilck \
  "bash build/run_multiboot_qemu -display curses -monitor unix:/tmp/qmon,server,nowait" Enter
until tmux capture-pane -t tilck -p | grep -q 'root@tilck'; do sleep 1; done
```

Send keys (RELIABLE — the QEMU **monitor `sendkey`** injects scancodes; this is
what `tests/runners/run_interactive_test` uses):

```bash
tmux send-keys -t tilck "cat" Enter; sleep 1
tmux send-keys -l -t tilck "abc"               # normal chars via curses stdin OK
echo "sendkey backspace" | nc -U /tmp/qmon     # backspace via monitor (0x7f)
tmux capture-pane -t tilck -p | sed -n '28,33p' | sed 's/ *$//'
```

Gotchas learned:
- **curses stdin does NOT reliably deliver special keys** (Backspace/Ctrl/DEL).
  Use the **monitor `sendkey`** for them. Normal printable chars via
  `tmux send-keys -l` are fine.
- The Backspace key = **0x7f** (= default VERASE). `sendkey ctrl-c` exits `cat`.
- `printk` debug goes to the VGA console and interleaves with `cat`; grep a tag
  (e.g. `DBG`). `printk` works in IRQ context here.
- Alternative the user suggested: drive via **QMP** (`-qmp unix:…`) with the
  `qmp_capabilities` + `send-key` handshake — more robust than HMP if needed.

### 8.2 Live cases (must all pass on real-ish kernel)

- `cat`: type `abc`, *pause*, 3× backspace → all three erased on screen; ENTER →
  `cat` returns empty line (buffer correct — depends on §6.3 outcome; at minimum
  the screen must be right and never eat the prompt).
- Backspace at column 0 with nothing typed → no-op, prompt untouched.
- Control char: in `cat`, the arrow-key / a `^V`-quoted control → caret echo →
  backspace clears both cells.
- Tab: type `a` then TAB then backspace → cursor returns exactly after `a`.
- Wrapped line (type >80 chars) → backspace across the wrap erases the tail of
  the previous row.
- Both **fb console** (`MOD_fb=1`) and **text mode** (`MOD_fb=0`). The user
  reported the bug in BOTH; verify BOTH.

### 8.3 Keep the gtests, but trust them only for the term-glyph math

Tab-width jump, scroll-shift of `tabs_buf`, wrap geometry, caret-pair erase math
— those ARE meaningfully unit-testable (they're pure term-buffer logic). The
discipline↔read↔term timing is NOT; that's live-only.

---

## 9. What to salvage from the first attempt

- **KEEP (term-side, correct):** tab width stored in `tabs_buf` (`bool`→`u8`),
  the exact jump-back backspace, `tabs_buf` scroll/clear consistency
  (`buf_copy_row`/`ts_buf_clear_row`/incr-row shift), the row-wrap term logic,
  and the test-harness `test_vi_move_cursor` clamp for the deferred-wrap cursor
  (`col == cols`). The `bool`→`u8` was a genuine latent bug fix (a `bool` can't
  hold a width).
- **REDO (discipline-side, wrong premise):** the `drop_last` rewrite (C1) and
  the `col_offset` removal mechanism (C2). Replace with §6.1/§6.2.
- **RE-ORDER:** remove `col_offset` only AFTER the discipline tracker is proven
  (§7 step 5), never before.

---

## 10. Key references (names; line numbers drift)

- `kernel/tty/tty_input.c`: `tty_keypress_handler_int`, `tty_send_keyevent`,
  `tty_handle_special_controls`, `tty_keypress_handle_canon_mode` (VERASE →
  `drop_last`), `tty_inbuf_write_elem` (ring write + echo; regular chars don't
  signal `input_cond`), `tty_inbuf_drop_last_written_elem`, `tty_keypress_echo`
  (ECHOE→VERASE branch; caret branch), `tty_read_int`, the drain loop +
  `KRN_TIMER_HZ/4` wait, `tty_internal_read_single_char_from_kb` (cooks into
  `eh->read_buf`), `tty_internal_should_read_return`.
- `kernel/tty/tty_ioctl.c`: default termios (`ECHOE|ECHOCTL`, `VERASE=0x7f`).
- `modules/console/console_def_state.c.h`: `tty_def_state_verase`
  (`del_prev_char`), `tty_def_state_backspace` (`move_cur_rel`, for `\b`),
  `tty_update_default_state_tables` (registers `def_state_funcs[VERASE]`).
- `modules/console/video_term.c`: `term_internal_write_backspace`
  (col_offset floor today), `term_internal_write_tab`, `term_internal_delete_last_word`
  (VWERASE; loops backspace), `buf_copy_row`, `ts_buf_clear_row`,
  `term_internal_incr_row`, `vterm_get_curr_col`.
- `modules/console/term_actions.c.h`: `term_action_del` (TERM_DEL_PREV_CHAR →
  backspace), end of `term_action_write` (the single `move_cursor` flush).
- `modules/console/vterm_struct.h`: `col_offset`, `tabs_buf`.
- `include/tilck/kernel/term.h`: the term interface (where `set_col_offset`
  lived; add `get_curr_col`).
- `tests/runners/run_interactive_test`: monitor `sendkey` usage (proven key
  injection).

---

## 11. Lessons / gotchas (don't relearn these)

1. **`input_ringbuf` is NOT the line buffer.** It's drained into per-handle
   `eh->read_buf` within ~250 ms. Never bound or size an erase by it.
2. **`col_offset` (or an equivalent reliable column) is load-bearing.** The
   visible erase must be bounded by the input-start column, not by buffer
   occupancy. Removing it without a replacement breaks the prompt boundary.
3. **gtests give false confidence here.** They drive the discipline
   synchronously; they cannot reproduce the drain/async/echo timing. **Live-test
   every canonical-path change** (§8) — in BOTH fb and text console.
4. **The visible backspace is driven by echoing the VERASE byte to the term**
   (ECHOE branch → `def_state_verase` → `del_prev_char`), not by the
   `input_ringbuf` unwrite. The unwrite is best-effort buffer cleanup.
5. **Backspace key = 0x7f = default VERASE.** `'\b'` (0x08) is a separate,
   non-destructive cursor-left in the term.
6. **QEMU monitor `sendkey` is the reliable key-injection path** for headless
   testing; curses stdin drops special keys.
7. `tabs_buf` as `bool` silently truncates a stored width to 1 — use `u8`.
8. Before changing the canonical reader's drain/timeout behaviour, re-read the
   `kb_worker_thread` missed-wakeup comment in `tty_read_int` and re-test
   riscv64-without-KVM boot (timeout interacts with boot timing).
