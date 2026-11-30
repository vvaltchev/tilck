# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-module-docstring
# pylint: disable=missing-class-docstring, missing-function-docstring

"""
Spaces inside a statement (docs/plans/python-style.md 3.4). Where Python
follows PEP 8 (the author's decision): `key=value` in calls,
`param=default` in definitions but `param: T = default` once annotated,
`name: T` for every annotation, `k: v` in dicts. Where it follows the
author's C: comprehensions padded inside their brackets, plain literals,
calls and subscripts not; binary operators spaced, an inner level going
compact only to keep a line within 80 columns.

Each rule works on the tokens around the `=` or `:`, so a value in
brackets (`help=('...')`) or an annotation in several parts
(`Dict[str, int]`) is measured from the token that really ends it. A
side broken across lines is not a spacing matter and is left alone.
Every finding carries its fix, so `check --diff` rewrites the line.
"""

import ast
import tokenize

from typing import Optional

from .base import CheckContext, SEVERITY_WARNING, SCORE_MEDIUM_PREF
from .py_common import EditRule, bodies

_FUNCTIONS = (ast.FunctionDef, ast.AsyncFunctionDef, ast.Lambda)


def _respace(py, left: int, mid: int, before: int, after: int):
    """The edit giving tokens[mid] (an operator) `before` spaces after
    tokens[left] and `after` spaces before the next code token, as
    (line, start col, end col, text); None when the spacing is already
    that, or when a side is broken across lines."""

    right = py.next_code(mid)

    if left < 0 or right < 0:
        return None

    lt, mt, rt = py.tokens[left], py.tokens[mid], py.tokens[right]

    if not lt.end[0] == mt.start[0] == mt.end[0] == rt.start[0]:
        return None

    want = ' ' * before + mt.string + ' ' * after

    if py.lines[mt.start[0] - 1][lt.end[1]:rt.start[1]] == want:
        return None

    return (mt.start[0], lt.end[1], rt.start[1], want)


def _operator_after(py, i: int, op: str) -> int:

    j = py.next_code(i) if i >= 0 else -1

    if j < 0 or py.tokens[j].string != op:
        return -1

    return j


class PyCallKwSpacing(EditRule):

    id = 'py_call_kw_spacing'
    description = (
        'A keyword argument is written `key=value`, with no space around '
        'the `=` (PEP 8)'
    )

    def sites(self, ctx: CheckContext, py):

        for node in ast.walk(py.tree):

            if not isinstance(node, (ast.Call, ast.ClassDef)):
                continue

            for k in node.keywords:

                if k.arg is None:
                    continue # **kwargs

                name = py.token_starts.get((k.lineno, k.col_offset), -1)
                eq = _operator_after(py, name, '=')
                edit = _respace(py, name, eq, 0, 0) if eq >= 0 else None

                if edit:
                    yield (k.lineno, k.col_offset + 1,
                           'write `{}=...`, with no space around `=`'
                           .format(k.arg), [edit])


class PyDefDefaultSpacing(EditRule):

    id = 'py_def_default_spacing'
    description = (
        'A parameter default is written `param=default`, and `param: T = '
        'default` when the parameter is annotated (PEP 8)'
    )

    def sites(self, ctx: CheckContext, py):

        for node in ast.walk(py.tree):

            if not isinstance(node, _FUNCTIONS):
                continue

            args = node.args
            pos = args.posonlyargs + args.args
            defaults = list(zip(pos[len(pos) - len(args.defaults):],
                                args.defaults))
            defaults += [(a, d) for a, d in zip(args.kwonlyargs,
                                                args.kw_defaults) if d]

            for a, _ in defaults:

                if a.annotation is not None:
                    end = (a.annotation.end_lineno, a.annotation.end_col_offset)
                    left = py.token_ends.get(end, -1)
                    want, form = 1, '`{}: T = ...`'
                else:
                    left = py.token_starts.get((a.lineno, a.col_offset), -1)
                    want, form = 0, '`{}=...`'

                eq = _operator_after(py, left, '=')
                edit = _respace(py, left, eq, want, want) if eq >= 0 else None

                if edit:
                    yield (a.lineno, a.col_offset + 1,
                           'write the default as ' + form.format(a.arg), [edit])


class PyAnnotationSpacing(EditRule):

    id = 'py_annotation_spacing'
    description = (
        'An annotation is written `name: T`: the colon right after the '
        'name, one space after it. A column of annotated assignments may '
        'pad after the colon to keep their types aligned'
    )

    def sites(self, ctx: CheckContext, py):

        for node in ast.walk(py.tree):

            if not isinstance(node, ast.arg) or node.annotation is None:
                continue

            name = py.token_starts.get((node.lineno, node.col_offset), -1)
            colon = _operator_after(py, name, ':')
            edit = _respace(py, name, colon, 0, 1) if colon >= 0 else None

            if edit:
                yield (node.lineno, node.col_offset + 1,
                       'write `{}: T`'.format(node.arg), [edit])

        for group in _annassign_groups(py):
            yield from _group_sites(py, group)


