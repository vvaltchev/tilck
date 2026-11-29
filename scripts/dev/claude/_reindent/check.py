# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=bad-indentation, missing-module-docstring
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

   if len(a) != len(b):
      return []

   out = []

   for i, line in enumerate(b):

      if not _HEADER.match(line):
         continue

      before = _verdict(a, i)
      after = _verdict(b, i)

      # Only what the conversion changed: right before, wrong after.
      if before is None or after is None:
         continue

      if before[0] != before[1] or after[0] == after[1]:
         continue

      blank, longer = after
      want = 'needs' if longer else 'no longer needs'
      has = 'has' if blank else 'has no'
      out.append((i + 1, f'the header {want} a blank line after it and '
                         f'{has} one'))

   return out


# (a blank line follows the header, the header is longer than its body's
# first line), or None for a header with an empty body.
def _verdict(lines: List[str], i: int):

   blank = i + 1 < len(lines) and not lines[i + 1].strip()
   k = i + 1

   while k < len(lines) and not lines[k].strip():
      k += 1

   if k >= len(lines) or lines[k].strip().startswith('}'):
      return None

   longer = len(lines[i].rstrip()) > len(lines[k].rstrip())
   return blank, longer
