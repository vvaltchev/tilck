# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-function-docstring
"""
The base of the Python rules: they read the PyContext (pyctx.py), and a
file Python itself cannot parse gets a `parse` diagnostic instead.

The style they check is the one inferred from the author's own Python, in
docs/plans/python-style.md.
"""

import ast

from typing import Dict, List, Optional, Tuple

from .base import Rule, Diagnostic, CheckContext, Fix, LAYER_TOKENS
from ..languages import PYTHON


class PyRule(Rule):

    languages = frozenset({PYTHON})

    def check(self, ctx: CheckContext) -> List[Diagnostic]:

        if ctx.py is None or ctx.py.error:
            return []

        return self.check_py(ctx, ctx.py)

    def check_py(self, ctx: CheckContext, py) -> List[Diagnostic]:
        raise NotImplementedError(self.id)

    def diag(self,
             ctx: CheckContext,
             line: int,
             col: int,
             message: str,
             suggestion: Optional[str] = None,
             end_line: Optional[int] = None) -> Diagnostic:

        text = ctx.lines[line - 1] if 0 < line <= len(ctx.lines) else ''

        return Diagnostic(
            file=str(ctx.file_path),
            line=line,
            col=col,
            end_line=end_line or line,
            end_col=len(text) + 1,
            rule=self.id,
            severity=self.severity,
            message=message,
            snippet=text.rstrip(),
            suggestion=suggestion
        )


def bodies(node):
    """The statement lists of a node: its body, else and finally blocks,
    and the bodies of its except handlers."""

    for field in ('body', 'orelse', 'finalbody'):

        body = getattr(node, field, None)

        if isinstance(body, list) and body and isinstance(body[0], ast.stmt):
            yield body

    for h in getattr(node, 'handlers', []) or []:
        yield h.body


Edit = Tuple[int, int, str] # (start col, end col, text) on one line


class EditRule(PyRule):
    """A rule whose findings each carry a fix made of edits to one line.
    `sites()` yields (line, col, message, edits), each edit (line, start
    col, end col, text); the edits of one line are gathered, so that one
    fix rewrites every site of the rule on that line."""

    layers = LAYER_TOKENS

    def check_py(self, ctx: CheckContext, py) -> List[Diagnostic]:

        sites = []
        edits: Dict[int, List[Edit]] = {}

        for line, col, message, line_edits in self.sites(ctx, py):

            sites.append((line, col, message))

            for e in line_edits:
                edits.setdefault(e[0], []).append(e[1:])

        out = []

        for line, col, message in sorted(sites):
            d = self.diag(ctx, line, col, message)
            d.fixes = [line_fix(ctx, line, edits[line], self.id)]
            out.append(d)

        return out

    def sites(self, ctx: CheckContext, py):
        raise NotImplementedError(self.id)


def _fix(ctx: CheckContext, line: int, edits: List[Edit], why: str) -> Fix:

    text = ctx.lines[line - 1]

    for start, end, new in sorted(edits, reverse=True):
        text = text[:start] + new + text[end:]

    return Fix(line, line, [text], why)


def line_fix(ctx: CheckContext, line: int, edits: List[Edit], why: str) -> Fix:

    text = ctx.lines[line - 1]

    for start, end, new in sorted(edits, reverse=True):
        text = text[:start] + new + text[end:]

    return Fix(line, line, [text], why)
