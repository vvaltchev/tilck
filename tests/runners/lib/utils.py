# SPDX-License-Identifier: BSD-2-Clause

import re
import os
import sys
import fcntl
import base64
import zlib
import subprocess

from enum import Enum
from .stdio import msg_print, raw_print, direct_print

# Constants
TEST_TYPES = ['unit', 'selftest', 'shellcmd', 'serial', 'panic',
              'interactive']
TEST_TYPES_PRETTY = ['Unit tests', 'Self tests', 'Shell cmd tests',
                     'Serial tests', 'Panic tests', 'Interactive tests']

KERNEL_DUMP_GCDA_STR = '** GCOV gcda files **'
KERNEL_DUMP_GCDA_END_STR = '** GCOV gcda files END **'

# Classes
class Fail(Enum):
    success                 = 0
    invalid_args            = 1
    reboot                  = 2
    timeout                 = 3
    panic                   = 4
    shell_no_zero_exit      = 5
    gcov_error              = 6
    shell_unknown_exit_code = 7
    invalid_build_config    = 8
    invalid_system_config   = 9
    no_hello_message        = 10
    user_interruption       = 11
    qemu_msg_parsing_fail   = 12
    qemu_died_unexpectedly  = 13
    some_tests_failed       = 14
    no_tests_matching       = 15
    other                   = 16

# Globals
__g_fail_reason = Fail.success

# Functions
def set_once_fail_reason(reason: Fail):

    global __g_fail_reason

    if __g_fail_reason == Fail.success:
        __g_fail_reason = reason

def get_fail_reason():
    return __g_fail_reason

def no_failures():
    return __g_fail_reason == Fail.success

def any_failures():
    return __g_fail_reason != Fail.success

def reset_fail_reason():

    global __g_fail_reason
    __g_fail_reason = Fail.success

def get_fail_by_code(err_code):

    for f in Fail:
        if f.value == err_code:
            return f

    return None

def is_cmake_opt_enabled(opt):
    return opt.lower() in ["on", "1", "true", "yes", "y"]

def check_cmake_config(config):

    for k, pair in config.items():

        val, exp = is_cmake_opt_enabled(pair[0]), pair[1]

        if val != exp:
            msg_print(f"INVALID CONFIG: expected {k} to be `{exp}`")

            if no_failures():
                set_once_fail_reason(Fail.invalid_build_config)

    if any_failures():
        sys.exit(get_fail_reason().value)


def fh_set_blocking_mode(fh, blocking):

    sys_fd = fh.fileno()

    fl = fcntl.fcntl(sys_fd, fcntl.F_GETFL)

    if not blocking:
        fcntl.fcntl(sys_fd, fcntl.F_SETFL, fl | os.O_NONBLOCK)
    else:
        fcntl.fcntl(sys_fd, fcntl.F_SETFL, fl & ~os.O_NONBLOCK)

def run_gen_coverage_report_tool(gen_cov_tool):

    try:

        subprocess.check_output([gen_cov_tool, '--acc'])

    except Exception as e:

        msg_print(
            f"{gen_cov_tool} generated the exception: {str(e)}"
        )
        msg_print(f"Output of {gen_cov_tool} --acc:")
        direct_print(getattr(e, 'output', '<no output>'))
        msg_print("--- end output ---")
        return False

    return True


def write_gcda_file(file, b64data):

    try:

        data_compressed = base64.b64decode(b64data)
        data = zlib.decompress(data_compressed)

        with open(file, 'wb') as fh:
            fh.write(data)

    except Exception as e:
        msg_print("")
        msg_print(
            f"While writing gcda file '{file}', "
            f"got exception: {str(e)}"
        )
        raw_print(f"b64data:\n<<{b64data}>>\n")
        set_once_fail_reason(Fail.gcov_error)
        return False

    return True

def unrunnable_build_graceful_exit():
    msg_print("This build was NOT meant to be run")
    msg_print("Just exiting with 0")
    sys.exit(0)
