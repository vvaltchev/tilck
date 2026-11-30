# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-module-docstring
# pylint: disable=missing-class-docstring, missing-function-docstring

from typing import List

from .base import (
    Rule,
    Diagnostic,
    CheckContext,
    LAYER_RAW_TEXT,
)
from ..languages import C, PYTHON

MAX_COLS = 80


class Cols80(Rule):

    id = 'cols_80'
    languages = frozenset({C, PYTHON})
    description = (
        "Lines must not exceed 80 columns (strict, no exceptions per "
        "docs/contributing.md NOTE[1])"
    )
    layers = LAYER_RAW_TEXT

    def check(self, ctx: CheckContext) -> List[Diagnostic]:

        out = []

        for i, line in enumerate(ctx.lines, start=1):

            # Trailing whitespace doesn't count toward column width but is
            # caught by a separate rule (trailing_ws) in M2.
            stripped = line.rstrip()
            length = len(stripped)

            if length <= MAX_COLS:
                continue

            over = length - MAX_COLS

            if over <= 3:
                hint = (
                    f'over by {over} col(s) -- try: compact `, ` to `,`, '
                    'remove spaces around +/- in pointer math, '
                    'shorten a trailing comment, move { to own line, '
                    'reduce column padding in the block')
            else:
                hint = (
                    f'over by {over} cols -- consider wrapping the line '
                    'or extracting a local variable')

            out.append(Diagnostic(
                file=str(ctx.file_path),
                line=i,
                col=MAX_COLS + 1,
                end_line=i,
                end_col=length + 1,
                rule=self.id,
                severity=self.severity,
                message=f'line is {length} cols (max {MAX_COLS})',
                snippet=stripped[:MAX_COLS] + ' ...',
                suggestion=hint,
            ))

        return out


RULE = Cols80()
