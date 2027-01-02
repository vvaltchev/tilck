# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-class-docstring
#
# The cases of the panic tests: see the README in this directory.

from dataclasses import dataclass, field
from typing import List

@dataclass
class PanicCase:
    name: str
    what: str                   # what happens, for who reads the output
    cmd: str                    # what the devshell runs to get there, or ''
    expected: List[str]         # regular expressions: the lines of the report
    absent: List[str] = field(default_factory=list)     # and what must not be
    opts: str = ''              # more options for the kernel
    nmi_after: str = ''         # send an NMI when the VM writes this
    archs: List[str] = field(default_factory=lambda: ['i386'])
    needs: List[str] = field(default_factory=list)      # build options

    # After the ones above, the lines of i386's small world. TODO: the other
    # architectures have to get there.
    expected_i386: List[str] = field(default_factory=list)

BANNER = r'^\*+ KERNEL PANIC \*+$'

# What the self tests that break something pass to panic()
DAMAGE_MSG = r'^after the damage \[a string\]\[-123\]$'

# The same, as it is in the source
DAMAGE_TEXT = r'^panic\("after the damage \[%s\]\[%d\]"\)$'

# The report goes on after the faults in it: see check_small_world()
SMALL_WORLD_OK = r'^Small world: OK$'

# A self test is a kernel thread
TASK = r'^Current task \[KERNEL\]: tid: +\d+ \[se_internal_run\]'
BROKEN_TASK = r'^Current task: 0xdead0000, not readable$'

# A bad pointer for a `%s`. The small world says it in place of the string.
BAD_STR = r'<0x0*4d2: not readable>'
OLD_BAD_STR = r'Got fault \d+ while trying to print the panic message'

# The small world has to say also that it's too early for its map of the RAM
EARLY_TEXT = (r'^(Too many arguments|panic\("Too many arguments"\)\n'
              r'No map of the RAM: .+)$')

# A function in the backtrace. The offset can be a decimal or a hex number.
def func(name):
    return rf'^\[0x[0-9a-f]+\] {name} \+ [0-9a-fx]+$'

# The line that says where the fault was
def fault_in(name):
    return rf'^.+ \[\d+\] at \[0x[0-9a-f]+\] {name} \+ \d+$'

