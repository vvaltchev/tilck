# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-module-docstring
# pylint: disable=missing-function-docstring

# The indentation width a file is written with, so that a file already
# at the new width (or at another one) is never converted.

import io
import tokenize

from collections import Counter
from typing import Optional

from .langs import PYTHON

_CANDIDATES = (2, 3, 4, 8)


# The width that divides the most steps between a Python file's blocks,
# the larger on a tie; None when nothing is indented, or for another
# language: in C most indented lines can be alignment, and indent_depth
# is what tells a C file's width.
def detect(text: str, lang: str) -> Optional[int]:

    if lang != PYTHON:
        return None

    steps = _python_steps(text)

    if not steps:
        return None

    score = Counter()

    for w in _CANDIDATES:

        # A width explains an indent it divides; a narrower width dividing
        # it too (2 for 4, 4 for 8) is a weaker explanation.
        score[w] = sum(1 for s in steps if s % w == 0)

    best = max(score.values())
    fits = [ w for w in _CANDIDATES if score[w] >= best * 0.9 ]

    # 2 divides every 4-indented line and 4 every 8-indented one: the
    # widest width that fits is the one the file uses.
    return max(fits)


def _python_steps(text: str):

    out = []
    stack = [0]

    try:
        for tok in tokenize.generate_tokens(io.StringIO(text).readline):

            if tok.type == tokenize.INDENT:
                out.append(tok.end[1] - stack[-1])
                stack.append(tok.end[1])

            elif tok.type == tokenize.DEDENT:
                stack.pop()

    except (tokenize.TokenError, IndentationError):
        return []

    return out
