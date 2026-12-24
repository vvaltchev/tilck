# SPDX-License-Identifier: BSD-2-Clause

import gdb # pylint: disable=import-error
from . import base_utils as bu

# The VFS_SPFL_* flags in vfs_base.h
SPEC_FLAGS = [
    (1 << 1, "MMAP"),
    (1 << 2, "NO_LF"),
    (1 << 3, "RAW_MEMORY"),
]

class printer_fs_handle_base:

    def __init__(self, val):
        self.val = val

    def to_string(self):
        return bu.fmt_type("struct fs_handle_base", self.val)

    def children(self):

        h = self.val
        spec_flags = h['spec_flags']
        names = [ name for flag, name in SPEC_FLAGS if spec_flags & flag ]
        spf_str = " ".join(names) if spec_flags else "(none)"

        return [
            ("pi        ", h['pi']['pid']),
            ("fs        ", h['fs']),
            ("fs_type   ", h['fs']['fs_type_name'].string()),
            ("fd_flags  ", h['fd_flags']),
            ("fl_flags  ", h['fl_flags']),
            ("spec_flags", spf_str),
            ("pos       ", h['h_fpos']),
        ]

bu.register_tilck_regex_pp(
    'fs_handle_base', '^fs_handle_base$', printer_fs_handle_base
)

