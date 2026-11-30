# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-module-docstring
# pylint: disable=missing-class-docstring, missing-function-docstring

"""
Alignment and spacing in Python, as in the author's C: one form per
construct, columns aligned where lines are related. See
docs/plans/python-style.md, 3.3-3.4.
"""

import ast

from typing import List

from .base import (
    CheckContext,
    Diagnostic,
    LAYER_TOKENS,
    LAYER_STRUCTURAL,
    SEVERITY_WARNING,
    SCORE_MEDIUM_PREF,
    SCORE_SOFT,
)
from .py_common import PyRule


class PyBackslashAlign(PyRule):

    id = 'py_backslash_align'
    description = (
        'The backslashes of consecutive continued lines are aligned in one '
        'column, as in a multi-line C macro'
    )
    layers = LAYER_TOKENS
    severity = SEVERITY_WARNING
    default_score = SCORE_MEDIUM_PREF

    def check_py(self, ctx: CheckContext, py) -> List[Diagnostic]:

        out = []
        run = []

        for ln in py.backslash_lines + [None]:

            if run and (ln is None or ln != run[-1] + 1):
                cols = { len(ctx.lines[n - 1].rstrip()) - 1 for n in run }
                if len(run) > 1 and len(cols) > 1:
                    out.append(self.diag(
                        ctx, run[0], 1,
                        'the continuation backslashes of lines '
                        f'{run[0]}-{run[-1]} are not aligned in one column'
                    ))

                run = []

            if ln is not None:
                run.append(ln)

        return out


class PyAssertParens(PyRule):

    id = 'py_assert_parens'
    description = (
        'An assert without a message is written like a call: `assert(x)`'
    )
    layers = LAYER_STRUCTURAL
    severity = SEVERITY_WARNING
    default_score = SCORE_SOFT

    def check_py(self, ctx: CheckContext, py) -> List[Diagnostic]:

        out = []

        for node in ast.walk(py.tree):

            if not isinstance(node, ast.Assert) or node.msg is not None:
                continue

            text = ctx.lines[node.lineno - 1][node.col_offset:]

            if not text.startswith('assert('):
                out.append(self.diag(
                    ctx, node.lineno, node.col_offset + 1,
                    'write `assert(...)`, with the condition in parentheses'
                ))

        return out


BACKSLASH = PyBackslashAlign()
ASSERT = PyAssertParens()
