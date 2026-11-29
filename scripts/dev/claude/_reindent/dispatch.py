# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=bad-indentation, missing-module-docstring
# pylint: disable=missing-function-docstring

from . import clike
from . import markdown
from . import python
from . import script
from .langs import C, ASM, LD, PYTHON, SHELL, CMAKE, MARKDOWN


# The text converted from width `old` to `new`, and the warnings: the
# lines it could not place, as (line, message).
def convert_text(text: str, lang: str, old: int, new: int):

   if lang in (C, ASM, LD):
      return clike.convert(text, old, new, lang)

   if lang == PYTHON:
      return python.convert(text, old, new)

   if lang in (SHELL, CMAKE):
      return script.convert(text, old, new, lang)

   if lang == MARKDOWN:
      return markdown.convert(text, old, new)

   raise ValueError(f'no converter for {lang}')
