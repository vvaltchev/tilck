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
)


class IndentSpaces(Rule):

    id = 'indent_spaces'
    description = ('Space-only indentation (width from --indent, default '
                   '3); never tabs in leading whitespace')
    layers = LAYER_RAW_TEXT

    def check(self, ctx: CheckContext) -> List[Diagnostic]:

        out = []
        spaces = ' ' * ctx.indent

        for i, line in enumerate(ctx.lines, start=1):

            stripped = line.lstrip(' \t')
            leading = line[:len(line) - len(stripped)]

            if '\t' not in leading:
                continue

            fixed_leading = leading.replace('\t', spaces)
            fixed_line = fixed_leading + stripped

            out.append(Diagnostic(
                file=str(ctx.file_path),
                line=i,
                col=1,
                end_line=i,
                end_col=len(leading) + 1,
                rule=self.id,
                severity=self.severity,
                message=('leading whitespace contains '
                         f'tab(s); use {ctx.indent} spaces'),
                snippet=line.expandtabs(8),
                fixes=[Fix(i, i, [fixed_line],
                           f'convert leading tabs to {ctx.indent} spaces')],
            ))

        return out


RULE = IndentSpaces()
