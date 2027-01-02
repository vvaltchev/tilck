# A panic that always reports, and a debugger that trusts nothing

**Status:** second version, written on 2027-01-01, with the owner's first
decisions (part 13). **Step 1 of part 12 is in the tree: the small world and the
report of a panic, on i386.** All the rest is a proposal. What the report and
the debugger of today look like is in `docs/debugging.md`. Part 14 says what
changed from the first version, and why.

Each claim says how it was checked:

- **[done]**: it's in the tree, with a test.
- **[seen]**: a prototype did it, in QEMU. The prototype was thrown away.
- **[read]**: read in the code of the kernel.
- **[manual]**: taken from the manual of the CPU or of the device, not tried.
- **[drawn]**: an example of how something would look.

## The short version

**The problem.** When Tilck panics, the code that reports the panic calls the
kernel that has just failed: the current task, the terminal, `printk()`, the
page tables, the fault handlers. The debugger does the same, and it also needs
the interrupts and the scheduler. So the worse the damage, the less we see. With
a bad pointer to the current task, a panic prints nothing and the machine resets
[seen]. With a broken terminal, it hangs in silence [seen].

**The idea.** At the first instruction of `panic()`, the kernel moves into a
**small world** of its own: its own stack, CPU tables, page tables and fault
handlers, and its own code to write on the screen and on the serial port. From
there, the rest of the kernel is **data to read, never code to call**, and there
is one way to read it: a **checked read**, which cannot fault.

**It belongs to `panic()`, not to the debugger.** Every kernel has it, also one
built with no debugger: about 6 KB of code and 15 KB of memory [done]. The
report of a panic is made of parts, the surest first. If a part faults, one line
says so and the next part goes on.

**The debugger** is one more user of the same world, in three situations:

    prompt     the kernel runs?  keys are read by        how it ends
    live>      yes               the interrupt handler   quit
    stopped>   no, it is frozen  polling                 go: the kernel goes on
    panic>     no, it is dead    polling                 reboot

It does not stop the kernel unless you type `stop`. In all three, every read is
checked, and it writes to the screen or to the serial port by itself: no tty, no
terminal, no `printk()`. The program `debugger`, or a key, opens `live>`. If the
system is too stuck to answer, the same key pressed three times ends in a panic,
with its debugger. And a kernel that hangs should notice it by itself: part 5.

**What the prototype showed,** on i386, and the main points on riscv64. Eleven
kinds of damage, then a panic: a complete report in all eleven, where today's
code shows nothing in four. 200,000 reads at random addresses: no fault. A fault
and two double faults on purpose, inside the world: recovered. A key froze the
kernel inside its interrupt handler, the prompt worked by polling, `go` resumed.

**The order:** the robust panic first, then the prompt inside the world, then
`ps` and `bt`, then `live>` and the key: part 12. **The questions:** part 13.

## 1. What goes wrong today

**This part describes the kernel before step 1.** riscv64 is still like that. On
i386, all the cases of this part have now a complete report, and each of them is
a test in `tests/panic` [done].

### The walk of `panic()`, line by line

This is `panic()` of x86 (`kernel/arch/generic_x86/panic.c`) [read]. The one of
riscv64 has the same lines, with the differences noted after the table.

| # | What it does | What it trusts | How it fails |
|---|---|---|---|
| 1 | Disables the interrupts, resets the count of the interrupt locks. | Nothing. | It doesn't. |
| 2 | Only with the boot option `-pk`: masks all the interrupts but the one of the keyboard, marks every other task as stopped, drops the queued jobs, **enables the interrupts again**. | The tree of the tasks, the lists of the scheduler, the IDT, the driver of the keyboard, the worker threads. | A broken tree is a fault before anything is printed. And it changes the state of every task, which is what we wanted to look at. |
| 3 | Is this a panic inside a panic? Then one line, and halt. | A flag. | Everything that the first panic had not printed yet is lost. |
| 4 | Saves the registers, and stores a pointer to them in the current task. | The pointer to the current task. | If the pointer is garbage, this is a write to a random address, before the first line is printed. **Nothing appears, the machine resets** [seen]. |
| 5 | Prepares the terminal: `tty_setup_for_panic()`, `term_restart_output()`. | The pointers to the current tty and terminal, and the functions that they point to. | Garbage there: **no output, a hang** [seen]. |
| 6 | Prints the banner with `printk()`. | `printk()`, its buffer, the tty, the terminal, the driver of the screen. | The same. |
| 7 | Prints the message, inside `fault_resumable_call()`. | The current task again: that is where the state of the recovery is kept. The IDT and the fault handlers of the kernel. | A bad string argument alone is recovered: "Got fault 14 while trying to print the panic message" [seen]. With a bad current task as well: nothing [seen]. |
| 8 | Prints the current task. | The task, its process, the pointer to its name. No guard. | A fault: "FATAL: ... while in panic state", halt. |
| 9 | Prints the interrupts in progress and, with `-pr`, the registers. | Its own data. | It doesn't. |
| 10 | Prints the backtrace, reading the stack through the page tables of the current process. | `curr->pi->pdir`, not checked on x86. The page tables, read with no check that a table is where it says. | With no current task (early boot), a fault. With a damaged page directory: "FATAL: Page Fault while in panic state" in the middle, or nothing at all, depending on what the CPU still had cached [seen]. |
| 11 | With `-pk`, the debugger. Otherwise the machine halts (in the tests, QEMU is turned off). | All of the above, plus the interrupts and the scheduler: its input comes through a worker thread. | A panic inside the interrupt handler of the keyboard: no input. |

On **riscv64**, line 10 checks the current task, and there is no path for a
double fault, because the CPU has none: see part 6.

### What is lost at a second fault

The second fault goes to the fault handlers of the kernel, which begin by
touching the current task [read]. In the best case the result is one line,
"FATAL: Page Fault [14] while in panic state", and a halt: the registers, the
backtrace and the task, if they were not printed yet, are gone. In the worst
case the handler itself faults, and the machine resets with an empty screen.

### The same eleven cases, today and with the prototype

Each case is a kernel self-test that breaks one thing and then calls `panic()`.
All were run with and without hardware virtualization (KVM), because the two
differ in what the CPU keeps cached: see part 11.

| What is broken before the panic | Today | Prototype |
|---|---|---|
| Nothing. | Full report. | Full report. |
| The pointer to the current task is garbage. | **Nothing. The machine resets.** riscv64: a hang. | Full report. "current task: 0xdead0000, not readable". |
| The IDT of the kernel is all zeros. | Full report, because nothing faults on the way. | Full report. |
| The GDT of the kernel is all zeros. | The same. | Full report. |
| The page directory: only the stack and the first 8 MB are left. | With KVM: once full, once "FATAL" in the backtrace. Without: **nothing, a hang.** | Full report. |
| The pointers to the terminal are garbage. | **Nothing, a hang.** | Full report. |
| The lock of `printk()` is held, a drawing is in progress, preemption and interrupts are disabled. | Full report. | Full report. |
| The frame pointer is garbage. | The backtrace is cut short. No fault. | "the frame at 0xfe000000 is not readable". |
| The kernel stack overflows (a double fault). | A report, but the function where it happened is not in the backtrace. riscv64: see part 6. | Full report, and that function is the first line. |
| The message has a `%s` with a bad pointer. | "Got fault 14 while trying to print the panic message", then the rest. | The text of the message as written in the source, "[the message: stopped by the fault 14]", then the rest. |
| The last one, and a garbage current task. | **Nothing. The machine resets.** | Full report. |

All [seen]: on i386, and on riscv64 where it is named. "Full report" for the
prototype means: the message, the task, the backtrace, and then its three
self-checks (part 11) passed too.

