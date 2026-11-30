# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-module-docstring
# pylint: disable=missing-class-docstring, missing-function-docstring

# Re-indents C, C++, assembly and linker scripts from one width to
# another, keeping every alignment.
#
# A line's new indent depends on what it is:
#
#   - a level line (the start of a statement, a declaration, a member,
#     an element of a braced list, a case, a label, a brace) is
#     rescaled: a level past its block's opener line before is a level
#     past it after;
#   - a line aligned under an open bracket, or under a token of the
#     statement it continues, moves with that line;
#   - a hanging continuation (its bracket ends a line, or no bracket at
#     all) is rescaled from the line it hangs from;
#   - a closing bracket on a line of its own goes where its opener's
#     line went;
#   - the lines inside a block comment move with the line the comment
#     starts on, the lines of a raw string not at all;
#   - a directive at column 0 stays there; an indented one is a level
#     line; the body of a multi-line #define is code of its own, from
#     column 0.
#
# Then what was aligned past the indent stays aligned: trailing comments
# sharing a column over lines that moved by different amounts, and the
# backslashes of a multi-line macro.

import re

from dataclasses import dataclass, field
from typing import List, Optional

from .langs import C, ASM, LD

_CONTROL = frozenset({'if', 'for', 'while', 'switch'})

_DIRECTIVES = frozenset({
    'include', 'define', 'undef', 'if', 'ifdef', 'ifndef', 'elif', 'else',
    'endif', 'error', 'warning', 'pragma', 'line', 'include_next', 'elifdef',
    'elifndef',
})

_WORD = re.compile(r'[A-Za-z_][A-Za-z_0-9]*')

# An operator ending its line past padding of two spaces or more.
_PADDED_OP = re.compile(r'\S\s{2,}(\|\||&&|[-+*/|&^?:,])$')
_LABEL = re.compile(r'[A-Za-z_][A-Za-z_0-9]*\s*:(?!:)')
_ACCESS = re.compile(r'(public|private|protected)\s*:')


# An open bracket: its character, the line it is on, whether code
# follows it there (then what is inside is aligned under it), and, for a
# `{`, whether it opens a list (comma-separated elements) or a block.
@dataclass
class _Open:
    ch: str
    line: int
    aligned: bool
    keyword: str = ''
    is_list: bool = False

# Where the code of one context (the file, or a macro's body) stands at
# the start of a line: its open brackets, how its last code line ended,
# the first line of the statement going on, and of the header a
# brace-less body hangs from. The last two significant tokens, and what
# preceded the `(` last closed, tell a list's `{` from a block's.
@dataclass
class _Code:
    stack: List[_Open] = field(default_factory=list)
    end: str = 'boundary'
    stmt_line: Optional[int] = None
    header_line: Optional[int] = None
    last_code_line: Optional[int] = None
    prev_sig: str = ''
    prev_sig2: str = ''
    closed_keyword: str = ''

# What lexing one line found: the line with its comments and literals
# blanked, where a trailing comment starts, whether the line is only a
# comment, and what it leaves open: a block comment, a raw string (its
# delimiter), a string continued by a backslash.
@dataclass
class _Lexed:
    code: str = ''
    comment_col: Optional[int] = None
    comment_only: bool = False
    ends_in_comment: bool = False
    raw_delim: Optional[str] = None
    in_string: bool = False


