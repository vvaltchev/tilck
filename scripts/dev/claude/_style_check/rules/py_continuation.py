# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-module-docstring
# pylint: disable=missing-class-docstring, missing-function-docstring

# Statements spanning lines (docs/plans/python-style.md 3.3), as in the
# author's C: break inside brackets, never with a backslash; break after an
# operator, never before; a condition's next lines under its first operand;
# a `.` continuation indented past what it continues (a staircase); and a
# hanging list or dict ends with a comma, a hanging call does not.

import ast
import tokenize

from typing import List

from .base import (
    CheckContext,
    Diagnostic,
    LAYER_TOKENS,
    LAYER_STRUCTURAL,
    SEVERITY_WARNING,
    SCORE_STRONG_PREF,
    SCORE_MEDIUM_PREF,
    SCORE_SOFT,
)
from .py_common import PyRule, EditRule

_KEYWORDS = ('if', 'elif', 'while')


class PyNoBackslash(PyRule):

    id = 'py_no_backslash'
    description = (
        'No backslash continuations, as much as possible: break inside '
        'brackets instead, adding parentheses where there are none (the '
        'author: "I really dislike the backslashes")'
    )
    layers = LAYER_TOKENS
    severity = SEVERITY_WARNING
    default_score = SCORE_STRONG_PREF

    def check_py(self, ctx: CheckContext, py) -> List[Diagnostic]:

        return [
            self.diag(ctx, n, len(ctx.lines[n - 1].rstrip()),
                      'a backslash continuation: break inside brackets instead')
            for n in py.backslash_lines
        ]


# The operator tokens of the binary, boolean and comparison expressions:
# (token index, the operator's text).
def _operators(py):

    for node in ast.walk(py.tree):

        if isinstance(node, ast.BinOp):
            operands = [node.left]
        elif isinstance(node, ast.BoolOp):
            operands = node.values[:-1]
        elif isinstance(node, ast.Compare):
            operands = [node.left] + node.comparators[:-1]
        else:
            continue

        for operand in operands:

            end = (operand.end_lineno, operand.end_col_offset)
            i = py.token_ends.get(end, -1)
            j = py.next_code(i) if i >= 0 else -1

            # A parenthesized operand ends before its `)`.
            while j >= 0 and py.tokens[j].string == ')':
                j = py.next_code(j)

            if j >= 0:
                yield j


class PyBreakBeforeOperator(PyRule):

    id = 'py_break_before_operator'
    description = (
        'A line breaks after an operator (`and`, `or`, `+`, `==`, ...), never '
        'before it: C\'s rule, and a continuation line starting with an '
        'operator hides it at the line\'s start'
    )
    layers = LAYER_TOKENS
    severity = SEVERITY_WARNING
    default_score = SCORE_MEDIUM_PREF

    def check_py(self, ctx: CheckContext, py) -> List[Diagnostic]:

        out = []

        for op in _operators(py):

            t = py.tokens[op]
            prev = py.prev_code(op)

            if prev >= 0 and py.tokens[prev].end[0] < t.start[0]:
                out.append(self.diag(
                    ctx, t.start[0], t.start[1] + 1,
                    f"`{t.string}` starts the line: break "
                    "after it, at the end of the line before"
                ))

        return out


class PyMultilineCondition(PyRule):

    id = 'py_multiline_condition'
    description = (
        'A condition spanning lines is in parentheses, and its next lines '
        'start under its first operand, as in C. (The blank line after `):` '
        'is py_blank_after_header\'s; the break after the operator, '
        'py_break_before_operator\'s)'
    )
    layers = LAYER_STRUCTURAL
    severity = SEVERITY_WARNING
    default_score = SCORE_MEDIUM_PREF

    def check_py(self, ctx: CheckContext, py) -> List[Diagnostic]:

        out = []

        for node in ast.walk(py.tree):

            if not isinstance(node, (ast.If, ast.While)):
                continue

            test = node.test

            if test.end_lineno == test.lineno:
                continue

            first = py.token_starts.get((test.lineno, test.col_offset), -1)
            paren = py.prev_code(first) if first >= 0 else -1

            # Wrapped in parentheses: the token before the test is a `(`
            # right after the keyword. Otherwise it spans lines through a
            # call's brackets (their own rules) or a backslash.
            if paren < 0 or py.tokens[paren].string != '(':
                continue

            keyword = py.prev_code(paren)

            if keyword < 0 or py.tokens[keyword].string not in _KEYWORDS:
                continue

            col = py.tokens[paren].end[1]
            out += _misaligned_lines(ctx, py, paren, col, self)

        return out


