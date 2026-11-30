# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-module-docstring
# pylint: disable=missing-class-docstring, missing-function-docstring

from typing import List

from .base import CheckContext, Diagnostic, LAYER_TOKENS
from .py_common import PyRule


class PyHangingBracket(PyRule):

    id = 'py_hanging_bracket'
    description = (
        'A bracket that ends its line (Style 2) indents its elements one '
        'level past the line it opens on, and closes on a line of its own, '
        'at that line\'s indentation'
    )
    layers = LAYER_TOKENS

    def check_py(self, ctx: CheckContext, py) -> List[Diagnostic]:

        out = []

        for b in py.brackets:

            if not b.hanging:
                continue

            want = b.open_line_indent + ctx.indent

            for ln, col, new_elem in b.line_starts:

                closing = (ln, col) == (b.close_line, b.close_col)

                if closing or not new_elem:
                    continue

                if col != want:
                    out.append(self.diag(
                        ctx, ln, col + 1,
                        f'element at column {col + 1}, expected {want + 1} '
                        f'(one level past the line the `{b.char}` opens on)'
                    ))

            if not b.close_alone:
                out.append(self.diag(
                    ctx, b.close_line, b.close_col + 1,
                    'the closing bracket of a hanging '
                    f'`{b.char}` goes on its own line'
                ))
            elif b.close_col != b.open_line_indent:
                out.append(self.diag(
                    ctx, b.close_line, b.close_col + 1,
                    f'closing bracket at column {b.close_col + 1}, expected '
                    f'{b.open_line_indent + 1} (the indentation '
                    f'of the line the `{b.char}` opens on)'
                ))

        return out


class PyAlignedBracket(PyRule):

    id = 'py_aligned_bracket'
    description = (
        'A bracket followed by its first element (Style 1) aligns every '
        'following element under the first, and closes after the last one, '
        'never on a line of its own'
    )
    layers = LAYER_TOKENS

    def check_py(self, ctx: CheckContext, py) -> List[Diagnostic]:

        out = []

        for b in py.brackets:

            if b.hanging:
                continue

            for ln, col, new_elem in b.line_starts:

                closing = (ln, col) == (b.close_line, b.close_col)

                if closing:
                    continue

                if new_elem and col != b.first_col:
                    out.append(self.diag(
                        ctx, ln, col + 1,
                        f'element at column {col + 1}, expected '
                        f'{b.first_col + 1} (under the first '
                        f'element after the `{b.char}`)'
                    ))

            if b.close_alone:
                out.append(self.diag(
                    ctx, b.close_line, b.close_col + 1,
                    f'the closing bracket of an aligned `{b.char}` goes '
                    'after its last element, not on a line of its own'
                ))

        return out


HANGING = PyHangingBracket()
ALIGNED = PyAlignedBracket()