The issue that our tracker has about the report of a panic lists three defects,
and this work met all three. The function that is missing from a backtrace
through a fault: confirmed, for the double fault. A broken frame pointer: not a
fault when `panic()` does the walk, because it reads through the page tables; it
is one for the callers that pass no page directory. The current task that x86
does not check: confirmed by reading.

## 2. The small world

### What it is

    The kernel as usual                   The small world
    -------------------                   ---------------
    the stack of the current task    ->   its own stack
    GDT, IDT and TSS of the kernel   ->   its own, rebuilt at each entry
    the page tables of a process     ->   its own: the RAM and nothing else
    the fault handlers of the kernel ->   its own: they end the part that
                                          faulted, and go on with the next
    interrupts, scheduler            ->   none: keyboard and serial port
                                          are read by polling
    printk -> tty -> terminal        ->   its own writer, on the screen
                                          and on the serial port
    pointers are followed            ->   every read is a checked read

**Polling** means: instead of waiting for the device to interrupt, a loop asks
the device again and again "do you have a byte for me?".

The tables of the CPU, for who does not have them in mind. The **GDT** describes
the segments of memory. The **IDT** says which function handles each interrupt
and each fault. A **TSS** says which stack to use when the CPU enters the
kernel. A **double fault** is what the CPU raises when it cannot even start the
handler of a fault, typically because the stack is gone. On i386 it can have a
TSS of its own: the CPU then switches to another stack and to other page tables
before the first instruction of the handler. If that fails too, it is a **triple
fault**: the machine resets.

### The way in: `panic()` with almost no stack

An ordinary `panic()` begins by taking 80 or 90 bytes of the stack of whoever
called it (counted in the binary, i386), and all that it calls takes more. A
kernel whose stack is nearly full cannot give them. So the first instructions of
`panic()` are a small routine in assembly, which uses no stack at all [done]:

    1. disable the interrupts
    2. load the stack pointer with the stack of the world
    3. save all the registers there, as an interrupt does
    4. go on in C, on the new stack

What it needs from the old stack is what the call has put there: the arguments
and the return address, 10 to 40 bytes on i386. On riscv64 those are in
registers, up to eight arguments, and the stack is not touched at all.

The registers are the ones of the moment of the call, before anything changed
them, the flags too: that is what the report prints. One thing is lost: whether
the interrupts were enabled, as the only way to read that flag is through the
stack.

**Nothing in memory says where the stack is.** A word that holds its address
could be overwritten, as any other. The address is a constant in the code. One
word says that a report is being made, and then a panic takes another part of
the same stack: see "A fault inside the world". It is a number that nothing else
has, not a flag: after a wild write, it means "no report yet" [done].

**The arguments** are on the old stack, and the C code needs them for the
message. The assembly does not copy them: near the top of a stack, the copy
would read beyond its end, and nobody is there yet to handle that fault. The C
code reads the old stack later, one word at a time, with the checked read, and
stops where it ends. Then a small routine pushes the words again, and calls a C
function with a variable number of arguments. So the compiler's own rules for
them go on working, on every architecture, with nothing to write by hand.

**An `ASSERT` needs even less.** Its text, its file, its line and its own
address are constants, in a small record among the read-only data. A failed
`ASSERT` puts the address of the record in a register and jumps: no stack at all
[done: an `ASSERT` that fails with the stack pointer at 0x1000]. For a while the
record was right after the jump, in the code: a word less, but every `ASSERT`
broke the disassembly of what comes after it, in `objdump` and in GDB. A debug
build for i386 has about 1,640 of them: now they take 32 KB less of code, and 26
KB more of read-only data.

**If there is no stack left even for the call,** the call itself is a double
fault on i386, which has its own stack already. The text of the message is lost,
but the report shows the function that was calling `panic()`. On riscv64 it is
the case of part 6.

**Why not a trap.** The owner's first idea was to make `panic()` an invalid
instruction, `ud2`, so that its handler could run on a stack of its own. But a
fault that comes from the kernel does not change the stack: the CPU pushes three
words on the current one before the handler begins [manual]. It also needs a
good IDT and a good GDT, and a call does not: with a broken IDT, a call to
`panic()` still gives a report [seen].

An x86 CPU can give one interrupt a stack of its own: with a task gate on i386,
as the double fault has, or with a slot of the TSS on x86_64 [manual]. But that
needs one more good table, and riscv64 has nothing like it. A routine that loads
the stack by itself needs no table, and it is the same idea everywhere.

Two things of that idea stay. The registers are saved before anything else. And
since `panic()` never uses `ud2`, a `ud2` in the kernel means one thing only:
the compiler put it on a path that it believed impossible. A release build for
i386 has four (counted in the binary), and the report says it in words.

### What is worth having, piece by piece

Each piece has to earn its place with a case.

| Piece | The case that pays for it | Size (i386) |
|---|---|---|
| Its own stack | A panic for a stack overflow, or on a stack that is almost full: the report needs stack too. Before, there was a special path for "a double fault caused by `panic()`" [read]. | 8 KB: a report takes 2.1 in a debug build |
| Its own page tables | A damaged page directory [done]. In our history: a `fork()` with no memory that freed the page tables of the parent (`4609e5736`). | 4 KB |
| Its own IDT and fault handlers | The main one. Without them, a fault during the report enters the kernel's handlers, which use the current task: with a bad one, an empty screen [seen]. | 256 bytes, and 0.4 KB of code: only the 32 faults, as there are no interrupts |
| Its own GDT | Needed by the two around it. And the kernel's one is data that the switch between tasks writes, for the thread areas. | 40 bytes |
| Its own TSS for the double fault, with its stack | A fault while the stack pointer is bad, inside the world. Without it: a reset [done: two in a row, recovered]. | 0.2 KB and 2 KB |
| Its own writer | A broken terminal [done]. A panic in the middle of a drawing. A panic before the console exists. | 1 KB of code |
| A copy of the map of the RAM | The checked read needs to know what is RAM, and cannot ask a kernel that may be broken. | 0.3 KB |

**Its page tables map the RAM, the image of the kernel and the framebuffer.**
Not all the area where the kernel can map RAM: only the pieces of 4 MB that have
some. Nothing of the world has to go anywhere else, and the memory of a device
may be there: so, if it happens, it has to be a fault.

**No pointer of the kernel is followed there, not even by the message of the
panic.** The text of the message is read with the checked read. `vsnprintk()`
asks for each string of a `%s` to a function of the report, which makes a copy
of it in the same way, or says that it's not readable. So a bad pointer costs
only its own string [done]:

    after the damage [<0x000004d2: not readable>][-123]

What is **not** replaced, and why:

- **The code of the kernel itself.** The world is code of the kernel. If that is
  overwritten, nothing can help: see part 10.
- **`vsnprintk()`,** which formats a string into a buffer. It takes no lock and
  allocates nothing [read]. It is the only one that knows the format: a second
  piece of code that looks for the `%s` in it would have to agree with the first
  one on each width and on each argument of two words.
- **The table of the symbols.** It's data inside the image. An address is
  always printed before its name is looked up, and the lookup has a guard.

### When it is prepared

**At boot: almost nothing.** The tables are not prepared: they are rebuilt from
constants at each entry, so nothing that happened before can have damaged them.
Only two things are copied at boot, because they come from the firmware and
cannot be computed again: the map of the RAM, and the description of the
framebuffer (address, size, bytes per pixel, font). 300 bytes, with a checksum
[done]. To copy the map takes less than 1 µs with KVM, and 0.2 ms in pure
emulation, where QEMU has to translate that code for its first and only run
(measured, debug build). A third one will be the address of the serial port,
when there are ports in memory (part 9): today it is a constant.

**At each entry:** the GDT (5 entries), the IDT (32), the two TSS, the page
directory (1024 entries), then the switch. Measured [seen]: to get in and out
again takes less than 2 µs with KVM, and 12.5 µs in pure emulation.