def _annassign_colon(py, node: ast.AnnAssign) -> Optional[int]:

    end = (node.target.end_lineno, node.target.end_col_offset)
    colon = _operator_after(py, py.token_ends.get(end, -1), ':')
    return colon if colon >= 0 else None


def _annassign_groups(py):
    """Runs of annotated assignments on consecutive lines of one body: a
    run whose annotations start in one column is aligned on purpose, and
    is respaced as a whole."""

    for node in ast.walk(py.tree):
        for body in bodies(node):

            run = []

            for stmt in body:

                ann = isinstance(stmt, ast.AnnAssign)
                one_line = ann and stmt.lineno == stmt.end_lineno

                if run and not (one_line and stmt.lineno == run[-1].lineno + 1):
                    yield run
                    run = []

                if one_line:
                    run.append(stmt)
                elif ann:
                    yield [stmt]

            if run:
                yield run


def _group_sites(py, group):

    colons = [ _annassign_colon(py, s) for s in group ]

    if None in colons:
        return

    cols = { s.annotation.col_offset for s in group }

    if len(group) > 1 and len(cols) == 1:

        # Aligned: the colons go after the names, the types stay in one
        # column, as close to the longest name as `name: T` allows.
        attached = all(py.tokens[c].start == py.tokens[c - 1].end
                       for c in colons)

        if attached:
            return

        col = max(s.target.end_col_offset for s in group) + 2

        for s in group:

            start = s.target.end_col_offset
            pad = ':' + ' ' * (col - start - 1)
            edit = (s.lineno, start, s.annotation.col_offset, pad)

            yield (s.lineno, start + 1, _annassign_message(s), [edit])

        return

    for s, colon in zip(group, colons):

        left = py.token_ends[(s.target.end_lineno, s.target.end_col_offset)]
        edit = _respace(py, left, colon, 0, 1)

        if edit:
            yield (s.lineno, s.target.end_col_offset + 1,
                   _annassign_message(s), [edit])


def _annassign_message(node: ast.AnnAssign) -> str:
    return 'write `{}: T`'.format(ast.unparse(node.target))

# The edit giving the gap between tokens[left] and tokens[right] `want`
# spaces, as (line, start col, end col, text); None when it is already
# that, or when the two are on different lines.
def _gap(py, left: int, right: int, want: int):

    if left < 0 or right < 0:
        return None

    lt, rt = py.tokens[left], py.tokens[right]

    if lt.end[0] != rt.start[0]:
        return None

    if rt.start[1] - lt.end[1] == want:
        return None

    return (lt.end[0], lt.end[1], rt.start[1], ' ' * want)


_COMPREHENSIONS = (ast.ListComp, ast.SetComp, ast.DictComp)
_DISPLAYS = (ast.List, ast.Set, ast.Dict)


class PyBracketPadding(EditRule):

    id = 'py_bracket_padding'
    description = (
        'A comprehension on one line is padded inside its brackets (`[ x for '
        'x in y ]`); a plain literal, a call and a subscript are not (`[a, '
        'b]`, `f(a)`, `x[0]`). A literal of literals may be padded (`[ [a, '
        '1] ]`). Brackets spanning lines are the bracket layout rules\''
    )

    def sites(self, ctx: CheckContext, py):

        for node in ast.walk(py.tree):

            if not isinstance(node, ast.expr) or node.lineno != node.end_lineno:
                continue

            if isinstance(node, _COMPREHENSIONS):
                want, what = 1, 'a comprehension is padded: `[ x for x in y ]`'
                opening = py.token_starts.get(
                    (node.lineno, node.col_offset), -1
                )
                closing = py.token_ends.get(
                    (node.end_lineno, node.end_col_offset), -1
                )

            elif isinstance(node, _DISPLAYS) and _elements(node):

                if all(isinstance(e, _DISPLAYS + (ast.Tuple,))
                       for e in _elements(node)):

                    continue # a literal of literals: either way

                want, what = 0, 'a plain literal is not padded: `[a, b]`'
                opening = py.token_starts.get(
                    (node.lineno, node.col_offset), -1
                )
                closing = py.token_ends.get(
                    (node.end_lineno, node.end_col_offset), -1
                )

            elif isinstance(node, (ast.Call, ast.Subscript)):

                inner = node.func if isinstance(node, ast.Call) else node.value
                end = (inner.end_lineno, inner.end_col_offset)
                opening = py.next_code(py.token_ends.get(end, -1))
                closing = py.token_ends.get(
                    (node.end_lineno, node.end_col_offset), -1
                )
                want, what = 0, 'a call or a subscript is not padded: `f(a)`'

                if (opening < 0 or closing < 0 or
                    py.tokens[opening].string not in '([' or
                    py.next_code(opening) == closing):

                    continue # f() or x[], or a parenthesized callee

            else:
                continue

            if opening < 0 or closing < 0:
                continue

            edits = [e for e in (_gap(py, opening, py.next_code(opening), want),
                                 _gap(py, py.prev_code(closing), closing, want))
                     if e]

            if edits:
                yield (node.lineno, node.col_offset + 1, what, edits)


