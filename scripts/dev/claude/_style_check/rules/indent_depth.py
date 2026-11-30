# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-module-docstring
# pylint: disable=missing-class-docstring, missing-function-docstring

# Every line that starts a statement, a declaration, a member, a `case`
# or a brace sits at its nesting depth: one level (--indent) past the
# line its block's owner starts on, where that line belongs. A misplaced
# line is reported once, not with every line under it.
#
# Only lines whose first token starts the node are checked: a
# continuation (aligned or hanging) is the call and condition rules'.
# Code the preprocessor dropped, macro bodies and directives are not in
# the syntax tree; the converter's own checks cover them. Where `case`
# labels sit relative to their `switch` is switch_case_indent's call.

import re

from dataclasses import dataclass
from pathlib import Path
from typing import List, Optional

from clang.cindex import CursorKind as K

from .base import (
    Rule,
    Diagnostic,
    CheckContext,
    LAYER_STRUCTURAL,
)
from ..libclang import kind_of

_FUNCTIONS = frozenset({
    K.FUNCTION_DECL,
    K.FUNCTION_TEMPLATE,
    K.CXX_METHOD,
    K.CONSTRUCTOR,
    K.DESTRUCTOR,
    K.CONVERSION_FUNCTION,
})

_RECORDS = frozenset({
    K.STRUCT_DECL,
    K.UNION_DECL,
    K.CLASS_DECL,
    K.CLASS_TEMPLATE,
    K.ENUM_DECL,
})

# Their contents are at their own level or a level in: `extern "C" {`.
_TRANSPARENT = frozenset({
    K.LINKAGE_SPEC,
    K.NAMESPACE,
    K.UNEXPOSED_DECL,
})

# Statements whose body is their last child.
_BODY_LAST = frozenset({
    K.FOR_STMT,
    K.WHILE_STMT,
    K.CXX_FOR_RANGE_STMT,
})

_CASES = frozenset({K.CASE_STMT, K.DEFAULT_STMT})

_PP_OPEN = re.compile(r'\s*#\s*if')
_RAW_OPEN = re.compile(r'(?:u8|[uUL])?R"([^ ()\\\t]{0,16})\(')
_PP_CLOSE = re.compile(r'\s*#\s*endif\b')


# The line a block's owner starts on, and the column that line belongs
# at. Line 0 is the file.
@dataclass(frozen=True)
class _Owner:
    col: int
    line: int

_FILE = _Owner(0, 0)


class IndentDepth(Rule):

    id = 'indent_depth'
    description = (
        'Each line starting a statement, declaration, member, case label or '
        'brace is indented one level (--indent) past the line its block\'s '
        'owner starts on: the nesting depth times the width'
    )
    layers = LAYER_STRUCTURAL
    needs_tu = True

    def check(self, ctx: CheckContext) -> List[Diagnostic]:

        if ctx.tu is None:
            return []

        walker = _Walker(ctx, self)

        for child in ctx.tu.cursor.get_children():

            k = kind_of(child)

            # The preprocessing record (macro expansions, inclusions) is
            # listed at the top level, wherever in the file it is.
            if k is None or k.is_preprocessing():
                walker.note_macro(child)
                continue

            walker.decl(child, (0,), _FILE, None)

        return walker.out


