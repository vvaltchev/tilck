# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=bad-indentation, missing-module-docstring
# pylint: disable=missing-function-docstring

# The code samples of a Markdown document: each fenced block that names
# its language is converted as a file of that language would be. A block
# that names none (a directory tree, a transcript) is left as it is and
# reported when it is indented at all, to be judged by hand.

import re

from typing import List, Tuple

from .langs import C, ASM, PYTHON, SHELL, CMAKE

_FENCE = re.compile(r'^(\s*)(```+|~~~+)\s*([\w+-]*)')

_LANGS = {
   'c': C,
   'h': C,
   'cpp': C,
   'c++': C,
   'python': PYTHON,
   'py': PYTHON,
   'sh': SHELL,
   'bash': SHELL,
   'shell': SHELL,
   'cmake': CMAKE,
   'asm': ASM,
   'gas': ASM,
}


# (the converted text, warnings), the warnings naming the line of the
# document.
def convert(text: str, old: int, new: int):

   from .dispatch import convert_text  # pylint: disable=import-outside-toplevel

   lines = text.split('\n')
   out: List[str] = []
   warnings: List[Tuple[int, str]] = []
   i = 0

   while i < len(lines):

      m = _FENCE.match(lines[i])

      if not m:
         out.append(lines[i])
         i += 1
         continue

      end = _closing(lines, i, m.group(2))
      body = lines[i + 1:end]
      lang = _LANGS.get(m.group(3).lower())
      out.append(lines[i])

      # A block inside a list item carries the item's indent: the code
      # starts past it.
      pad = m.group(1)
      inner = [ ln[len(pad):] if ln.startswith(pad) else ln for ln in body ]

      if lang is not None and body:
         sample, warns = convert_text('\n'.join(inner), lang, old, new)
         out += [ (pad + ln if ln else ln) for ln in sample.split('\n') ]
         warnings += [ (i + 1 + line, msg) for line, msg in warns ]

      else:
         out += body

         if any(ln.startswith(' ') and ln.strip() for ln in body):
            tag = m.group(3) or 'no language'
            warnings.append((i + 1, f'indented block ({tag}): check by hand'))

      if end < len(lines):
         out.append(lines[end])

      i = end + 1

   return '\n'.join(out), warnings


# The document cut at its fences: (language or None, the lines without
# the list indent of a fenced block), prose and fences coming as None.
def segments(text: str):

   lines = text.split('\n')
   i = 0

   while i < len(lines):

      m = _FENCE.match(lines[i])

      if not m:
         yield None, [lines[i]]
         i += 1
         continue

      end = _closing(lines, i, m.group(2))
      pad = m.group(1)
      body = [ ln[len(pad):] if ln.startswith(pad) else ln
               for ln in lines[i + 1:end] ]

      yield None, [lines[i]]
      yield _LANGS.get(m.group(3).lower()), body

      if end < len(lines):
         yield None, [lines[end]]

      i = end + 1


def _closing(lines: List[str], start: int, fence: str) -> int:

   for k in range(start + 1, len(lines)):
      if lines[k].lstrip().startswith(fence):
         return k

   return len(lines)