class Converter:

    def __init__(self, lines: List[str], old: int, new: int, lang: str):

        self.lines = lines
        self.old = old
        self.new = new
        self.lang = lang
        self.n = len(lines)
        self.old_ind = [ _lead(t) for t in lines ]
        self.new_ind = list(self.old_ind)
        self.warnings = []

        # Per line: the column a trailing comment starts at (old), and the
        # line a standalone comment is aligned with.
        self.trailing = [None] * self.n
        self.alone = [None] * self.n
        self.trailing_op = [None] * self.n
        self.in_macro = [False] * self.n

    # --- arithmetic --------------------------------------------------------

    def delta(self, i: int) -> int:
        return self.new_ind[i] - self.old_ind[i]

    def scale(self, cols: int) -> int:
        return cols // self.old * self.new

    # A level line: `off` columns past its opener's line (any multiple of
    # the old width), or, when that is not a whole number of levels
    # (labels at column 0, directives), on its own.
    def level(self, i: int, ref: Optional[int]) -> int:

        old = self.old_ind[i]

        if ref is not None:

            off = old - self.old_ind[ref]

            if off >= 0 and off % self.old == 0:
                return self.new_ind[ref] + self.scale(off)

        if old % self.old == 0:
            return self.scale(old)

        self.warn(i, f'indent {old} is not a multiple of {self.old}')
        return old + (self.delta(ref) if ref is not None else 0)

    def warn(self, i: int, msg: str):
        self.warnings.append((i + 1, msg))

    # --- the pass ----------------------------------------------------------

    def run(self) -> List[str]:

        top = _Code()
        macro: Optional[_Code] = None
        directive_line = None     # a directive continued by `\`
        comment_line = None       # the line an open block comment started on
        raw_delim = None
        in_string = False

        for i, text in enumerate(self.lines):

            body = text.strip()
            cont_directive = directive_line is not None

            if not body:
                if not cont_directive:
                    continue

            if raw_delim is not None:

                end = text.find(raw_delim)

                if end >= 0:
                    self.after_literal(i, text, end + len(raw_delim), top)
                    raw_delim = None

                continue

            if in_string:

                end = _string_end(text)
                in_string = end < 0

                if end >= 0:
                    self.after_literal(i, text, end, top)

                continue

            if comment_line is not None:
                self.new_ind[i] = self.old_ind[i] + self.delta(comment_line)
                lx = self.lex(text, True)

                if not lx.ends_in_comment:
                    comment_line = None

                    if lx.code.strip():
                        self.code_line_after_comment(i, lx, macro or top)

                if cont_directive and not text.rstrip().endswith('\\'):
                    directive_line = None
                    macro = None

                continue

            if cont_directive:

                if macro is not None:
                    self.in_macro[i] = True
                    lx = self.lex(text, False)
                    self.place(i, lx, macro)
                    self.advance(i, lx, macro)
                else:
                    lx = self.lex(text, False)
                    self.new_ind[i] = (self.old_ind[i] +
                                       self.delta(directive_line))

                if lx.ends_in_comment:
                    comment_line = i

                if not text.rstrip().endswith('\\'):
                    directive_line = None
                    macro = None

                continue

            if self.is_directive(body):

                self.new_ind[i] = (
                    0 if self.old_ind[i] == 0 else self.level(i, None)
                )
                lx = self.lex(text, False)

                if lx.ends_in_comment:
                    comment_line = i

                if text.rstrip().endswith('\\'):

                    directive_line = i

                    if re.match(r'#\s*define\b', body):
                        macro = _Code()
                        self.in_macro[i] = True
                        self.advance(i, _define_body(lx), macro)

                continue

            lx = self.lex(text, False)
            self.place(i, lx, top)
            self.advance(i, lx, top)

            if lx.ends_in_comment:
                comment_line = i

            raw_delim = lx.raw_delim
            in_string = lx.in_string

        out = []

        for i, text in enumerate(self.lines):

            if text.strip() and self.new_ind[i] != self.old_ind[i]:
                out.append(' ' * self.new_ind[i] + text.lstrip(' '))
            else:
                out.append(text)

        self.align_comment_columns(out)
        self.align_operator_columns(out)
        _realign_backslashes(self.lines, out, self.in_macro)
        return out

    def is_directive(self, body: str) -> bool:

        if not body.startswith('#'):
            return False

        if self.lang != ASM:
            return True

        m = _WORD.match(body[1:].lstrip())
        return bool(m) and m.group(0) in _DIRECTIVES

    # A block comment ended mid-line and code follows it: the code moves
    # with the line.
    def code_line_after_comment(self, i: int, lx: _Lexed, cs: _Code):
        self.advance(i, lx, cs)

    # A literal spanning lines ended at column `at` of line `i`: the code
    # after it counts, the line itself stays as it is.
    def after_literal(self, i: int, text: str, at: int, cs: _Code):

        lx = self.lex(' ' * at + text[at:], False)
        self.advance(i, lx, cs)

    # --- placing a code line -----------------------------------------------

    def place(self, i: int, lx: _Lexed, cs: _Code):

        code = lx.code
        first = code.lstrip()[:1]
        top = cs.stack[-1] if cs.stack else None
        old = self.old_ind[i]
        prev = cs.last_code_line

        # The empty line of a macro: its backslash is realigned with the
        # others.
        if code.strip() == '\\':
            return

        # A comment on a line of its own at the indent of a continuation
        # line before it (not a level) moves with that line. One sharing
        # the column of trailing comments next to it is moved with them,
        # at the end (align_comment_columns).
        if lx.comment_only:

            self.alone[i] = old
            above = self.comment_column_above(i, old)

            if above is not None:
                self.new_ind[i] = old + self.delta(above)
                return

            # Not at a level: placed against the code line above it (under
            # its `;`, or at its indent).
            if prev is not None and prev == i - 1 and old % self.old:
                self.new_ind[i] = old + self.delta(prev)
                return

        if top is not None and first and _closes(first, top.ch):
            self.new_ind[i] = self.hanging(i, top.line)
            return

        if top is not None and (top.ch != '{' or top.aligned):
            self.new_ind[i] = self.in_bracket(i, top)
            return

        opener = top.line if top is not None else None

        if lx.comment_only or self.lang in (ASM, LD):
            self.new_ind[i] = self.level(i, opener)
            return

        if cs.end == 'boundary' or (cs.end == 'comma' and top and top.is_list):
            self.new_ind[i] = self.level(i, opener)
            return

        if cs.end == 'header':
            self.new_ind[i] = self.hanging(i, cs.header_line)
            return

        # A statement continued past its first line, outside any bracket:
        # aligned under one of its tokens, or hanging a level in.
        ref = cs.stmt_line if cs.stmt_line is not None else prev

        if ref is None:
            self.new_ind[i] = self.level(i, opener)
            return

        under = self.aligned_with(old, ref, i)

        if under is not None:
            self.new_ind[i] = old + self.delta(under)
        else:
            self.new_ind[i] = self.hanging(i, ref)

    # The nearest line above `i`, in its block (no blank line between),
    # whose trailing comment starts at column `col`: a comment on a line
    # of its own at that column continues a comment column, not a level.
    def comment_column_above(self, i: int, col: int):

        k = i - 1

        while k >= 0 and self.lines[k].strip():

            if self.trailing[k] == col:
                return k

            k -= 1

        return None

    # A line inside a `(`, a `[` or an aligned `{`: under the bracket, or
    # hanging from its line, or aligned under a token of a line since.
    def in_bracket(self, i: int, top: _Open) -> int:

        old = self.old_ind[i]

        if top.aligned:
            return old + self.delta(top.line)

        off = old - self.old_ind[top.line]

        if off > 0 and off % self.old == 0:
            return self.new_ind[top.line] + self.scale(off)

        under = self.aligned_with(old, top.line + 1, i)
        return old + self.delta(under if under is not None else top.line)

    # A whole number of levels past `ref` stays so many levels past it;
    # anything else is alignment and moves with it.
    def hanging(self, i: int, ref: Optional[int]) -> int:

        old = self.old_ind[i]

        if ref is None:
            return self.level(i, None)

        off = old - self.old_ind[ref]

        if off > 0 and off % self.old == 0:
            return self.new_ind[ref] + self.scale(off)

        return old + self.delta(ref)

    # The nearest line, from the one before `i` back to `ref`, with an
    # operand starting at column `col` (or a value past a sign starting
    # its line: `-5,` over `12`), or None. A column that falls on an
    # operator (`rc +=`, `x = a`) is not alignment.
    def aligned_with(self, col: int, ref: int, i: int) -> Optional[int]:

        for k in range(i - 1, ref - 1, -1):

            text = self.lines[k]

            if not 0 < col < len(text) or not _operand_start(text[col]):
                continue

            before = text[col - 1]

            if before in ' (':
                return k

            if col - 1 == self.old_ind[k] and before in '-+!~*&':
                return k

        return None

    # --- advancing the state over a code line ------------------------------

    def advance(self, i: int, lx: _Lexed, cs: _Code):

        code = lx.code.rstrip()

        if code.endswith('\\'):
            code = code[:-1]

        m = _PADDED_OP.search(lx.code.rstrip().rstrip('\\').rstrip())

        if m:
            self.trailing_op[i] = m.start(1)

        if lx.comment_col is not None and not lx.comment_only:
            self.trailing[i] = lx.comment_col

        if not code.strip():
            return

        in_list = cs.end == 'comma' and cs.stack and cs.stack[-1].is_list

        if cs.end in ('boundary', 'header') or in_list:
            cs.stmt_line = i

        for m in _tokens(code):

            tok = m.group(0)
            col = m.start()

            template = (
                tok == '<' and self.lang == C and _ends_line(code, m.end()) and
                _WORD.fullmatch(cs.prev_sig)
            )

            if template:
                cs.stack.append(_Open('<', i, False, cs.prev_sig))

            elif tok == '>' and cs.stack and cs.stack[-1].ch == '<':
                cs.stack.pop()

            elif tok in ('(', '[', '{'):

                rest = code[col + 1:].strip().rstrip('\\').strip()
                op = _Open(tok, i, bool(rest), cs.prev_sig)

                # What is inside a hanging `{` is measured from the line its
                # statement starts on (`if (a &&` for a `b) {`), unless the
                # `{` is itself inside a bracket (a lambda in a call).
                if tok == '{':

                    op.is_list = self.opens_list(cs)
                    in_bracket = any(o.ch != '{' for o in cs.stack)
                    hanging = not op.aligned and not in_bracket

                    if hanging and cs.stmt_line is not None:
                        op.line = cs.stmt_line

                cs.stack.append(op)

            elif tok in (')', ']', '}'):

                closed = cs.stack.pop() if cs.stack else None
                cs.closed_keyword = closed.keyword if closed else ''

            cs.prev_sig2 = cs.prev_sig
            cs.prev_sig = tok

        cs.last_code_line = i
        cs.end = self.line_end(code, cs)

        if cs.end == 'header':
            cs.header_line = cs.stmt_line if cs.stmt_line is not None else i

    # Whether a `{` opens a list (an initializer, an enum) rather than a
    # block: what precedes it says.
    def opens_list(self, cs: _Code) -> bool:

        p = cs.prev_sig

        if p in ('=', ',', '{', '(', '[', 'return'):
            return True

        # A compound literal: `= (struct foo) {`.
        if p == ')':
            return cs.closed_keyword in ('=', ',', '(', 'return')

        return 'enum' in (p, cs.prev_sig2)

    def line_end(self, code: str, cs: _Code) -> str:

        tail = code.rstrip()

        if tail.endswith('\\'):
            tail = tail[:-1].rstrip()

        if not tail:
            return cs.end

        top = cs.stack[-1] if cs.stack else None

        if top is not None and top.ch != '{':
            return 'open'

        body = tail.lstrip()

        if tail.endswith((';', '{', '}')):
            return 'boundary'

        if tail.endswith(':'):

            label = (body.startswith(('case ', 'default')) or
                     _LABEL.fullmatch(body) or _ACCESS.fullmatch(body))

            if label:
                return 'boundary'

            return 'expr'

        if tail.endswith(','):
            return 'comma'

        if cs.prev_sig == ')' and cs.closed_keyword in _CONTROL:
            return 'header'

        last_word = _WORD.findall(tail)[-1:] if tail[-1:].isalnum() else []

        if last_word in (['else'], ['do']):
            return 'header'

        return 'expr'

    # --- lexing -------------------------------------------------------------

    def lex(self, text: str, in_comment: bool) -> _Lexed:

        out = list(text)
        lx = _Lexed()
        i = 0
        n = len(text)
        first_code = None

        def blank(a, b):
            for k in range(a, min(b, n)):
                out[k] = ' '

        while i < n:

            if in_comment:

                j = text.find('*/', i)

                if j < 0:
                    blank(i, n)
                    lx.ends_in_comment = True
                    break

                blank(i, j + 2)
                i = j + 2
                in_comment = False
                continue

            c = text[i]

            if text.startswith('/*', i):

                if first_code is None and lx.comment_col is None:
                    lx.comment_only = True

                if lx.comment_col is None:
                    lx.comment_col = i

                in_comment = True
                blank(i, i + 2)
                i += 2
                continue

            if text.startswith('//', i) or (
                self.lang == ASM and c == '#' and first_code is not None
            ):

                if first_code is None:
                    lx.comment_only = True

                if lx.comment_col is None:
                    lx.comment_col = i

                blank(i, n)
                break

            if self.lang == ASM and c == '#' and first_code is None:
                lx.comment_only = True
                lx.comment_col = i
                blank(i, n)
                break

            if c in ' \t':
                i += 1
                continue

            if first_code is None:
                first_code = i

                # A comment started earlier on the line only if code
                # follows it: then it is not a comment-only line.
                lx.comment_only = False

                if lx.comment_col is not None and lx.comment_col < i:
                    lx.comment_col = None

            if c == 'R' and text.startswith('"', i + 1) and self.lang == C:

                m = re.match(r'R"([^ ()\\]{0,16})\(', text[i:])

                if m:

                    delim = ')' + m.group(1) + '"'
                    j = text.find(delim, i + len(m.group(0)))

                    if j < 0:
                        blank(i + 1, n)
                        lx.raw_delim = delim
                        break

                    blank(i + 1, j + len(delim))
                    i = j + len(delim)
                    continue

            if c == '"' or (c == "'" and self.lang == C):

                j = i + 1

                while j < n and text[j] != c:
                    j += 2 if text[j] == '\\' else 1

                if j >= n:
                    blank(i + 1, n)
                    lx.in_string = c == '"' and text.rstrip().endswith('\\')
                    break

                blank(i + 1, j)
                i = j + 1
                continue

            i += 1

        if in_comment:
            lx.ends_in_comment = True

        lx.code = ''.join(out)
        return lx

    # --- what stays aligned past the indent ---------------------------------

    # Operators padded out to a column at the end of their lines (the
    # `||` of a condition laid out as a table) keep sharing one.
    def align_operator_columns(self, out: List[str]):

        i = 0

        while i < self.n:

            col = self.trailing_op[i]

            if col is None:
                i += 1
                continue

            j = i

            while j + 1 < self.n and self.trailing_op[j + 1] == col:
                j += 1

            run = range(i, j + 1)
            target = col + max(self.delta(k) for k in run)
            i = j + 1

            for k in run:
                out[k] = _pad_to(out[k], col + self.delta(k), target)

    def comment_cols(self, k: int):
        return (self.trailing[k], self.alone[k])

    # A run of lines whose comments shared a column -- trailing comments,
    # and comments on lines of their own between or under them -- keeps
    # sharing one: past the line that moved the most.
    def align_comment_columns(self, out: List[str]):

        i = 0

        while i < self.n:

            col = self.trailing[i]

            if col is None:
                col = self.alone[i]

            if col is None:
                i += 1
                continue

            j = i

            while j + 1 < self.n and col in self.comment_cols(j + 1):
                j += 1

            run = range(i, j + 1)
            moved = [ self.delta(k) for k in run if self.trailing[k] == col ]
            i = j + 1

            if not moved:
                continue

            target = col + max(moved)

            for k in run:

                if self.trailing[k] == col:
                    out[k] = _pad_to(out[k], col + self.delta(k), target)
                    continue

                # Not a level: aligned, and now placed.
                self.warnings = [ w for w in self.warnings if w[0] != k + 1 ]

                if self.new_ind[k] != target:
                    self.new_ind[k] = target
                    out[k] = ' ' * target + out[k].lstrip(' ')


