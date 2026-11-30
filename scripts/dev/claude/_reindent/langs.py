# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-module-docstring
# pylint: disable=missing-function-docstring

import re

from pathlib import Path
from typing import Optional

C = 'c'
ASM = 'asm'
LD = 'ld'
PYTHON = 'python'
SHELL = 'shell'
CMAKE = 'cmake'
MARKDOWN = 'markdown'

_EXT = {
    '.c': C,
    '.h': C,
    '.cpp': C,
    '.hpp': C,
    '.S': ASM,
    '.ld': LD,
    '.py': PYTHON,
    '.sh': SHELL,
    '.cmake': CMAKE,
    '.md': MARKDOWN,
}


# The language of a file: by its name, else by its shebang.
def language_of(path: Path) -> Optional[str]:

    if path.name == 'CMakeLists.txt':
        return CMAKE

    if path.suffix == '.h' and _holds_assembly(path):
        return ASM

    if path.suffix in _EXT:
        return _EXT[path.suffix]

    try:
        with open(path, 'rb') as f:
            first = f.readline().decode('utf-8', 'replace')
    except OSError:
        return None

    if not first.startswith('#!'):
        return None

    if 'python' in first:
        return PYTHON

    if 'bash' in first or first.rstrip().endswith(('/sh', ' sh', 'ash')):
        return SHELL

    return None


# A header holding assembly macros (GAS `.macro`, the half that .S files
# see under ASM_FILE): its indent follows the assembly rules.
def _holds_assembly(path: Path) -> bool:

    try:
        text = path.read_text('utf-8', errors='replace')
    except OSError:
        return False

    return bool(re.search(r'^\s*\.(macro|endm)\b', text, re.M))