def _misaligned_lines(ctx, py, paren: int, col: int, rule):

    out = []
    seen = set()

    for i in range(paren + 1, len(py.tokens)):

        t = py.tokens[i]

        # The first token back at the level of the `(` is its `)`.
        if py.enclosing.get(i) == py.enclosing.get(paren):
            break

        if py.enclosing.get(i) != paren:
            continue

        line = t.start[0]
        prev = py.prev_code(i)

        if line in seen or prev < 0 or py.tokens[prev].end[0] == line:
            continue

        seen.add(line)

        if t.start[1] != col:
            out.append(rule.diag(
                ctx, line, t.start[1] + 1,
                f"the condition's next line starts at column {t.start[1] + 1}, "
                f"under its first operand at {col + 1}"
            ))

    return out


class PyStaircase(PyRule):

    id = 'py_staircase'
    description = (
        'A line starting with `.` (a `.format(...)`, a method chain) is '
        'indented past the start of what it continues, by at most one level, '
        'and each further link of a chain one step more: a staircase'
    )
    layers = LAYER_STRUCTURAL
    severity = SEVERITY_WARNING
    default_score = SCORE_SOFT

    def check_py(self, ctx: CheckContext, py) -> List[Diagnostic]:

        out = []

        for node in ast.walk(py.tree):

            if not isinstance(node, ast.Attribute):
                continue

            dot = _line_starting_dot(py, node)

            if dot is None:
                continue

            ref = _staircase_reference(py, node.value)
            delta = py.tokens[dot].start[1] - ref

            if 1 <= delta <= ctx.indent:
                continue

            t = py.tokens[dot]
            out.append(self.diag(
                ctx, t.start[0], t.start[1] + 1,
                f"the `.{node.attr}` line is {delta} columns past the start of "
                f"what it continues: past it, by at most {ctx.indent}"
            ))

        return out


# The `.` token of an attribute access, when it starts its line.
def _line_starting_dot(py, node: ast.Attribute):

    end = (node.value.end_lineno, node.value.end_col_offset)
    i = py.token_ends.get(end, -1)
    j = py.next_code(i) if i >= 0 else -1

    while j >= 0 and py.tokens[j].string == ')':
        j = py.next_code(j)

    if j < 0 or py.tokens[j].string != '.':
        return None

    prev = py.prev_code(j)

    if prev < 0 or py.tokens[prev].end[0] == py.tokens[j].start[0]:
        return None

    return j


# The column a `.` continuation is measured from: the previous link of the
# chain when it starts a line too, else the start of the chain's root.
def _staircase_reference(py, value) -> int:

    node = value

    while isinstance(node, (ast.Attribute, ast.Call, ast.Subscript)):

        if isinstance(node, ast.Attribute):

            dot = _line_starting_dot(py, node)

            if dot is not None:
                return py.tokens[dot].start[1]

        node = node.func if isinstance(node, ast.Call) else node.value

    return node.col_offset


class PyTrailingComma(EditRule):

    id = 'py_trailing_comma'
    description = (
        'A hanging list or dict (its bracket closing on a line of its own) '
        'ends with a comma; a hanging call does not'
    )
    severity = SEVERITY_WARNING
    default_score = SCORE_MEDIUM_PREF

    def sites(self, ctx: CheckContext, py):

        kinds = _bracket_kinds(py)

        for b in py.brackets:

            if not (b.hanging and b.close_alone):
                continue

            kind = kinds.get((b.open_line, b.open_col))

            if kind is None:
                continue

            close = py.token_starts.get((b.close_line, b.close_col), -1)
            last = py.prev_code(close) if close >= 0 else -1

            if last < 0:
                continue

            t = py.tokens[last]
            has_comma = t.type == tokenize.OP and t.string == ','

            if kind == 'display' and not has_comma:
                yield (t.end[0], t.end[1] + 1,
                       'a hanging list or dict ends with a comma',
                       [(t.end[0], t.end[1], t.end[1], ',')])

            elif kind == 'call' and has_comma:
                yield (t.start[0], t.start[1] + 1,
                       'a hanging call does not end with a comma',
                       [(t.start[0], t.start[1], t.end[1], '')])


# (line, col) of each opening bracket -> 'display' (a list, dict or set)
# or 'call'; other brackets (tuples, definitions, subscripts) are left out.
def _bracket_kinds(py):

    out = {}

    for node in ast.walk(py.tree):

        if isinstance(node, (ast.List, ast.Dict, ast.Set)):
            out[(node.lineno, node.col_offset)] = 'display'

        elif isinstance(node, ast.Call):

            end = (node.func.end_lineno, node.func.end_col_offset)
            i = py.token_ends.get(end, -1)
            j = py.next_code(i) if i >= 0 else -1

            if j >= 0 and py.tokens[j].string == '(':
                out[py.tokens[j].start] = 'call'

    return out


NO_BACKSLASH = PyNoBackslash()
BREAK_BEFORE_OPERATOR = PyBreakBeforeOperator()
CONDITION = PyMultilineCondition()
STAIRCASE = PyStaircase()
TRAILING_COMMA = PyTrailingComma()