def convert(text: str, old: int, new: int, lang: str = C):
    lines = text.split('\n')
    conv = Converter(lines, old, new, lang)
    out = conv.run()
    return '\n'.join(out), conv.warnings


def _lead(text: str) -> int:
    return len(text) - len(text.lstrip(' ')) if text.strip() else 0

def _closes(first: str, opener: str) -> bool:
    return (opener, first) in (('(', ')'), ('[', ']'), ('{', '}'), ('<', '>'))

def _ends_line(code: str, at: int) -> bool:
    return not code[at:].strip()

def _operand_start(ch: str) -> bool:
    return ch.isalnum() or ch in '_("\'['

def _tokens(code: str):
    return re.finditer(r'[A-Za-z_][A-Za-z_0-9]*|\d\w*|::|->|\S', code)


# Where a string literal continued from the line before ends on this
# line (past its closing quote), or -1.
def _string_end(text: str) -> int:

    j = 0

    while j < len(text):

        if text[j] == '\\':
            j += 2
            continue

        if text[j] == '"':
            return j + 1

        j += 1

    return -1


# The part of a `#define` line that is the macro's body: what follows the
# name and its parameter list.
def _define_body(lx: _Lexed) -> _Lexed:

    m = re.match(r'\s*#\s*define\s+[A-Za-z_][A-Za-z_0-9]*(\([^)]*\))?', lx.code)
    start = m.end() if m else len(lx.code)
    body = ' ' * start + lx.code[start:]
    return _Lexed(code=body, comment_col=lx.comment_col)


# Moves what starts at column `at` of a line (a comment, an operator) to
# `target`, by widening the padding before it.
def _pad_to(text: str, at: int, target: int) -> str:

    if at >= len(text) or target <= at:
        return text

    return text[:at] + ' ' * (target - at) + text[at:]


# The backslashes ending the lines of a multi-line macro, which shared a
# column, share one again: the same, if every line still fits before it,
# else one past the longest line.
def _realign_backslashes(old: List[str], new: List[str], in_macro):

    i = 0
    n = len(new)

    while i < n:

        if not old[i].rstrip().endswith('\\'):
            i += 1
            continue

        j = i

        while j < n and old[j].rstrip().endswith('\\'):
            j += 1

        run = range(i, j)
        cols = { len(old[k].rstrip()) - 1 for k in run }
        changed = any(new[k] != old[k] for k in run)

        if len(cols) == 1 and len(run) > 1 and changed:

            col = cols.pop()
            bodies = [ new[k].rstrip()[:-1].rstrip() for k in run ]
            need = max(len(b) for b in bodies) + 1
            col = max(col, need)

            for k, b in zip(run, bodies):
                new[k] = b.ljust(col) + '\\'

        i = j