def _elements(node):
    return node.keys if isinstance(node, ast.Dict) else node.elts

_COMPARISONS = (ast.Eq, ast.NotEq, ast.Lt, ast.Gt, ast.LtE, ast.GtE)
_MAX_COLS = 80


class PyOperatorSpacing(EditRule):

    id = 'py_operator_spacing'
    description = (
        'Binary operators are spaced (`a + b`), and so are the commas '
        'between arguments. An inner bracket level may drop its spaces '
        '(`f(a,b+1)`) only to keep a line that would go over 80 columns from '
        'breaking, and then uniformly, operators and commas alike; the outer '
        'level keeps them (C\'s compact-form-for-line-fit). "If unsure, break '
        'the line"'
    )
    severity = SEVERITY_WARNING
    default_score = SCORE_MEDIUM_PREF

    def sites(self, ctx: CheckContext, py):

        levels = {}

        for op in _binary_operators(py):
            levels.setdefault(py.enclosing[op], []).append(('op', op))

        for i, t in enumerate(py.tokens):
            if t.type == tokenize.OP and t.string == ',':
                levels.setdefault(py.enclosing[i], []).append((',', i))

        for level, elems in levels.items():
            yield from _level_sites(ctx, py, level, elems)


# The token indexes of the binary and comparison operators written as
# operator tokens (`+`, `==`, ...; not `and`, `in`, `is`).
def _binary_operators(py):

    for node in ast.walk(py.tree):

        if isinstance(node, ast.BinOp):
            operands = [node.left]
        elif isinstance(node, ast.Compare):
            operands = [o for o, op in zip([node.left] + node.comparators,
                                           node.ops)
                        if isinstance(op, _COMPARISONS)]
        else:
            continue

        for operand in operands:

            end = (operand.end_lineno, operand.end_col_offset)
            i = py.token_ends.get(end, -1)
            j = py.next_code(i) if i >= 0 else -1

            # A parenthesized operand ends before its `)`.
            while j >= 0 and py.tokens[j].string == ')':
                j = py.next_code(j)

            if j >= 0 and py.tokens[j].type == tokenize.OP:
                yield j


# The form of the spacing around tokens[i]: an operator is 'spaced',
# 'tight' or 'mixed'; a comma 'spaced' or 'tight' after it. None when a
# side is broken across lines, or a comma closes its bracket.
def _form(py, kind: str, i: int):

    prev, nxt = py.prev_code(i), py.next_code(i)

    if prev < 0 or nxt < 0:
        return None

    t, pt, nt = py.tokens[i], py.tokens[prev], py.tokens[nxt]

    if kind == ',':

        if nt.start[0] != t.end[0] or nt.string in ')]}':
            return None

        return 'spaced' if nt.start[1] > t.end[1] else 'tight'

    if not pt.end[0] == t.start[0] == nt.start[0]:
        return None

    before = t.start[1] > pt.end[1]
    after = nt.start[1] > t.end[1]

    if before and after:
        return 'spaced'

    return 'mixed' if before or after else 'tight'


def _spaced_edit(py, kind: str, i: int):

    if kind == ',':
        return _gap(py, i, py.next_code(i), 1)

    return _respace(py, py.prev_code(i), i, 1, 1)


