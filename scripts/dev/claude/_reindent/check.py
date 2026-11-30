# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-module-docstring
# pylint: disable=missing-function-docstring

# What a converted file still owes, for the parts no checker covers:
#
#   - in shell, CMake, assembly and linker scripts, the lines whose
#     indent is not a whole number of levels where a level line belongs
#     (style_check judges C and Python);
#   - in every language, the lines over 80 columns;
#   - in C, the headers whose blank-line verdict the conversion flipped:
#     a blank line goes after a header longer than its body's first
#     line, and the body moves one column further per level than its
#     header does.

import difflib
import re

from typing import List, Optional, Tuple

from . import clike
from . import script
from .langs import C, ASM, LD, SHELL, CMAKE

Finding = Tuple[int, str]

_HEADER = re.compile(r'\s*(\}\s*)?(if|for|while|switch|else|do)\b.*\{\s*$')
MAX_COLS = 80


def check_text(text: str, lang: str, width: int,
               old_text: Optional[str] = None) -> List[Finding]:

    out: List[Finding] = []

    if lang in (SHELL, CMAKE):
        out += _levels(script.Converter(text.split('\n'), width, width, lang))

    elif lang in (ASM, LD):
        out += _levels(clike.Converter(text.split('\n'), width, width, lang))

    for i, line in enumerate(text.split('\n'), start=1):
        if len(line) > MAX_COLS:
            out.append((i, f'{len(line)} columns'))

    if lang == C and old_text is not None:
        out += _flips(old_text, text)

    return sorted(out)


def _levels(conv) -> List[Finding]:
    conv.run()
    return [ (line, msg) for line, msg in conv.warnings ]


# The headers (`if (...) {`, `} else {`, loops, switch) whose verdict
# differs between the two versions: (has a blank line after it, its
# header is longer than its body's first line).
def _flips(old: str, new: str) -> List[Finding]:

    a = old.split('\n')
    b = new.split('\n')
    out = []

    for k, i in _same_lines(a, b):

        line = b[i]

        if not _HEADER.match(line):
            continue

        before = _verdict(a, k)
        after = _verdict(b, i)

        # Only what the conversion changed: right before, wrong after. A
        # header as long as its body's first line takes either layout.
        if before is None or after is None:
            continue

        if not _fits(*before) or _fits(*after):
            continue

        blank, cmp = after
        want = 'needs' if cmp > 0 else 'no longer needs'
        has = 'has' if blank else 'has no'
        out.append((i + 1, f'the header {want} a blank line after it and '
                           f'{has} one'))

    return out


# The pairs (line before, line after) holding the same code, past the
# indent: what a conversion moved, not what wrapping a line changed.
def _same_lines(a: List[str], b: List[str]):

    sm = difflib.SequenceMatcher(
        None, [ x.strip() for x in a ], [ y.strip() for y in b ], autojunk=False
    )

    for blk in sm.get_matching_blocks():
        for d in range(blk.size):
            yield blk.a + d, blk.b + d


# (a blank line follows the header, the header compared with its body's
# first line: 1 longer, 0 as long, -1 shorter), or None for a header with
# an empty body.
def _verdict(lines: List[str], i: int):

    blank = i + 1 < len(lines) and not lines[i + 1].strip()
    k = i + 1

    while k < len(lines) and not lines[k].strip():
        k += 1

    if k >= len(lines) or lines[k].strip().startswith('}'):
        return None

    head = len(lines[i].rstrip())
    body = len(lines[k].rstrip())
    return blank, (head > body) - (head < body)


# A blank line after a header longer than its body's first line, none
# after a shorter one.
def _fits(blank: bool, cmp: int) -> bool:
    return cmp == 0 or blank == (cmp > 0)