CASES = [

    PanicCase(
        name='plain',
        what='nothing is broken',
        cmd='selftest panic',
        expected=[
            BANNER,
            r"^test panic \[str: 'test string'\]\[num: -123\]$",
            TASK,
            func('selftest_panic'),
            func('se_internal_run'),
        ],
        archs=['i386', 'riscv64'],
    ),

    PanicCase(
        name='bad_str',
        what='a bad pointer for a %s in the message',
        cmd='selftest panic2',
        expected=[
            BANNER,
            rf"^test panic \[str: '{BAD_STR}'\]\[num: -123\]$|{OLD_BAD_STR}",
            TASK,
            func('selftest_panic2'),
        ],
        archs=['i386', 'riscv64'],
    ),

    PanicCase(
        name='syscall',
        what='in the system call of a program',
        cmd='call_kfunc selftest_panic',
        expected=[
            BANNER,
            r"^test panic \[str: 'test string'\]\[num: -123\]$",
            r'^Current task \[USER\]: tid: +\d+, pid: +\d+',
            func('selftest_panic'),
        ],
        expected_i386=[func('(sysenter_entry|syscall_int80_entry)')],
        archs=['i386', 'riscv64'],
    ),

    PanicCase(
        name='regs',
        what='with the registers (-pr)',
        cmd='selftest panic',
        opts='-pr',
        expected=[
            BANNER,
            r'^eflags: 0x[0-9a-f]{8} \[ .*\], IOPL: 0$',
            r'^ss: +0x00000010, cs: +0x00000008, ds: +0x00000010, esp: 0x',
            r'^eip: 0x[cf][0-9a-f]{7}, eax: 0x[0-9a-f]+, ecx: 0x[0-9a-f]+, edx: ',
            r'^ebx: 0x[0-9a-f]+, ebp: 0x[0-9a-f]+, esi: 0x[0-9a-f]+, edi: ',
        ],
    ),

    PanicCase(
        name='mmap',
        what='with the memory map and no backtrace (-pm -nobt)',
        cmd='selftest panic',
        opts='-pm -nobt',
        expected=[
            BANNER,
            r'^ +START +END ',
            r'^00\) 0x0{16} - 0x',
            r'^\d+\) .+, KRNL\) \[',
        ],
        absent=[r'^(Backtrace|Stacktrace)', r'\] selftest_panic '],
    ),

    PanicCase(
        name='page_fault',
        what='a page fault of the kernel, in a printk()',
        cmd='selftest panic3',
        expected=[
            BANNER,
            r'^PAGE FAULT in attempt to READ 0x0*4d2 from kernel',
            TASK,
            func('asm_(fault|trap)_entry'),
        ],
        # On riscv64, what comes after a trap in the backtrace is garbage
        expected_i386=[func('se_internal_run')],
        archs=['i386', 'riscv64'],
    ),

    PanicCase(
        name='stack_end',
        what='a write after the end of the kernel stack',
        cmd='selftest so1',
        needs=['KRN_STACK_ISOLATION'],
        expected=[
            BANNER,
            r'^PAGE FAULT in attempt to WRITE 0x[0-9a-f]+ from kernel',
            r'^Page Fault \[14\] at ',
            TASK,
            r'^--- Page Fault \[14\] ---$',
            func('selftest_so1'),
        ],
    ),

    PanicCase(
        name='double_fault',
        what='an overflow of the kernel stack',
        cmd='selftest so3',
        needs=['KRN_STACK_ISOLATION'],
        expected=[
            BANNER,
            fault_in('do_cause_double_fault'),
            TASK,
            r'^--- Double Fault \[8\] ---$',
            func('do_cause_double_fault'),
            func('se_internal_run'),
        ],
    ),

    PanicCase(
        name='stack_full',
        what='the kernel stack has room just for the call of panic()',
        cmd='selftest panic_stack_full',
        expected=[
            BANNER,
            r'^at the end: -123$',
            TASK,
            func('selftest_panic_stack_full'),
            SMALL_WORLD_OK,
        ],
    ),

    PanicCase(
        name='no_stack',
        what='an ASSERT that fails with no stack at all',
        cmd='selftest panic_no_stack',
        expected=[
            BANNER,
            r"^ASSERTION 'read_cr3\(\) == 0' FAILED in .+/se_panic\.c:\d+$",
            TASK,
            func('selftest_panic_no_stack'),
            func('se_internal_run'),
            SMALL_WORLD_OK,
        ],
    ),

    PanicCase(
        name='strings',
        what='a bad pointer for a %s in the middle of good ones',
        cmd='selftest panic_strings',
        expected=[
            BANNER,
            r'^panic\("strings: \[%s\]\[%lld\]\[%s\]\[%\*d\]\[%s\]"\)$',
            rf'^strings: \[{BAD_STR}\]\[1234567890123\]\[on the stack\]'
            r'\[   42\]\[last\]$',
            TASK,
            func('selftest_panic_strings'),
            SMALL_WORLD_OK,
        ],
    ),

    PanicCase(
        name='no_guard',
        what='a fault in the report itself, outside of any guard',
        cmd='selftest panic_no_guard',
        expected=[
            BANNER,
            TASK,
            func('selftest_panic_no_guard'),
            r'^Fault 14 at 0x[0-9a-f]+, in the report itself$',
        ],
    ),

    PanicCase(
        name='task',
        what='the pointer to the current task is garbage',
        cmd='selftest panic_task',
        expected=[
            BANNER,
            DAMAGE_TEXT,
            DAMAGE_MSG,
            BROKEN_TASK,
            func('selftest_panic_task'),
            SMALL_WORLD_OK,
        ],
    ),

    PanicCase(
        name='task_str',
        what='the same, and a bad pointer for a %s in the message',
        cmd='selftest panic_task_str',
        expected=[
            BANNER,
            DAMAGE_TEXT,
            rf'^after the damage \[{BAD_STR}\]\[-123\]$',
            BROKEN_TASK,
            func('selftest_panic_task_str'),
            SMALL_WORLD_OK,
        ],
    ),

    PanicCase(
        name='term',
        what='the pointers to the terminal are garbage',
        cmd='selftest panic_term',
        expected=[
            BANNER,
            DAMAGE_MSG,
            TASK,
            func('selftest_panic_term'),
            SMALL_WORLD_OK,
        ],
    ),

    PanicCase(
        name='pdir',
        what='the page directory has just the stack and the kernel',
        cmd='selftest panic_pdir',
        expected=[
            BANNER,
            DAMAGE_MSG,
            TASK,
            func('selftest_panic_pdir'),
            SMALL_WORLD_OK,
        ],
    ),

    PanicCase(
        name='locks',
        what='in the middle of a drawing, and of a printk()',
        cmd='selftest panic_locks',
        expected=[BANNER, DAMAGE_MSG, TASK, func('selftest_panic_locks')],
        expected_i386=[SMALL_WORLD_OK],
        archs=['i386', 'riscv64'],
    ),

    PanicCase(
        name='heap',
        what='the metadata of a heap is garbage',
        cmd='selftest panic_heap',
        expected=[BANNER, DAMAGE_MSG, TASK, func('selftest_panic_heap')],
        expected_i386=[SMALL_WORLD_OK],
        archs=['i386', 'riscv64'],
    ),

    PanicCase(
        name='idt',
        what='the IDT is empty',
        cmd='selftest panic_idt',
        expected=[
            BANNER,
            DAMAGE_MSG,
            TASK,
            func('selftest_panic_idt'),
            SMALL_WORLD_OK,
        ],
    ),

    PanicCase(
        name='gdt',
        what='the GDT is empty',
        cmd='selftest panic_gdt',
        expected=[
            BANNER,
            DAMAGE_MSG,
            TASK,
            func('selftest_panic_gdt'),
            SMALL_WORLD_OK,
        ],
    ),

    PanicCase(
        name='gdt_pk',
        what='the same, and the kernel wants to run its debugger (-pk)',
        cmd='selftest panic_gdt',
        opts='-pk',
        needs=['KERNEL_PANIC_DEBUGGER'],
        expected=[
            BANNER,
            DAMAGE_MSG,
            TASK,
            func('selftest_panic_gdt'),
            r'^No debugger: the GDT or the IDT of the kernel is broken$',
        ],
    ),

    PanicCase(
        name='frame_ptr',
        what='the frame pointer is garbage',
        cmd='selftest panic_frame_ptr',
        expected=[
            BANNER,
            DAMAGE_MSG,
            TASK,
            func('selftest_panic_frame_ptr'),
            r'^\(the next frame is not readable: 0xfe000000\)$',
            SMALL_WORLD_OK,
        ],
    ),

    PanicCase(
        name='irq',
        what='in the handler of an interrupt',
        cmd='selftest panic_irq',
        expected=[
            BANNER,
            DAMAGE_MSG,
            TASK,
            r'^Interrupts: \[ (37|IRQ) \], preemption disabled: \d+$',
            func('panic_irq_handler'),
            r'^--- Interrupt \[37\] ---$',
            func('selftest_panic_irq'),
            SMALL_WORLD_OK,
        ],
    ),

    PanicCase(
        name='nmi',
        what='an NMI, in a loop with the interrupts disabled',
        cmd='selftest panic_nmi',
        nmi_after='Waiting for an NMI',
        expected=[
            BANNER,
            fault_in('selftest_panic_nmi'),
            TASK,
            func('selftest_panic_nmi'),
        ],
    ),

    # The kernel panics as soon as it reads a command that is too long
    PanicCase(
        name='early',
        what='before the memory map, the heaps and the console',
        cmd='',
        opts='-cmd' + ' x' * 17,
        expected=[BANNER, EARLY_TEXT, func('kmain')],
        expected_i386=[
            r'^The messages before the panic:$',
            r'Kernel cmdline: ',
        ],
        archs=['i386', 'riscv64'],
    ),
]