The order matters: the kernel's page directory is read only after the world has
loaded its own. It can be anywhere in the RAM, and a broken one may not map
itself anymore. With the other order, the case of the damaged page directory
passed with KVM and reset without it [done: it's how we found out].

**How its own data is checked.** The two copies have a checksum, verified at
each entry. If the map of the RAM fails it, the world falls back to the only
range that it knows from constants: the image of the kernel. It's the same early
in the boot, before the copy. If the description of the framebuffer fails it,
the serial port is what is left.

The font has no checksum. A damaged font is still better than no screen.

### A fault inside the world

Each part of the report, and each command of the debugger, runs under a
**guard**: a point saved before the part begins, to return to if it faults. The
handlers of the world do only that: they return to the guard, and the report
prints one line [done]:

    [the backtrace: stopped by the fault 14]

As everything is read with the checked read, this line means a defect of the
report: the tests fail when they see it.

A double fault goes through the TSS of the world: another stack, the world's
page tables, and then the same return to the guard [done, twice in a row].

**The guard is a function that calls another one:** `world_guard(func, arg)`
returns 0 if `func` has come to its end, or why it has not. The prototype saved
a point in the middle of a function, to jump back to it, as C's `setjmp()` does.
That function then returns twice, and what its variables have the second time is
a matter of what the compiler has kept in the registers. Here nothing returns
twice: a fault ends the call, and its caller goes on as after any other call.
The registers are saved on the stack, and one word says where. A guard can be
inside another one: the name of each function in the backtrace has its own.

A call to `panic()` from inside the world (an `ASSERT` in `vsnprintk()`, for
example) is treated as a fault: it ends the part. **There is no panic in a
panic anymore**: there is a part that did not finish.

The word that says where the guard is may have been overwritten too. So it
counts only if it points into the stack of the world, and the way in sets it to
"no guard".

A fault outside of any guard is a bug in the few lines that run the parts. One
line with the address goes to the serial port alone, as maybe it's the screen
that cannot be used, and the machine stops. If there is another fault there, it
stops with no line [done, but the second fault]. When there is a prompt, it will
start the prompt again, and stop after three of those.

An NMI during the report is ignored [read]: it says nothing new.

### The other architectures

**riscv64** [seen, in emulation]. There are no GDT, IDT or TSS: one register,
`stvec`, holds the address of the handler of every trap, and another, `satp`,
the root of the page tables. The world sets both: its handler loads a known
stack as its first instruction, and its page tables map the RAM with two entries
of 1 GB. The prototype recovered a fault, and two traps taken with a stack
pointer that was not valid. For the output and the input it used the console of
the firmware, by polling: a report written, and "hello" read.

But riscv64 has a hole that the world cannot close, because it is before
`panic()`: see part 6.

**x86_64.** The same as i386, and simpler: the TSS has seven slots for known
stacks, and the double fault takes one with no switch of task [manual]. The port
prints nothing yet, so this waits.

**aarch64** [manual]. One register for the table of the handlers, as on riscv64.
The CPU has two stack pointers in kernel mode. If the kernel runs on one and
leaves the other for the entry of every exception, then every fault of the
kernel begins on a good stack, for free. That is a choice to make on the first
day of the port, and this design is a reason to make it.

## 3. The report of a panic

### The order

The surest things first, and each one on the screen before the next is tried
[done, but the line 11].

     1. (nothing printed) interrupts off, own stack, own tables
     2. the banner, and the text of the panic as it is in the source
     3. the message with its values, and a line if the map of the RAM is lost
     4. where: for a fault, its number, the address that was
        touched, and the function that was running
     5. the registers (with the boot option -pr)
     6. the current task
     7. the interrupts in progress; was the preemption disabled
     8. the backtrace, one line at a time
     9. the map of the memory (with the boot option -pm)
    10. the messages that were not on a terminal yet
    11. the last lines of the log (from step 7 of part 12)
    12. the debugger, if there is one; or the VM is turned off; or a halt

Each one of them is under a guard, also the ones that should not need it: it
costs nothing.

Why this order. Line 2 needs only a constant, and it's often enough to find the
`panic()` in the source. Line 3 has to look at the arguments, which can be
anything, so it comes after. Lines 4 and 5 are registers that were saved at the
entry, or by the handler of the fault. The backtrace is after the task and the
interrupts because it's the only important part with no fixed length, and the
screen does not scroll: when it's too long, it cuts only itself.

Line 10 is for a panic early in the boot. There is no terminal yet, and what
`printk()` has kept until then is all that there is to know of that boot.

With a backtrace of 14 functions, all the first eight fit in the 25 lines of a
text screen. The banner stays as it was: the test runners look for it.

### How it looks

A double fault, with the function that the old report missed [done]:

    ********************** KERNEL PANIC **********************
    panic("[Double fault]")
    Double Fault [8] at [0xc015f5a2] do_cause_double_fault + 9
    esp: 0xf8048f78, error code: 0x00000000, last page fault at: 0xf8048f74
    Current task [KERNEL]: tid: 10008 [se_internal_run], kernel stack: 0xf8049000
    Interrupts: [ ], preemption disabled: 0
    Backtrace:
    --- Double Fault [8] ---
    [0xc015f5a2] do_cause_double_fault + 9
    [0xc015f5dc] selftest_so3 + 23
    [0xc015770c] se_internal_run + 110

And with a bad string argument and a garbage current task, which before gave an
empty screen [done]:

    ********************** KERNEL PANIC **********************
    panic("after the damage [%s][%d]")
    after the damage [<0x000004d2: not readable>][-123]
    Current task: 0xdead0000, not readable
    Interrupts: [ ], preemption disabled: 0
    Backtrace:
    [0xc015f76b] panic_after_damage_bad_str + 39
    [0xc015f7b1] selftest_panic_task_str + 16
    [0xc01576da] se_internal_run + 110

**The backtrace goes on through a fault or an interrupt** [done]. The entry
points of the kernel save the registers of what they interrupt right above the
frame of their first C function. The walk knows the address where each entry
point gets back the control: when it finds one, the next function is the one
that was interrupted, and a line says by what. That is also where the line 4
comes from, with no help from the fault handlers. Nothing is added on the path
of an interrupt: the addresses are four labels.

### Where it goes

**To the screen and to the first serial port, both, always.** After a panic
nobody knows which one the person is looking at, and on a real machine the
screen may be all there is. A serial port that is not there costs nothing: every
wait for the port has a limit, counted in loops.

On the screen, the report starts at the top and clears each line as it writes
it. What it does not cover stays visible: on a framebuffer that is the lower
part, with the last things that were printed before the panic [done].

When the screen is full, the report goes on only on the serial port. So, in text
mode the map of `-pm` may not fit: `-nobt`, with no backtrace, makes room for
it. That's until the prompt of step 3, which shows a long text page by page.

## 4. The checked read

This is the only way in which the world, and the debugger in all its
situations, read memory that is not theirs:

    bool dbg_read(space, address, buffer, length);

`space` is the page directory to look into: the one of the kernel, or the one of
a process. It returns false if any byte cannot be read. It works like this:

    address --> is it in the range where the kernel maps all the RAM?
                  yes: the physical address is a subtraction
                  no:  walk the page tables in software; before each
                       table is read, its address must be RAM
            --> is the physical address RAM, by our own map?
                  no:  refuse
                  yes: copy the bytes, through our own mapping of the RAM

Nothing is read until it is known to be RAM, and that includes the page tables
themselves. So it cannot fault, whatever the address and whatever the state of
the page tables [done: 200,000 random addresses, about 6,300 read and the others
refused, no fault; and on the host, with page tables made of random numbers].

**Both nets.** The walk in software is the first. The guard of part 2 is the
second: it catches what the first one should have refused, and then it is a bug
to fix.

**Memory of devices** is refused, because it is not RAM, and that is what we
want: to read a register of a device can change the device. The framebuffer is
the one exception: the writer writes there and never reads.

**Who says what is RAM.** The firmware's map, which the kernel already keeps
(`system_mmap.c`). The type of a region is not enough: in that map the image of
the kernel and the ramdisk are "reserved", and the window of the video card
under 1 MB is "available" [seen: the first version of the prototype got both
wrong]. So the owner of the map answers, region by region, "is this RAM that the
kernel uses?", and the world copies the answers at boot [done]. There is room
for 32 ranges. What does not fit is refused, as if it were not RAM.

**RAM above the range that the kernel maps** (on i386, above 896 MB): refused in
the first version, with a message. The kernel keeps nothing of its own there.

### Strings, structs, lists, trees

One rule for all: **copy with a checked read into the debugger's own memory,
judge the copy, use only the copy.** Never look twice at the original: in
`live>` it can change between the two looks.

- **A string:** up to a fixed length, and a byte that is not printable is shown
  as a number. A string that does not end gets "..." at the limit. [done, but
  for the number: now it's a `?`]
- **A struct:** one read for the whole struct. Then the copy is judged.
- **A list:** the walk has a limit (4096 items), and a check at each step: the
  item after this one must point back to this one. If not, "the list is broken
  after the item N", and the walk goes on from the other end, backwards.
- **A tree:** a limit on the depth and on the count, no recursion, and every key
  must be between the keys above it. A part that fails is skipped, with a line
  that says where.

### When is a task believable

A copy of a `struct task` is shown as good if all of these hold. Otherwise its
line gets a `?` and the raw fields.

- Its address is in the heap of the kernel, and aligned as the allocator does.
- Its `tid` is in one of the two valid ranges (programs, kernel threads).
- Its state is one of the states that exist.
- Its kernel stack is aligned to a page, in the range of the stacks, readable.
- If it does not run: its saved registers are inside its kernel stack.
- Its process is readable; for a kernel thread, its name is in the image.

### Writes, later

The same check, then a write through the same mapping. Refused inside the
world's own memory. One command, about 20 lines, when there is a case for it.

## 5. The three situations of the debugger

The first design had two modes. The right number is **two ways to run, and three
situations**:

- **Beside the kernel** (`live>`). The debugger is a task. The kernel works,
  and the debugger must not disturb it.
- **Instead of the kernel** (`stopped>` and `panic>`). Nothing else runs. The
  debugger is in the small world.

`stopped>` and `panic>` are the same code. The difference is one flag: can the
kernel go on? A system that hangs but has not panicked is the case of
`stopped>`: it gets the same distrust as a panic, and `go` is offered for what
it's worth.

### What is trusted, item by item

| | `live>` | `stopped>`, `panic>` |
|---|---|---|
| The code of the kernel | used | used; nothing can replace it |
| Constants: strings, symbols, the font | used | used under a guard; the font after a checksum |
| The stack | the kernel stack of its own task | **its own** |
| The page tables | used to run; read as data, checked | **its own**; the kernel's are data |
| GDT, IDT, TSS | the kernel's | **its own** |
| The current task | read once, to know which terminal called | data |
| The allocator | never | never |
| Locks | never taken | none exist: nothing else runs |
| The scheduler | used: to run, and to sleep one tick | never |
| Interrupts | enabled | **disabled**; polling |
| `printk()` | not used | not used; its log is data |
| The tty layer | not used | not used |
| The terminal | two calls: "stop drawing", "draw everything again" | not used |
| The driver of the screen | not used: own writer | not used: **own writer, own mapping** |
| The driver of the keyboard | the first lines of its interrupt handler | not used: **own polling, own key table** |
| The driver of the serial port | the same | not used: **own polling** |
| The map of the RAM | own copy | own copy, checked |
| The time | used to sleep | not used: every wait is counted in loops |

So `live>` distrusts the memory, and trusts four things to be alive: the
scheduler with its timer, the interrupt of the keyboard or of the serial port,
and the two calls to the terminal. If one of them is dead, `live>` does not
appear or stops answering. The key, pressed three times, is the way out.

### How `live>` avoids disturbing the kernel

- It never waits for a lock. There is nothing to wait for: it reads with
  checked reads, which take none.
- One struct is copied with the preemption disabled, so that the copy is of one
  moment. That is a few hundred bytes at most: less than 1 µs. To look up a
  name, and to print, come after, with the preemption enabled.
- What it shows can be a moment old, or mixed: a task can go away between two
  lines of `ps`. The help says so. For a picture of one moment there is `stop`.

### Getting in and out

    the program `debugger` ------------> live> ----quit----> it ends
    the key, once ---------------------> live>
                                          |  ^
                                        stop  go
                                          v  |
                                        stopped>
    the key, 3 times with no answer ---> panic() --report--> panic> --> reboot

**The program `debugger`** makes the system call that exists today. The session
runs in its task, on the terminal where it was started.

**The key** is Ctrl+Alt+\. Alt+SysRq does the same, where the keyboard has it:
it sends one byte that no other key sends, 0x54 [seen in QEMU]. On a serial line
it is a "break": the line kept low for longer than a byte, which every terminal
program can send, and which the port reports in a register that its handler
reads anyway [manual]. None of them does anything today.

The interrupt handler itself sees the key, leaves a note, and wakes a kernel
thread that exists for this. The thread opens `live>` on the screen, or on that
serial port. It cannot be the code that handles the other keys: that one runs in
a worker thread, and so it does not run on a system that hangs. That is why
Ctrl+Alt+Del does nothing there, today [read].

**If the thread cannot run,** nothing appears. The person presses the key again.
At the third time with no answer, the handler calls `panic()`: the report says
what was running, and the panic debugger opens. The owner's choice: a kernel
that does not run a thread when it is asked to is broken, and there is nothing
to go back to. It works in every build, and it needs no boot option.

It works inside an interrupt handler because the world reads the keys by
polling. The prototype did it [seen]: the key in the handler of the keyboard, a
prompt, commands typed with the interrupts disabled and the interrupt of the
keyboard still in progress. On a text screen and on a framebuffer.

**`stop`**, typed at `live>`, freezes the kernel: interrupts disabled, into the
world. **`go`** undoes it. **`quit`** ends a live session; at `stopped>` it is
`go`. At `panic>` there is no `go`.

### A kernel that hangs should say it by itself

Nobody should need a key for this. Tilck wants to be a real-time system, and
with the preemption disabled nobody can sleep: so such a piece of code is short,
or it is a bug. On a real machine, 10 ms are an eternity: 10 million cycles at
1 GHz. So the kernel measures it, and panics, in all the builds.

**How to measure it for free** [read]. When another task has to run, the kernel
sets a flag: "the scheduler is needed". The scheduler clears it when it runs. It
runs at once, unless the preemption is disabled: then, it runs as soon as
somebody enables it. So, if a tick of the timer finds the flag **already set**,
somebody is waiting since before that tick:

    at each tick:                  if (need_reschedule()) late_ticks++;
    when the scheduler runs:       late_ticks = 0;
    late_ticks is at the limit:    panic()

Nothing is added where the preemption is disabled and enabled. The reset has to
be where the scheduler runs, and not at the next tick that finds no flag:
otherwise, three requests that were served at once look like one that waits for
three ticks [seen: a first prototype had this mistake].

With a limit of 10 ms and a tick of 4, it is 3 ticks. If nobody else has to run,
the request comes at the end of the time slice, 80 ms at most by default: so a
hang is found within 100 ms.

**No false alarm in a virtual machine.** The owner's condition: none, also if
the host gives no CPU to the VM for an hour. To count the ticks is not enough.
When a VM gets the CPU back, KVM delivers the lost ticks all together, and they
can all land in the same few microseconds with the preemption disabled. Measured
[seen], the largest number of late ticks with the same program:

| The VM | Every tick counts | Only the ticks at their distance |
|---|---|---|
| KVM, with a CPU of its own | 1 | 1 |
| KVM, with 10% of a CPU | 17 | 1 |
| KVM, ten VMs on one CPU | 114 | 1 |
| Emulated, with `-icount`, with 10% of a CPU | 1 | not needed |
| Emulated, with `-icount`, six VMs on one CPU | 1 | not needed |
| Emulated, without `-icount`, six VMs on one CPU | 3 | not measured |

So it depends on who runs the VM:

- **CI: the option `-icount` of QEMU, 10 ms, a panic.** All of CI's VMs are
  emulated, the i386 ones too: the runners don't use KVM there [read]. With
  `-icount`, the clock of the VM goes on with the instructions that it executes,
  and not with the real time. A VM that does not run has no clock: one hour
  without the CPU does not exist for it. So there is no false alarm by
  construction, and a piece of code that is too long is found each time, and not
  once in a while.

- **KVM on a real machine: only the ticks at their normal distance, 50 ms, a
  panic.** The normal distance is from half of a tick to one and a half since
  the one before: it takes one read of the cycle counter for each tick. The
  ticks of a burst are too near, and the one after a pause is too far: an hour
  without the CPU counts for nothing. This is not a proof, as the first way is.
  A host could give a VM some microseconds at each tick, always at the right
  time, and then the count goes up. But 50 ms are 13 ticks in a row, where the
  worst that was measured is 1, with ten VMs on one CPU.

- **KVM inside of another VM, as in the cloud: a line in the log, no panic.**
  There, a device is slow for real: each access to the serial port stops two
  hypervisors, so to print a few lines can take a long time with the ticks at
  their normal distance. No limit is right. The kernel cannot know that it is in
  such a VM, but the test runner can, as its own CPU says that it is a virtual
  one. So the runner says it to the kernel, with a boot option. Not measured.

- **A real machine: 10 ms, a panic.** With the rule on the distance too: the
  firmware can take the CPU away for some milliseconds.

**A real hang in a test, in any VM:** when a test gets to its time limit, the
runner kills the VM, and nobody knows what it was doing. Before that, it can
send an NMI with QEMU's monitor (on x86): the kernel panics, and the log of the
test has the whole report. It has no limit to choose and no false alarm, and it
works with the interrupts disabled too.

What is left to decide or to try:

- **A worker thread** has no time slice: only another worker takes the CPU from
  it. For it, the limit is on the ticks since it got the CPU, that the kernel
  counts already (`slice_used`). It catches a job that never ends. Not tried.
- **With the interrupts disabled** there is no tick, and it sees nothing. On x86
  an NMI is the only way in, as before.
- **The speed of an emulated VM.** With `-icount` it is chosen: 1 ns for each
  instruction makes 10 ms as long as on a real machine. The prototype used 8 ns.
  How it changes the time of the whole test suite was not measured.

**It is also a measure.** The largest value since the boot says how long
somebody has waited for the scheduler, in the worst case: one number, always
there. To find the code that is over the limit, the first version only writes a
line with the backtrace, and the whole test suite runs with it. Some self-tests
keep the preemption disabled on purpose, and will have to say so.

### The time that the kernel did not see

While the kernel is frozen, the interrupts of the timer are not served. For the
kernel, that time did not exist: a `sleep(10)` that had 4 seconds left still has
4 seconds left after `go`. That is the only consistent choice, and it's what a
person who types `stop` expects.

Two owners have to know that it happened, and neither is called from the world.
The world only increments a counter at each `go`. Each owner compares it with
its own copy, in its own code, when it runs next:

- **The clock.** The thread that keeps the time aligned with the hardware clock
  would see a sudden difference and take it for drift: it corrects at 10% of the
  speed at most, and may adjust the length of a tick [read]. With the counter,
  it sets the time at once instead.
- **The keyboard.** Alt was down when the kernel was frozen, and was released
  while the debugger was reading the keys. The driver would believe that Alt is
  still down. With the counter, it forgets the keys that it believed pressed.
  The prototype lost one character after a `go`: this may be why.

What else did not see the time: a device that finished its work during the
stop has its interrupt pending, and it is served after `go`. A network
connection would time out; there is none today.

## 6. riscv64: the hole before `panic()`

On i386, a fault with a bad stack becomes a double fault, on a stack that is
good. On riscv64 the handler of every trap saves the registers **on the stack
that was in use** [read]. If that stack is the problem, the save faults, and the
handler is entered again, a little lower. That goes on until all the registers
fit in memory that is mapped. If nothing is mapped below, it never ends.

What happens today on a kernel stack overflow [seen]: the fault in the report is
one of the handler itself, at `asm_trap_entry + 48`, and the function that had
overflowed is nowhere in it. `panic()` ran with its stack 17 KB under the lowest
address of the stack of its task: beyond the pages that guard it, in memory that
belongs to something else, most likely the kernel stack of another task. And it
wrote there.

The world cannot fix this: it starts at `panic()`, and the damage is before.
The fix is in the entry of the traps: **when a trap comes from kernel code,
check that the stack pointer is inside a stack, before the first save.** If the
kernel stacks are aligned to twice their size, an overflow changes one known bit
of the stack pointer, and the check is about 6 instructions with no access to
memory [manual; not tried]. When it fails, the handler loads the stack of the
world and calls `panic()`.

It is on the path of every interrupt that arrives while the kernel runs. System
calls, and interrupts that arrive in a program, take the other branch and pay
nothing. The owner has agreed: part 13.

## 7. Writing and reading with nobody's help

### The writer

It knows three devices, and nothing above them.

- **A text screen.** Characters at a fixed address. Nothing to prepare.
- **A framebuffer.** It draws each character with the font that is in the image
  of the kernel. In the world it uses its own mapping of the framebuffer, at an
  address of its own [done: 32 bits per pixel in QEMU, 800x600, and 24 on the
  host, in a unit test]. In `live>` it uses the mapping of the kernel. White on
  blue: with the red and the blue swapped, as on some screens, it's white on
  red, and so there is no need to know the format of a pixel.
- **A serial port.** One byte at a time, by polling, with a limit on each wait.
  After a wait that gets to the limit, the port is not used anymore. The writer
  sets the speed at each panic, also if the driver has done it: seven writes to
  the port are simpler than a way to know.

It holds no lock and shares no state with the terminal. So a panic in the
middle of a drawing, or with the terminal's lock held, changes nothing [done].

**It does not scroll.** From step 3, long output is shown page by page: after a
screen, "-- more --" waits for a key, then the screen is cleared and the text
goes on from the top. That is far less code than scrolling a framebuffer, and it
bounds every command. On a serial port there are no pages: the program on the
other side keeps everything.

### The reader

- **A keyboard of the old kind (PS/2):** two ports. One says if a byte is
  waiting, and whether it comes from the mouse; the other gives it. A table of
  about 200 bytes turns the codes of the keys into letters, digits and
  punctuation, with Shift. US layout only.
- **A serial port:** one register says if a byte is waiting, and if a break
  came; another gives the byte.
- **riscv64:** the console of the firmware [seen], or the port directly.

**About "only the keyboard interrupts, handled in a sync way".** There are two
ways to do it. One is to enable the interrupts with only the keyboard unmasked,
and give it a handler of the world. That needs the interrupt controller to be in
a good state, a handler for the interrupts that come by mistake, and it does not
work if the panic is inside the handler of the keyboard. The other is polling,
with the interrupts disabled all the time. Polling needs nothing but the two
ports, and it works everywhere: in a handler, with the interrupts disabled, in
the handler of an interrupt that cannot be disabled. **Polling is the one to
choose.** The keyboard is still served in a synchronous way, by the loop of the
prompt, and no handler of the kernel runs. The price is a CPU that spins while
it waits for a key, on a machine that has nothing else to do.

**USB keyboards.** Tilck has no USB driver. Such a keyboard works only while
the firmware pretends that it is of the old kind, which is common on machines
that boot the old way (BIOS) and rare with UEFI [manual]. Where it does not
work, it does not work for the shell either. The answer there is the serial
port: part 9.

### Taking over in `live>`

The owner's words: once the debugger runs on a tty, it takes it over completely;
maybe it should not use the tty at all. It does not use it:

- **The screen.** The debugger asks the terminal to stop drawing. That exists
  already, for the programs that draw on the framebuffer by themselves. Then it
  writes with its own writer. At `quit` it asks the terminal to draw everything
  again, from the copy that the terminal keeps [read]. Meanwhile the other
  programs write to the terminal as always, and see no difference.
- **The keyboard.** While a session has it, the first lines of the interrupt
  handler put each code in a small buffer of the debugger, instead of the one of
  the driver. Nothing else of the driver runs. The handler still looks for the
  key of the debugger, always: it is one comparison for each code.
- **A serial port.** The input is taken in the same way. The output cannot be
  taken over without delaying or losing what the other programs write, so it is
  mixed, as the lines of `printk()` are mixed with a shell today.

After a `go` that started inside a handler, the screen is drawn again by the
debugger's thread, which the handler wakes on its way out.

## 8. The commands

The commands of the first design stay, and so do its two findings: that `ps`
with "what each task waits for" and `bt` of any task would have explained most
of the hangs in our history, and how to begin the backtrace of a task that does
not run. What changes is where the data comes from.

### What changes: readers instead of helpers

The first design asked each subsystem for a function that copies one item into
a small struct. That is code of the kernel, running over structures that may be
broken: the owner's rule excludes it, in `live>` too.

Instead there are **readers**: small functions that see the memory only through
the checked read. The reader of the tasks copies a `struct task`, judges the
copy (part 4) and fills a line of `ps`. It uses the real type, so a change of
the struct reaches the reader at the next build.

All the readers are in one directory, `kernel/dbg/`, for two reasons:

- **A check at build time.** The objects of that directory may refer to a short
  list of symbols: the checked read, `vsnprintk()`, the lookup of a symbol. No
  allocator, no lock, no `printk()`, no tty. A script compares, and the build
  fails otherwise. That turns "the debugger calls nothing" into a fact.
- **Tests on the host.** A reader that sees memory through one function can be
  given a fake memory. The unit tests feed it random bytes and broken lists: it
  has to end, and to say what is broken.

`dp`, the debug panel, keeps its own code. It is a program that trusts a
working kernel: another job.

### `ps` when the tree of the tasks is broken

The tasks are in a tree, by number. `ps` walks it with the rules of part 4. If a
branch is broken, it says where, and shows the rest.

There are other ways to reach a task, and they exist already [read]: the tree of
the tasks that can run; the list of the children of each process, from the first
process down; and the pointer to the current task. When the first tree is
broken, `ps` adds what these find, and says for each line how it was found:

    > ps                                                          [drawn]
    the tree of the tasks is broken under the task 34: 2 branches skipped
      TID  PID S NAME              WAITS FOR                  FOUND BY
        1    1 s init              a child, in sys_wait4      tree
       33   33 s ash               a child, in sys_wait4      tree
       35   35 r cat /dev/zero     the CPU                    can-run tree
       37   37 s cp a b            mutex 0xc7b83010 of 41     child of 33
    ?  41    ? ? (state 0x6b6b6b6b, stack 0x6b6b6b6b)         child of 33

A third way, for later: with isolated stacks, every kernel stack is in one
range of addresses. If each stack kept a pointer to its task, a scan of that
range would find every task with no list at all. It costs one store when a task
is created. Not now: the ways above come for free.

### The list

In the order in which I would write them.

| Command | What it shows | Works in |
|---|---|---|
| `bt [tid...]` | The kernel backtrace: of the current task, of some, of all. Through an interrupt or a fault it goes on with the function that was interrupted. | all |
| `ps` | The tasks, and what each one waits for: the object, the time left, the function. | all |
| `regs [tid]` | The registers that a task saved. | all |
| `read`, `print` | Memory at an address, as today, with two more formats: a pointer with its symbol, a string. | all |
| `log [n]` | The last lines that the kernel printed. It needs `printk()` to keep them: step 7. | all |
| `screen` | What the terminal had on it, and what had gone up, read as data. | `panic>`, `stopped>` |
| `pte <addr> [pid]` | The entry of the page tables, its flags, the page behind it. | all |
| `what <addr>` | What an address is: a symbol, the stack of a task, a block of the heap. | all |
| `locks` | The mutexes that somebody waits for, who has them, the circles. | all |
| `top` | For one second, who uses the CPU. | `live>` |
| `mem`, `maps`, `files`, `irq`, `timers` | As in the first design. | all |
| `mmap` | The map of the RAM: the world's copy, and the kernel's. | all |
| `watch <addr>` | Stops the kernel when somebody writes there. Last. | all |
| `stop`, `go`, `quit`, `reboot` | Part 5. | |

`screen` replaces something that works today: with `-pk`, after a panic, the
text that had gone up can be scrolled back with Shift+PgUp. That runs the code
of the terminal, so it goes away. `screen` reads the same text from the memory
of the terminal, with checked reads, page by page.

Not planned: breakpoints and single step. But the hard part of them, a debugger
that stops the kernel anywhere and lets it go on, is what `stopped>` is. So a
small server for the real GDB, on a serial line, becomes a modest addition: the
same world, the same checked reads, the same polling of the port. Later, as the
owner said.

### The backtrace of a task that does not run

Unchanged from the first design [seen, then]. A task that leaves the CPU saves
its registers on its kernel stack. If it gave up the CPU in the kernel, the
walk begins right above the saved registers. If an interrupt took the CPU away,
it begins from the saved instruction pointer and frame pointer. If the task was
in its program, there is nothing of the kernel to show. Then the frame of each
function leads to the one of its caller, and two checks stop a damaged chain:
each frame is inside the stack of that task, and above the one before. All the
builds keep the frame pointers, release too. With the checked read under it, the
walk needs no care of its own: a bad frame is a read that is refused.

## 9. The real machines

The owner's machine with a serial port has it as a device in memory (MMIO), not
at the ports of the classic COM1. The debugger of this page is made for that
case: for it, a serial port is three numbers. Where it is, how its registers are
reached, how far apart they are. It needs no interrupt and no driver.

In the tree [read]: a driver for the classic ports on x86, by port numbers
only; a driver for the same chip in memory, for riscv64, found through the
device tree; the list of the PCI devices; the ACPI tables, through ACPICA.
What is missing:

| What | About | What it gives |
|---|---|---|
| One driver for the chip, with the registers reached either way. | 150 lines, mostly moved | The base for the rest. |
| A boot option with the address, like `-uart mmio,0xfe032000`. | 60 lines | **The debugger and the report of a panic on that port.** The address can be read once with another system. |
| Input for the shell by asking the port at each tick. The kernel has no driver for the newer interrupt controller of the PC, so the interrupt of such a port cannot be used. | 60 lines | A shell on that port. One check per tick, only when the option is given. |
| Discovery: the ACPI table that describes the debug port (SPCR), then the PCI class of the serial ports. | 160 lines | No option to type. |

The first two rows are what matters here: about 200 lines, and the machine has
a console that needs no screen and no keyboard, that another PC can record, and
that still works when everything else is dead. Some ports of this kind need
their clock turned on first: I don't know if the owner's does.

It is another piece of work, and it needs the machine on the desk. It can come
at any point after step 1, and its value grows with step 3. The server for GDB,
one day, would read and write its bytes through the same three numbers.

## 10. What can still go wrong

The design argued against, one case at a time.

**What cannot be survived.**

- **The code of the kernel is overwritten where the world lives.** All of the
  image is mapped writable, code included [read]. A wild write there is fatal.
  The image is 1 MB out of all the RAM, and the world is 6 KB of it. To make the
  code read-only, the kernel would need small pages for its own image, and that
  costs something on every path.
- **The image of the kernel is gone from the page tables in use.** Then the CPU
  cannot fetch the first instruction of `panic()`, nor the handler of the fault
  that follows: a reset.
- **A broken IDT or GDT, and a fault or an interrupt before anybody calls
  `panic()`.** The CPU cannot reach any handler: a reset. If the kernel notices
  first, through an `ASSERT`, the world survives it [seen].
- **riscv64: a bad stack pointer at a trap,** until the check of part 6 exists.
- **A hang with the interrupts disabled.** No panic happens and no key arrives.
  On x86 an interrupt that cannot be disabled (NMI) ends in `panic()`, and so in
  the world; some servers have a button for it. An ordinary PC and riscv64 have
  nothing.
- **The hardware.** Bad RAM under the world; a loss of power.

**What is left to bugs, and what bounds them.**

- **The world's own code.** It is the part that has to be right, so it has to
  stay small: every line of it is one that can be wrong. The check of the
  symbols at build time, the tests of part 11 and the guard stand behind it.
- **An endless loop in the world.** The guard catches faults, not loops, and
  with the interrupts disabled a loop is forever. So every loop is counted:
  the waits for a device, the walks of the lists, the lines of a command.
- **`vsnprintk()` and the lookup of the symbols** are code of the kernel. They
  run under a guard.
- **The copies made at boot** can be overwritten later. The checksum notices,
  and the fallbacks are poorer but safe.
- **The stack of the world overflows.** There is no guard page under it. No
  function of the world calls itself, so its deepest use can be measured once:
  it was 2.1 KB out of 8. To measure again when the prompt is there.
- **A panic in the middle of the report** needs a stack too. It takes the lower
  half of the same one: what is above it is the guard to go back to, and all the
  rest has no use anymore [done].
- **`-pk` on a kernel with a broken GDT or IDT.** Today's debugger needs them,
  and to load a broken one is a reset: the report on the screen would be lost.
  So the world looks first at what it's going to load, and if something is wrong
  there is just the report [done]. It's only until step 3: the prompt of the
  world needs nothing of that.
- **An interrupt that cannot be disabled, in the few instructions of the
  switch.** The tables are half changed. Rare, and the result is a second
  entry into `panic()`, which is treated as a part that failed.
- **In `live>`:** a broken scheduler or terminal makes `live>` hang or show
  garbage. The two calls to the terminal are the only code of the kernel that
  `live>` runs on a structure that could be broken, and a panic there is
  possible. Who suspects the terminal presses the key three times.
- **`go` on a kernel that was already broken.** The person chose it.

## 11. The cost, and the tests

### The cost

**Lines** of new code, estimated from the prototype, which is 980 lines for
i386 and 480 for riscv64 and has most of the first three rows:

| | Lines | Built when |
|---|---|---|
| The world: switch, tables, handlers, guard | 350 for i386, 150 for riscv64 | always |
| The checked read, the copy of the map | 120 | always |
| The writer: text, framebuffer, serial | 200 | always |
| The report | 250 | always |
| The same four rows, as they are now on i386, 320 of them comments | 1,660 | always |
| The reader, the prompt | 250 | panic debugger |
| The commands, with their readers | about 1,000 | panic debugger |
| `live>`, the key, `stop` and `go` | 250 | runtime debugger |
| Tests | 400 | |

About 400 lines go away: the two `panic()` of today, the special state of the
tty and of the wait conditions in a panic, the input and output of today's
debugger.

**Bytes** [done, on i386]. In the smallest configuration, `minimal`, the new
code is **6.3 KB**, and 1.7 KB of old code are gone. A release build has 13 KB
more of code and constants, self tests included: it's made to be fast and not
small. A debug build has 9 KB more, thanks to the new `ASSERT`. Today's debugger
is 5.2 KB [seen].

**Memory, all reserved in the image, none allocated** [done]: the stack of the
world 8 KB, the stack for the double fault 2 KB, the page directory 4 KB, the
rest under 1 KB: **15 KB in every kernel.** Until step 3, a kernel with the
panic debugger has 4 KB more: a copy of the text of the report, to show it on
the terminal too. The runtime debugger adds one kernel thread.

**Boot time:** the two copies and their checksum: see part 2. One kernel thread
more, when the runtime debugger is built.

**The hot paths:** the scheduler, the system calls and the switch between tasks
get nothing. The timer gets one comparison, for the check of part 5. The handler
of the keyboard gets one comparison for each code, and one test of a flag. The
handler of the serial port tests one bit of a register that it reads anyway. On
riscv64, about 6 instructions at each trap that comes from kernel code.

### The tests

"Nothing that it does can crash the system" is a promise until each part of the
kernel has been broken on purpose. The prototype has the method, and a part of
the cases.

| Kind of failure | How a test causes it | On i386 |
|---|---|---|
| Kernel stack overflow | A function with a local array as big as the stack. | [done] |
| No stack left | `panic()` with room just for its arguments, and an `ASSERT` with none at all. | [done] |
| Broken frame pointer | Garbage in the register, then `panic()`. | [done] |
| Broken stack pointer at a fault | The same for the stack pointer, then a fault. | [done] inside the world |
| Broken page directory | Zero its entries, but the ones of the stack in use and of the kernel. | [done] |
| Broken IDT, broken GDT | Fill the table with zeros, then `panic()`. | [done] |
| Terminal's lock held, in the middle of a drawing, inside `printk()`, interrupts disabled | Take the lock, set the flag, disable preemption and interrupts, then `panic()`. | [done] |
| Broken terminal | Garbage in the pointers to it. | [done] |
| No current task, or a garbage one | Early in the boot; set the pointer. | [done] |
| Bad argument in the message | `%s` with a bad pointer, also in the middle of good arguments of all the sizes. | [done] |
| Panic in the system call of a program | A system call of Tilck that runs a function of the kernel by name. | [done] |
| Panic in an interrupt handler | `panic()` from the handler of an interrupt that nobody uses, raised with `int`. | [done] |
| Panic in an NMI | QEMU's command `inject-nmi`, to a kernel in a loop with the interrupts disabled. | [done] |
| Broken heap | Overwrite the metadata of the allocator, then `panic()`. | [done] |
| Panic before the console exists | A command line that is too long: the kernel panics when it reads it, before the map of the memory, the heaps and the GDT. | [done] |
| A defect of the report itself | Garbage in the word that says where the guard is, then a fault. | [done] |
| A broken list, a broken tree | The readers on the host, with a fake memory. | no |

Each case is a kernel self-test that ends in a panic on purpose. The runner has
a type of test for them, `panic`: a test passes when the report has the expected
lines, and fails if the machine resets or hangs, if there are two reports, or if
a part of the report was stopped by a fault [done]. They are in `tests/panic`.
All of them, each with KVM and without, take less than 2 seconds.

And four more:

- **Random reads:** 200,000 addresses, no fault [done]. In every run of the
  cases that damage something.
- **The guard:** a fault, two double faults and a panic, on purpose, inside the
  world. Each one ends its part, and the next part runs [done, in the same
  runs].
- **Stop and go:** 100,000 times, then the system is used normally [seen].
- **With and without KVM, always.** The first prototype passed with KVM and
  failed without. It read the arguments of `panic()` from the old stack, which
  its own page tables do not map, and it worked only because the CPU still had
  the old translations cached. One kind of CPU keeps them, the other does not.
  The real code had another mistake of the same kind, found in the same way: see
  "When it is prepared", in part 2.

What these tests do not see: the screen. The serial port is enough for the text
of the report. The unit tests check what the writer draws, and the mapping of
the framebuffer was checked by eye, on a screenshot of QEMU.

## 12. The steps

Each one is useful alone. The first two are the ones that every kernel gets.

**1. The world and the report, on i386. [done]** The way in with no stack, for
`panic()` and for `ASSERT`, the switch, the checked read, the writer, the report
in parts, the cases of part 11 in the test suite. `panic()` no longer calls the
tty, the terminal or `printk()`. Today's debugger is still reached with `-pk`,
after the report: only then the kernel's own tables come back, and the tty and
the interrupts are prepared. It needs a terminal and a current task that can be
read, or the report is all that there is.

The code is in `kernel/dbg/`, for what all the architectures can share, and in
`kernel/arch/i386/`: `world.c`, `panic.c` and the two files in assembly beside
them. `include/tilck/kernel/dbg.h` is the place to begin. The other
architectures don't build `kernel/dbg/` yet.

**2. The same on riscv64,** and the check at the entry of the traps (part 6).

**3. The prompt inside the world.** The reader by polling, and today's
commands on top of the checked read, plus `screen`. The special state of the tty
and of the interrupts in a panic goes away. `panic()` no longer touches the
tasks: today, with `-pk`, it marks them all as stopped, and that destroys what
`ps` would show.

**4. `ps`, `bt` of any task, `regs`.** With their readers, and the tests on the
host. From here, a hang that ends in a panic can be explained.

**5. `live>` with its own console, `stop`, `go`, `quit`.** The program
`debugger` stops using the tty. The counter for the clock and for the keyboard.

**6. The key and the break.** Once for `live>`, three times for a panic.

**At any time: the kernel that notices a hang by itself** (part 5). A few lines
in the timer's handler. It needs nothing of the rest, and it is worth it also
without a debugger.

**7. `log`:** `printk()` keeps the last lines, and the report shows them.

**8. The other commands,** in the order of part 8.

**Beside these:** the serial port of the real machines (part 9), at any point
after step 1.

**What I think of "the robust panic first".** It is the right order, for three
reasons. Every kernel gets it, and a panic on a real machine is one chance to
see something. Everything after stands on it, so its tests protect the rest
from the first day. And it can be judged alone: the table of part 1 is the
measure. One care: it changes what every panic looks like, so the tests that
read a report move in the same step.

**Where today's code goes.** The system call, the program and the two build
options stay. The parsing of a line and the simple commands move to
`kernel/dbg/` and are rewritten on the checked read. `fault_resumable_call()`
stays for the rest of the kernel; the world has its own guard, because that one
keeps its state in the current task. The `panic()` of riscv64, the marking of
the tasks as stopped, the panic state of the tty and the handling of a fault
"while in panic state" go away with steps 2 and 3. On i386, the old `panic()` is
gone.

## 13. The questions

### Decided by the owner, on 2027-01-01

- **On riscv64, the entry of the traps gets the check** of the stack pointer,
  for the traps that come from kernel code: about 6 instructions (part 6). It
  can be revisited if there is a better idea.
- **The key has a simple name,** Ctrl+Alt+\, beside Alt+SysRq that many
  keyboards don't have.
- **Three times with no answer is a panic,** with the debugger. Not a second way
  to freeze the kernel, as the second version of this page proposed.
- **A hang with the preemption disabled is found by the kernel itself** (part
  5), with a panic in all the builds: 10 ms on a real machine, 50 ms with KVM,
  as long as a VM that is starved never causes a false alarm. CI's options of
  QEMU can change for that.
- **`panic()` begins with a routine that uses no stack** (part 2).

### Open

**After a panic, should the prompt of the debugger open by itself?**
Today a panic prints its report and the machine halts; the debugger opens only
if the kernel was booted with the option `-pk`. In this design the prompt reads
the keyboard by asking the device directly, so it needs nothing from the kernel
that has just failed, and cannot make things worse. And on a real machine, the
panic that nobody expected is the one of a kernel that was not booted with
`-pk`.
*The owner will look at this one later: until then, `-pk` stays as it is. My
recommendation: yes, when the panic debugger is built in, with a boot option to
halt or to reboot instead, for a product.*

## 14. What changed from the first design

- **The trust.** The first design called the terminal, `printk()` and a helper
  of each subsystem. This one calls none of them in a panic, and in `live>` only
  the two calls to the terminal.
- **The key.** The first design turned it into a panic, always, and only with a
  boot option. Now it opens a debugger that stops nothing, and it is a panic
  only when the kernel does not answer. The first design also said that a
  debugger opened inside the interrupt handler gets no input. That is true for
  input that comes with an interrupt, and false for polling [seen].
- **The output.** The first design wanted the text on the standard output of the
  program, for pipes and files. The owner's answer was no: more layers, more to
  go wrong. The text goes to the device.
- **`dp` and the debugger** were going to share their code. They don't: one
  trusts the kernel, the other must not.
- **Breakpoints** were ruled out because a debugger that stops the kernel
  anywhere and lets it go on was "more work than all the rest". That debugger is
  now the step 5, and the prototype had it in about 100 lines, on top of the
  world.

What stays: the cases from our history, `ps` and `bt` first, the backtrace of a
task that does not run, no backtrace of the programs, one build option for each
of the two debuggers and no more.

## How each claim was checked

**With the prototype** [seen]: 980 lines for i386 and 480 for riscv64, on top
of the kernel of 2027-01-01, run only in QEMU, then removed.

- The eleven cases of part 1: each with today's path and with the prototype,
  with KVM and without. On riscv64: the garbage current task and the stack
  overflow, in emulation.
- The checked read: 200,000 random addresses, in each of those runs.
- The guard: a read at the address 0x10, and twice a push with the stack
  pointer at 0x1000, in each run. On riscv64: a fault, and twice a store with
  the stack pointer at 0x1000.
- The key: Alt+SysRq sent by QEMU to a kernel at the prompt of its shell. On a
  text screen, loaded directly, and on a framebuffer of 800x600, through the
  bootloader. Commands typed at the prompt, `go`, commands typed in the shell,
  and all of it once more. With KVM only.
- Stop and go: 100,001 times from a self-test, then the test ended normally.
  The times are from the counter of the CPU.
- The console of the firmware on riscv64: five characters sent to QEMU's
  standard input.
- The sizes: `size` on the objects of the prototype, in debug builds.

**With the code in the tree** [done]: the tests in `tests/panic`, in a debug
build, in a release build with and without the sanitizer, with the kernel
outside of the linear mapping (`KRN32_LIN_VADDR=0`) and without the tracking of
the nested interrupts; the unit tests `dbg_*`; the screenshots of a panic in
text mode and on a framebuffer, and of the debugger of `-pk` after it.

**Not tried:** the break on a serial line, with this prototype (the first design
tried it, with the old debugger); `live>`, and so the taking over of a terminal
and the counter after `go`; the first press of the key; a real keyboard and a
real machine; the check at the trap entry of riscv64; the readers on the host.

**By reading the code** [read]: the walk of `panic()`; where the recovery from
a fault keeps its state; that the image is mapped writable; what the terminal
does when asked to stop and to draw again; what the thread of the clock does
with a difference; the structures that link the tasks; what the tree has for
serial ports, PCI and ACPI.

**From manuals** [manual]: x86_64 and aarch64; the break; USB keyboards and the
firmware; serial ports in memory and the table SPCR.
