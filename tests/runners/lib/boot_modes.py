# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-function-docstring, missing-class-docstring
#
# The ways to boot the VM of a test, and to give it the command of the test:
#
#    direct    QEMU loads the kernel itself, with -kernel, and the command is on
#              the kernel's command line, with -append: the kernel runs it in
#              place of the shell. No disk image and no bootloader.
#
#    loader    QEMU boots the disk image, as a real machine does, with Tilck's
#              own bootloader or with U-Boot. When the shell shows its prompt on
#              the serial port, the command is written there.
#
# Both write the same things on the serial port when the test ends: how to read
# them is not a matter of the boot mode.

import subprocess
from collections import namedtuple

from .detect_kvm import is_kvm_installed
from .env import DUMP_COV, VM_MEMORY_SIZE_IN_MB
from .stdio import msg_print

INIT_PATH = '/initrd/bin/init'
DEVSHELL_PATH = '/initrd/usr/bin/devshell'

# The kernel cuts the words of its command line that are longer than this. See
# MAX_CMD_ARG_LEN in include/tilck/kernel/cmdline.h.
KERNEL_CMDLINE_MAX_WORD = 255

# What a boot mode needs to know about the build: the values come from CMake
VmConfig = namedtuple('VmConfig', [
    'arch',
    'qemu_bin',
    'common_opts',  # QEMU's options for any VM, as a list
    'machine_opts', # the ones that select the machine
    'arch_opts',    # the ones to boot the disk image: machine, disk etc.
    'image_file',   # the disk image
    'kernel_file',  # the file for -kernel
    'fatpart_file', # the file for -initrd
])

# A test name is one or more words, as written on a command line. A word can be
# a list of tests, separated by commas (run_all_tests -c -f): when it is too
# long for the kernel, make more words of it. That is the same for the devshell,
# which takes any number of lists.
def split_long_words(test_name):

    words = []

    for word in test_name.split(' '):

        curr = ''

        for name in word.split(','):

            if curr and len(curr) + 1 + len(name) > KERNEL_CMDLINE_MAX_WORD:
                words.append(curr)
                curr = ''

            curr += (',' if curr else '') + name

        words.append(curr)

    return ' '.join(words)

# The options of QEMU that do not depend on what it boots. With `kvm`, the VM
# uses KVM where it's there.
def get_common_args(vm, kvm=True):

    args = []

    if vm.arch in ['i386', 'x86_64']:
        # With this device, the kernel can turn off the VM
        args += ['-device', 'isa-debug-exit,iobase=0xf4,iosize=0x04']

    if kvm and is_kvm_installed():
        args += ['-enable-kvm', '-cpu', 'host']

    return args

# The ones to make QEMU load the kernel itself and give it `cmdline`. Where the
# serial port goes is up to the caller.
def get_direct_boot_args(vm, cmdline, kvm=True):

    return [
        vm.qemu_bin,
        '-m', str(VM_MEMORY_SIZE_IN_MB),
        *vm.common_opts,
        *vm.machine_opts,
        '-kernel', vm.kernel_file,
        '-initrd', vm.fatpart_file,
        '-append', cmdline,
        *get_common_args(vm, kvm),
    ]

class BootMode:

    def __init__(self, vm, test_type, test_name):
        self.vm = vm
        self.test_type = test_type
        self.test_name = test_name

class DirectBoot(BootMode):

    stdin = subprocess.DEVNULL

    def get_kernel_cmdline(self):

        init_opts = '-nr -e' # do not respawn the shell, exit at the end
        devshell_opts = ''
        cmd = split_long_words(self.test_name)

        if DUMP_COV:
            init_opts += ' -q'
            devshell_opts += '-dcov '

        if self.test_type == 'selftest':
            init_opts += ' -ns' # do not run the start script
            cmd = 'selftest ' + cmd

        return (f"-sercon -noacpi -pr -cmd {INIT_PATH} {init_opts} -- "
                f"{DEVSHELL_PATH} {devshell_opts}-c {cmd}")

    def get_qemu_args(self):

        args = get_direct_boot_args(self.vm, self.get_kernel_cmdline())
        args += ['-nographic']

        if self.vm.arch == 'riscv64':
            args += ['-monitor', 'none'] # as in arch_opts

        return args

    # The kernel has the command already: there is nothing to do
    def on_shell_prompt(self, process):
        pass

class LoaderBoot(BootMode):

    stdin = subprocess.PIPE

    def get_shell_cmdline(self):

        cmd = "kill -SIGURG 1; devshell "

        if DUMP_COV:
            cmd += "-dcov "

        if self.test_type == 'shellcmd':
            cmd += f"-c {self.test_name}"
        else:
            cmd += f"-c selftest {self.test_name}"

        return cmd + "; exit\n"

    def get_qemu_args(self):

        return [
            self.vm.qemu_bin,
            '-m', str(VM_MEMORY_SIZE_IN_MB),
            '-vga', 'none',
            '-nographic',
            '-drive', f'id=img1,format=raw,if=none,file={self.vm.image_file}',
            *self.vm.common_opts,
            *self.vm.arch_opts,
            *get_common_args(self.vm),
        ]

    def on_shell_prompt(self, process):

        msg_print("Shell cmd found, writing command to stdin!")
        process.stdin.write(self.get_shell_cmdline().encode('utf-8'))
        process.stdin.flush()
        msg_print("Shell cmd written to stdin")

BOOT_MODES = {
    'direct': DirectBoot,
    'loader': LoaderBoot,
}

DEFAULT_BOOT_MODE = 'direct'

def add_boot_mode_option(parser):

    parser.add_argument(
        '--boot',
        choices=list(BOOT_MODES),
        default=DEFAULT_BOOT_MODE,
        help="How the VMs boot. direct: with QEMU's -kernel and the test on "
             "the kernel's command line. loader: from the disk image, with "
             "the bootloader, and the test written to the shell "
             f"(default: {DEFAULT_BOOT_MODE})"
    )
