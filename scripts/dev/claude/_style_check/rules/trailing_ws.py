# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-module-docstring
# pylint: disable=missing-class-docstring, missing-function-docstring

from typing import List

from .base import (
    Rule,
    Diagnostic,
    Fix,
    CheckContext,
    LAYER_RAW_TEXT,
    SEVERITY_WARNING,
    SCORE_SOFT,
)
from ..languages import C, PYTHON


class TrailingWs(Rule):

    id = 'trailing_ws'
    languages = frozenset({C, PYTHON})
    description = 'No trailing whitespace at end of line'
    layers = LAYER_RAW_TEXT

    severity = SEVERITY_WARNING

    default_score = SCORE_SOFT


    def check(self, ctx: CheckContext) -> List[Diagnostic]:

        out = []

        for i, line in enumerate(ctx.lines, start=1):

            stripped = line.rstrip(' \t')

            if len(stripped) == len(line):
                continue

            out.append(Diagnostic(
                file=str(ctx.file_path),
                line=i,
                col=len(stripped) + 1,
                end_line=i,
                end_col=len(line) + 1,
                rule=self.id,
                severity=self.severity,
                message=f'{len(line) - len(stripped)} '
                        'char(s) of trailing whitespace',
                snippet=line[:80] if line else '',
                fixes=[Fix(i, i, [stripped])],
            ))

        return out


RULE = TrailingWs()