class _Walker:

    def __init__(self, ctx: CheckContext, rule: IndentDepth):

        self.ctx = ctx
        self.rule = rule
        self.w = ctx.indent
        self.main = str(Path(str(ctx.file_path)).resolve())
        self.files = {}
        self.expected = {}
        self.pp_depth = _pp_depths(ctx.lines)
        self.macro_lines = set()
        self.out = []

    # --- positions ---------------------------------------------------------

    # The last line of each macro call that starts its line.
    def note_macro(self, cursor):

        if kind_of(cursor) != K.MACRO_INSTANTIATION:
            return

        if not self.in_main_file(cursor):
            return

        line, col0 = self.pos(cursor)

        if self.starts_line(line, col0):
            self.macro_lines.add(cursor.extent.end.line)

    # A line after a macro call that started a statement and expanded to
    # nothing here, as `DEBUG_ONLY_UNSAFE(int x =)` without debug checks:
    # the statement starts at the macro, and the line continues it.
    def continues_macro(self, line: int) -> bool:

        prev = line - 1

        while prev >= 1 and _not_code(self.ctx.lines[prev - 1]):
            prev -= 1

        if prev < 1 or prev not in self.macro_lines or prev in self.expected:
            return False

        return not self.ctx.lines[prev - 1].rstrip().endswith((';', '{', '}'))

    def in_main_file(self, cursor) -> bool:

        f = cursor.location.file

        if f is None:
            return False

        name = str(f)

        if name not in self.files:
            self.files[name] = str(Path(name).resolve()) == self.main

        return self.files[name]

    # The indent of a line, None for a blank one or one indented by tabs
    # (indent_spaces' finding).
    def indent(self, line: int) -> Optional[int]:

        if not 1 <= line <= len(self.ctx.lines):
            return None

        text = self.ctx.lines[line - 1]
        stripped = text.lstrip(' ')

        if not stripped.strip() or stripped.startswith('\t'):
            return None

        return len(text) - len(stripped)

    def char_at(self, line: int, col0: int) -> str:

        if not 1 <= line <= len(self.ctx.lines):
            return ''

        text = self.ctx.lines[line - 1]
        return text[col0] if 0 <= col0 < len(text) else ''

    def starts_line(self, line: int, col0: int) -> bool:
        return self.indent(line) == col0

    def pos(self, cursor):
        s = cursor.extent.start
        return (s.line, s.column - 1)

    # The owner a node's line makes for what is under it: the column the
    # line was judged to belong at, so that what is under a misplaced line
    # is not reported with it, else (a line starting with a continuation)
    # the line's own.
    def owner_at(self, line: int) -> _Owner:

        if line in self.expected:
            return _Owner(self.expected[line], line)

        ind = self.indent(line)
        return _Owner(ind if ind is not None else 0, line)

    def owner_of(self, cursor) -> _Owner:
        return self.owner_at(cursor.extent.start.line)

    def level(self, owner: _Owner, n: int) -> int:
        return owner.col + n * self.w

    # Each line is judged once, by the first node starting it, against
    # the columns `cols` (the first is the one to suggest). A line inside
    # a conditional block opened under its owner may be indented a level
    # more per block ("nested #ifdef blocks are indented when small").
    def expect(self, line: int, col0: int, cols, owner: _Owner, what: str):

        if line in self.expected or not self.starts_line(line, col0):
            return

        if self.continues_macro(line):
            return

        nested = self.pp_depth[line] - self.pp_depth[owner.line]
        extra = range(max(nested, 0) + 1)

        if any(col0 == c + k * self.w for c in cols for k in extra):
            self.expected[line] = col0
            return

        # A statement opening a raw string that spans lines may start at
        # column 0, with the text pasted into the string.
        if col0 == 0 and _opens_raw_string(self.ctx.lines[line - 1]):
            self.expected[line] = col0
            return

        self.expected[line] = cols[0]

        self.out.append(Diagnostic(
            file=str(self.ctx.file_path),
            line=line,
            col=col0 + 1,
            end_line=line,
            end_col=col0 + 2,
            rule=self.rule.id,
            severity=self.rule.severity,
            message=(f'{what} indented {col0}; expected {cols[0]} (one level '
                     f'is {self.w})'),
            snippet=self.ctx.lines[line - 1].strip(),
            score=self.rule.default_score
        ))

    # The tokens of a macro's body all sit at the macro's name, so a node
    # starting where its parent starts came from the same expansion: only
    # the outermost node of an expansion is checked.
    def check_start(self, cursor, parent_pos, cols, owner, what: str):

        p = self.pos(cursor)

        if p != parent_pos:
            self.expect(p[0], p[1], cols, owner, what)

    def real_open(self, cursor) -> bool:
        s = cursor.extent.start
        return self.char_at(s.line, s.column - 1) == '{'

    def check_open(self, cursor, owner: _Owner):

        s = cursor.extent.start

        if self.real_open(cursor):
            self.expect(s.line, s.column - 1, (owner.col,), owner,
                        'opening brace')

    def check_close(self, cursor, owner: _Owner):

        e = cursor.extent.end

        if self.char_at(e.line, e.column - 2) == '}':
            self.expect(e.line, e.column - 2, (owner.col,), owner,
                        'closing brace')

    # --- declarations ------------------------------------------------------

    # A declaration whose first line belongs at one of `cols`.
    def decl(self, cursor, cols, owner: _Owner, parent_pos,
             what='declaration'):

        # What a header declares inside an `extern "C" { #include ... }`
        # is the main file's child too.
        if not self.in_main_file(cursor):
            return

        k = kind_of(cursor)
        here = self.pos(cursor)
        self.check_start(cursor, parent_pos, cols, owner, what)

        if k in _TRANSPARENT:
            self.transparent(cursor, cols, here)

        elif k in _RECORDS:
            self.record(cursor)

        elif k in _FUNCTIONS:

            mine = self.owner_of(cursor)

            for child in cursor.get_children():

                if kind_of(child) == K.COMPOUND_STMT:
                    self.body(child, mine, here)
                else:
                    self.nested(child)

        else:
            self.nested_children(cursor)

    # The contents of `extern "C" { ... }` or a namespace: at its own
    # level or a level in, as its first line says, then all alike.
    def transparent(self, cursor, cols, here):

        mine = self.owner_of(cursor)
        inner = (cols[0], self.level(mine, 1))
        first = None

        for child in cursor.get_children():

            if not self.in_main_file(child):
                continue

            line, col0 = self.pos(child)

            if first is None and (line, col0) != here:
                first = line

            if first is not None and first in self.expected:
                inner = (self.expected[first],)

            self.decl(child, inner, mine, here)

    # Members a level past the line the record starts on, its braces and
    # access specifiers at that line's column.
    def record(self, cursor):

        if not cursor.is_definition():
            return

        here = self.pos(cursor)
        mine = self.owner_of(cursor)
        brace = _first_token(cursor, '{')

        if brace is not None:
            self.expect(brace[0], brace[1], (mine.col,), mine, 'opening brace')

        self.check_close(cursor, mine)

        for child in cursor.get_children():

            k = kind_of(child)

            if k == K.CXX_ACCESS_SPEC_DECL:
                self.check_start(child, here, (mine.col,), mine,
                                 'access specifier')

            elif k is not None and k.is_declaration():
                self.decl(child, (self.level(mine, 1),), mine, here, 'member')

            else:
                self.nested(child)

    # Constructs inside a declaration or an expression that open a block
    # of their own: bodies of lambdas and statement expressions, hanging
    # initializer lists, records defined in place.
    def nested(self, cursor):

        if not self.in_main_file(cursor):
            return

        k = kind_of(cursor)

        if k == K.INIT_LIST_EXPR:
            self.init_list(cursor)
        elif k == K.COMPOUND_STMT:
            self.block(cursor, self.owner_of(cursor))
        elif k in _RECORDS:
            self.record(cursor)
        else:
            self.nested_children(cursor)

    def nested_children(self, cursor):

        for child in cursor.get_children():
            self.nested(child)

    # A hanging initializer list -- its `{` ends its line -- has its
    # elements a level past the `{` line and its `}` back at it. Others
    # are aligned: their elements are continuation lines.
    def init_list(self, cursor):

        line, col0 = self.pos(cursor)
        lines = self.ctx.lines
        text = lines[line - 1] if 1 <= line <= len(lines) else ''

        if self.real_open(cursor) and _only_comment(text[col0 + 1:]):
            mine = self.owner_at(line)
            self.check_close(cursor, mine)
            self.init_elements(cursor, mine)

        self.nested_children(cursor)

    # The lines inside a hanging list that start an element: their first
    # token is directly inside the list and follows its `{` or a `,`.
    # Directives inside the list are not part of it.
    def init_elements(self, cursor, owner: _Owner):

        col = self.level(owner, 1)
        depth = 0
        prev = None

        for t in cursor.get_tokens():

            sp = t.spelling
            line, col0 = t.location.line, t.location.column - 1

            if self.ctx.lines[line - 1].lstrip().startswith('#'):
                continue

            if depth == 1 and prev in ('{', ',') and sp != '}':
                self.expect(line, col0, (col,), owner, 'initializer element')

            if sp in ('{', '(', '['):
                depth += 1
            elif sp in ('}', ')', ']'):
                depth -= 1

            prev = sp

    # --- statements --------------------------------------------------------

    # The body of a statement (an if, a loop, a function, ...): braced,
    # its braces at the owner's column and its statements a level in; not
    # braced, the statement a level in.
    def body(self, cursor, owner: _Owner, parent_pos):

        if kind_of(cursor) == K.COMPOUND_STMT:
            self.check_open(cursor, owner)
            self.block(cursor, owner)
        else:
            self.stmt(cursor, (self.level(owner, 1),), owner, parent_pos)

    # The statements of a block whose owner is `owner`. A block a macro
    # opened (`NOREC_LOOP_BEGIN` expanding to `while (...) {`) reads as a
    # statement header: a `{` under it sits at its column, as a body's.
    def block(self, cursor, owner: _Owner):

        here = self.pos(cursor)
        col = self.level(owner, 1)
        macro_made = not self.real_open(cursor)
        self.check_close(cursor, owner)

        for child in cursor.get_children():

            k = kind_of(child)

            if k == K.LABEL_STMT:
                col = self.label(child, owner, here)
            elif k == K.COMPOUND_STMT and macro_made:
                self.stmt(child, (col, owner.col), owner, here)
            else:
                self.stmt(child, (col,), owner, here)

    # A goto label is at column 0, at its block owner's column, or at the
    # statements' column. In the last case it can also open a level of its
    # own, as a `case` does (computed gotos): the statements after it, up
    # to the next label, take the column of the first.
    def label(self, cursor, owner: _Owner, parent_pos) -> int:

        here = self.pos(cursor)
        col = self.level(owner, 1)

        if here != parent_pos:
            self.expect(here[0], here[1], (col, 0, owner.col), owner, 'label')

        children = list(cursor.get_children())

        if not children:
            return col

        sub = children[-1]

        if kind_of(sub) == K.LABEL_STMT:
            return self.label(sub, owner, here)

        sub_line = self.pos(sub)[0]

        if here[1] == col and self.indent(sub_line) == col + self.w:
            col += self.w

        self.stmt(sub, (col,), owner, here)
        return col

    def stmt(self, cursor, cols, owner: _Owner, parent_pos):

        if not self.in_main_file(cursor):
            return

        k = kind_of(cursor)
        here = self.pos(cursor)
        children = list(cursor.get_children())
        self.check_start(cursor, parent_pos, cols, owner, 'statement')
        mine = self.owner_of(cursor)

        if k == K.COMPOUND_STMT:
            self.block(cursor, mine)

        elif k in _CASES or k == K.LABEL_STMT:

            # Outside a switch's own block (a case under an if, a label
            # under a case): the statement under it is a level in.
            for child in children[-1:]:
                self.stmt(child, (self.level(mine, 1),), mine, here)

        elif k == K.IF_STMT and len(children) >= 2:

            self.nested(children[0])
            self.body(children[1], mine, here)

            if len(children) >= 3:
                self.else_branch(children[2], mine, here)

        elif k == K.SWITCH_STMT and children:

            for child in children[:-1]:
                self.nested(child)

            if kind_of(children[-1]) == K.COMPOUND_STMT:
                self.check_open(children[-1], mine)
                self.switch_block(children[-1], mine)
            else:
                self.body(children[-1], mine, here)

        elif k in _BODY_LAST and children:

            for child in children[:-1]:
                self.nested(child)

            self.body(children[-1], mine, here)

        elif k == K.DO_STMT and children:

            self.body(children[0], mine, here)

            for child in children[1:]:
                self.nested(child)

        elif k == K.CXX_TRY_STMT:
            self.try_stmt(children, mine, here)

        else:
            self.nested_children(cursor)

    # `} else if (...)` is an `if` at the depth of the first one, starting
    # mid-line; any other `else` has a body.
    def else_branch(self, cursor, owner: _Owner, here):

        if kind_of(cursor) == K.IF_STMT:
            self.stmt(cursor, (owner.col,), owner, here)
        else:
            self.body(cursor, owner, here)

    def try_stmt(self, children, owner: _Owner, here):

        for child in children:

            k = kind_of(child)

            if k == K.COMPOUND_STMT:
                self.check_open(child, owner)
                self.block(child, owner)

            elif k == K.CXX_CATCH_STMT:

                self.check_start(child, here, (owner.col,), owner, 'catch')

                for sub in child.get_children():

                    if kind_of(sub) == K.COMPOUND_STMT:
                        self.check_open(sub, owner)
                        self.block(sub, owner)

    # A switch's block: its `case` labels a level in (or flush with the
    # switch: switch_case_indent's finding, not this rule's), each as the
    # first one, and the statements under a case a level past it.
    def switch_block(self, cursor, owner: _Owner):

        here = self.pos(cursor)
        case_cols = (self.level(owner, 1), owner.col)
        case_owner = _Owner(self.level(owner, 1), owner.line)
        self.check_close(cursor, owner)

        for child in cursor.get_children():

            k = kind_of(child)

            if k in _CASES:

                case_owner = self.case(child, case_cols, owner, here)

                if case_owner.line in self.expected:
                    case_cols = (case_owner.col,)

            elif k == K.LABEL_STMT:
                self.label(child, case_owner, here)

            else:
                self.stmt(child, (self.level(case_owner, 1),), case_owner, here)

    # A case label, and the statement under it: a level past the label,
    # or, a `{` on a line of its own, at the label's column (as a body's)
    # or a level past it (as a block's).
    def case(self, cursor, case_cols, owner: _Owner, parent_pos) -> _Owner:

        here = self.pos(cursor)
        children = list(cursor.get_children())
        self.check_start(cursor, parent_pos, case_cols, owner, 'case label')
        mine = self.owner_of(cursor)

        if not children:
            return mine

        for child in children[:-1]:
            self.nested(child)

        sub = children[-1]

        if kind_of(sub) in _CASES:
            return self.case(sub, case_cols, owner, here)

        if kind_of(sub) == K.LABEL_STMT:
            self.label(sub, mine, here)
            return mine

        cols = (self.level(mine, 1),)

        if kind_of(sub) == K.COMPOUND_STMT:
            cols += (mine.col,)

        self.stmt(sub, cols, mine, here)
        return mine