def _level_sites(ctx, py, level: int, elems):

    forms = [ (k, i, _form(py, k, i)) for k, i in elems ]
    forms = [ f for f in forms if f[2] is not None ]
    tight = [ f for f in forms if f[2] == 'tight' ]
    spaced = [ f for f in forms if f[2] == 'spaced' ]

    for k, i, form in forms:
        if form == 'mixed':
            t = py.tokens[i]
            yield (t.start[0], t.start[1] + 1,
                   '`{}` is spaced on one side only'.format(t.string),
                   [_spaced_edit(py, k, i)])

    if not tight:
        return

    if level < 0 or spaced:

        why = ('operators and commas are spaced' if level < 0 else
               'one form per bracket level: this one mixes compact and spaced')

        for k, i, _ in tight:
            t = py.tokens[i]
            yield (t.start[0], t.start[1] + 1,
                   '`{}`: {}'.format(t.string, why), [_spaced_edit(py, k, i)])

        return

    # A compact level: only where spacing it would push a line over 80.
    by_line = {}

    for k, i, _ in tight:
        by_line.setdefault(py.tokens[i].start[0], []).append((k, i))

    for line, items in sorted(by_line.items()):

        grown = len(ctx.lines[line - 1].rstrip()) + sum(
            1 if k == ',' else 2 for k, _ in items
        )

        if grown > _MAX_COLS:
            continue

        for k, i in items:
            t = py.tokens[i]
            yield (t.start[0], t.start[1] + 1,
                   '`{}` compact, but spaced the line is {} columns: '
                   'the compact form is only to fit 80'.format(t.string, grown),
                   [_spaced_edit(py, k, i)])


class PyDictColonSpacing(EditRule):

    id = 'py_dict_colon_spacing'
    description = (
        'A dict entry is written `k: v`, as an annotation is. A column of '
        'entries, one per line, may pad after the colons to keep their values '
        'aligned, and so may dicts on adjacent lines whose colons share a '
        'column (`{ k: [] for ...}` over `{ k:  0 for ...}`)'
    )

    def sites(self, ctx: CheckContext, py):

        # line -> the columns of the dict colons on it, for the alignment of
        # adjacent lines
        columns = {}

        for node in ast.walk(py.tree):
            for key in _dict_keys(node):

                colon = _dict_colon(py, key)

                if colon:
                    t = py.tokens[colon]
                    columns.setdefault(t.start[0], set()).add(t.start[1])

        for node in ast.walk(py.tree):

            if isinstance(node, ast.Dict):
                entries = [ (k, v) for k, v in zip(node.keys, node.values)
                            if k ]
            elif isinstance(node, ast.DictComp):
                entries = [(node.key, node.value)]
            else:
                continue

            colons = [ _dict_colon(py, k) for k, _ in entries ]
            entries = [ (k, v, c) for (k, v), c in zip(entries, colons) if c ]

            if not entries:
                continue

            keys = { k.lineno for k, _, _ in entries }
            one_per_line = len(keys) == len(entries)
            cols = { v.col_offset for k, v, _ in entries
                     if v.lineno == k.lineno }

            if len(entries) > 1 and one_per_line and len(cols) == 1:
                yield from _aligned_dict_sites(py, entries)
                continue

            for k, _, colon in entries:

                line, col = py.tokens[colon].start
                above = columns.get(line - 1, set())
                below = columns.get(line + 1, set())
                value = py.tokens[py.next_code(colon)]
                gap = value.start[1] - py.tokens[colon].end[1]
                after = gap if gap > 1 and (col in above or col in below) else 1
                edit = _respace(py, py.prev_code(colon), colon, 0, after)

                if edit:
                    yield (k.lineno, k.col_offset + 1, 'write `k: v`', [edit])


def _dict_keys(node):

    if isinstance(node, ast.Dict):
        return [k for k in node.keys if k]

    if isinstance(node, ast.DictComp):
        return [node.key]

    return []


def _dict_colon(py, key) -> Optional[int]:

    i = py.token_ends.get((key.end_lineno, key.end_col_offset), -1)
    j = py.next_code(i) if i >= 0 else -1

    while j >= 0 and py.tokens[j].string == ')':
        j = py.next_code(j)

    return j if j >= 0 and py.tokens[j].string == ':' else None


def _aligned_dict_sites(py, entries):

    attached = all(py.tokens[c].start == py.tokens[py.prev_code(c)].end
                   for _, _, c in entries)

    if attached:
        return

    # The colons go after the keys, the values stay in one column, as close
    # to the longest key as `k: v` allows.
    ends = [ py.tokens[py.prev_code(c)].end[1] for _, _, c in entries ]
    col = max(ends) + 2

    for (k, v, _), end in zip(entries, ends):
        edit = (k.lineno, end, v.col_offset, ':' + ' ' * (col - end - 1))
        yield (k.lineno, k.col_offset + 1, 'write `k: v`', [edit])


CALL_KW = PyCallKwSpacing()
DEF_DEFAULT = PyDefDefaultSpacing()
ANNOTATION = PyAnnotationSpacing()
BRACKET_PADDING = PyBracketPadding()
OPERATORS = PyOperatorSpacing()
DICT_COLON = PyDictColonSpacing()
