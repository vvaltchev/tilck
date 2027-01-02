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

    # After the ones above, the lines that come only on i386
    expected_i386: List[str] = field(default_factory=list)

BANNER = r'^\*+ KERNEL PANIC \*+$'

# What the self tests that break something pass to panic()
DAMAGE_MSG = r'^after the damage \[a string\]\[-123\]$'

# A self test is a kernel thread
TASK = r'^Current task \[KERNEL\]: tid: +\d+ \[se_internal_run\]'

# A function in the backtrace. The offset can be a decimal or a hex number.
def func(name):
    return rf'^\[0x[0-9a-f]+\] {name} \+ [0-9a-fx]+$'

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
            r'Got fault \d+ while trying to print the panic message',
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
            TASK,
            func('asm_fault_entry'),
        ],
    ),

    PanicCase(
        name='double_fault',
        what='an overflow of the kernel stack',
        cmd='selftest so3',
        needs=['KRN_STACK_ISOLATION'],
        expected=[
            BANNER,
            r'^\[Double fault\]',
            TASK,
            func('se_internal_run'),
        ],
    ),

    PanicCase(
        name='locks',
        what='in the middle of a drawing, and of a printk()',
        cmd='selftest panic_locks',
        expected=[BANNER, DAMAGE_MSG, TASK, func('selftest_panic_locks')],
        archs=['i386', 'riscv64'],
    ),

    PanicCase(
        name='heap',
        what='the metadata of a heap is garbage',
        cmd='selftest panic_heap',
        expected=[BANNER, DAMAGE_MSG, TASK, func('se_internal_run')],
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
            func('se_internal_run'),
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
            func('se_internal_run'),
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
            func('asm_irq_entry'),
        ],
    ),

    PanicCase(
        name='nmi',
        what='an NMI, in a loop with the interrupts disabled',
        cmd='selftest panic_nmi',
        nmi_after='Waiting for an NMI',
        expected=[
            BANNER,
            r'Non Maskable Interrupt',
            TASK,
        ],
    ),

    # The kernel panics as soon as it reads a command that is too long
    PanicCase(
        name='early',
        what='before the memory map, the heaps and the console',
        cmd='',
        opts='-cmd' + ' x' * 17,
        expected=[BANNER, r'^Too many arguments$', func('kmain')],
        archs=['riscv64'],
    ),
]