# The number of conditional blocks open at each line (index 0: the file).
# A directive line belongs to the level outside the block it opens or
# closes.
def _pp_depths(lines: List[str]) -> List[int]:

    out = [0]
    depth = 0

    for text in lines:

        if _PP_CLOSE.match(text):
            depth = max(depth - 1, 0)
            out.append(depth)

        elif _PP_OPEN.match(text):
            out.append(depth)
            depth += 1

        elif re.match(r'\s*#\s*(else|elif)', text):
            out.append(max(depth - 1, 0))

        else:
            out.append(depth)

    out.append(depth)
    return out


# Whether a line starts a C++ raw string literal that it does not close.
def _opens_raw_string(text: str) -> bool:

    for m in _RAW_OPEN.finditer(text):
        if ')' + m.group(1) + '"' not in text[m.end():]:
            return True

    return False


def _not_code(text: str) -> bool:
    rest = text.strip()
    return not rest or rest.startswith(('#', '//', '/*', '*'))


def _first_token(cursor, spelling: str):

    for t in cursor.get_tokens():

        if t.spelling == spelling:
            return (t.location.line, t.location.column - 1)

    return None


def _only_comment(text: str) -> bool:

    rest = text.strip()
    return not rest or rest.startswith('/*') or rest.startswith('//')


RULE = IndentDepth()
