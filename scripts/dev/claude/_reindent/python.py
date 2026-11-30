# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-module-docstring
# pylint: disable=missing-function-docstring

# Re-indents Python from one width to another, keeping every alignment.
#
# The tokenizer says what each line is:
#
#   - the first line of a logical line is at its block's depth: its
#     indent is rescaled;
#   - a line inside brackets is aligned under its open bracket (it moves
#     with the bracket's line), hangs from the bracket's line (a whole
#     number of levels, rescaled), or is aligned under a token of a line
#     before it; a closing bracket starting a line goes where its
#     opener's line went;
#   - a line after a backslash continues its logical line the same way;
#   - the lines inside a multi-line string stay as they are, except a
#     docstring's, which move with the docstring's first line;
#   - a comment on a line of its own is at a depth, or under the trailing
#     comment of the line before.
#
# Trailing comments sharing a column keep sharing one, and the
# `bad-indentation` pylint pragmas, there only because the width was 3,
# go.

import ast
import io
import re
import tokenize

from typing import Dict, List, Optional, Set, Tuple

_SKIP = (tokenize.NL, tokenize.NEWLINE, tokenize.INDENT, tokenize.DEDENT,
         tokenize.ENDMARKER)

_PRAGMA = re.compile(r'#\s*pylint:\s*disable=(.*)$')

_DOC_OWNERS = (ast.Module, ast.ClassDef, ast.FunctionDef, ast.AsyncFunctionDef)


class Converter:

    def __init__(self, text: str, old: int, new: int):

        self.text = text
        self.lines = text.split('\n')
        self.old = old
        self.new = new
        self.n = len(self.lines)
        self.old_ind = [ _lead(t) for t in self.lines ]
        self.new_ind = list(self.old_ind)
        self.warnings: List[Tuple[int, str]] = []

        self.tokens = list(tokenize.generate_tokens(io.StringIO(text).readline))
        self.verbatim: Set[int] = set()        # 0-based lines inside strings
        self.docstring_of: Dict[int, int] = {} # line -> docstring's first line
        self.trailing: List[Optional[int]] = [None] * self.n
        self.alone: List[Optional[int]] = [None] * self.n
        self.fstring_from = 0

    def delta(self, i: int) -> int:
        return self.new_ind[i] - self.old_ind[i]

    def warn(self, i: int, msg: str):
        self.warnings.append((i + 1, msg))

    def scale_level(self, i: int) -> int:

        old = self.old_ind[i]

        if old % self.old == 0:
            return old // self.old * self.new

        self.warn(i, f'indent {old} is not a multiple of {self.old}')
        return old

    # A whole number of levels past `ref` stays so many levels past it;
    # anything else is alignment and moves with it.
    def hanging(self, i: int, ref: int) -> int:

        old = self.old_ind[i]
        off = old - self.old_ind[ref]

        if off > 0 and off % self.old == 0:
            return self.new_ind[ref] + off // self.old * self.new

        return old + self.delta(ref)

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

    # The nearest line, from the one before `i` back to `ref`, with an
    # operand starting at column `col`, or None.
    def aligned_with(self, col: int, ref: int, i: int) -> Optional[int]:

        for k in range(i - 1, ref - 1, -1):

            text = self.lines[k]

            if not 0 < col < len(text) or not _operand(text[col]):
                continue

            if text[col - 1] in ' ([{':
                return k

        return None

    def run(self) -> List[str]:

        self.mark_strings()

        stack: List[Tuple[int, bool]] = [] # (line of the opener, aligned)
        logical_start: Optional[int] = None
        prev_code: Optional[int] = None
        seen_lines: Set[int] = set()
        code_lines: Set[int] = set()

        for idx, tok in enumerate(self.tokens):

            if tok.type in (tokenize.INDENT, tokenize.DEDENT,
                            tokenize.ENDMARKER):

                continue

            line = tok.start[0] - 1

            if tok.type in (tokenize.NL, tokenize.NEWLINE):

                if tok.type == tokenize.NEWLINE:
                    logical_start = None

                continue

            if line not in seen_lines and line not in self.verbatim:

                seen_lines.add(line)

                if self.old_ind[line] == tok.start[1]:
                    self.place(line, tok, stack, logical_start, prev_code)

                if logical_start is None and tok.type != tokenize.COMMENT:
                    logical_start = line

            if tok.type == tokenize.COMMENT:

                if line in code_lines:
                    self.trailing[line] = tok.start[1]

                continue

            code_lines.add(line)

            if tok.type == tokenize.OP and tok.string in '([{':
                nxt = self.next_on_line(idx)
                stack.append((line, nxt is not None))

            elif tok.type == tokenize.OP and tok.string in ')]}':

                if stack:
                    stack.pop()

            prev_code = tok.end[0] - 1

        for first, lines in self.docstrings():
            for k in lines:
                self.new_ind[k] = self.old_ind[k] + self.delta(first)

        out = []

        for i, text in enumerate(self.lines):

            if text.strip() and self.new_ind[i] != self.old_ind[i]:
                out.append(' ' * self.new_ind[i] + text.lstrip(' '))
            else:
                out.append(text)

        self.align_comment_columns(out)
        return _drop_pragmas(out)

    # The next token on the same line as token `idx`, past comments, or
    # None.
    def next_on_line(self, idx: int):

        line = self.tokens[idx].start[0]

        for tok in self.tokens[idx + 1:]:

            if (tok.start[0] != line or
                tok.type in (tokenize.NL, tokenize.NEWLINE)):

                return None

            if tok.type != tokenize.COMMENT:
                return tok

        return None

    def place(self, i: int, tok, stack, logical_start, prev_code):

        old = self.old_ind[i]

        # A comment on a line of its own sharing the column of trailing
        # comments next to it is moved with them, at the end.
        if tok.type == tokenize.COMMENT and not stack:

            self.alone[i] = old
            above = self.comment_column_above(i, old)

            if above is not None:
                self.new_ind[i] = old + self.delta(above)
            elif old % self.old == 0:
                self.new_ind[i] = self.scale_level(i)
            elif prev_code is not None:
                self.new_ind[i] = old + self.delta(prev_code)

            return

        if stack:

            opener, aligned = stack[-1]
            closing = tok.type == tokenize.OP and tok.string in ')]}'

            if aligned and not closing:
                self.new_ind[i] = old + self.delta(opener)
                return

            if closing:
                self.new_ind[i] = self.hanging(i, opener)
                return

            off = old - self.old_ind[opener]

            if off > 0 and off % self.old == 0:
                self.new_ind[i] = self.hanging(i, opener)
                return

            under = self.aligned_with(old, opener + 1, i)
            ref = under if under is not None else opener
            self.new_ind[i] = old + self.delta(ref)
            return

        if logical_start is not None:

            # After a backslash: aligned under a token, or hanging.
            under = self.aligned_with(old, logical_start, i)

            if under is not None:
                self.new_ind[i] = old + self.delta(under)
            else:
                self.new_ind[i] = self.hanging(i, logical_start)

            return

        self.new_ind[i] = self.scale_level(i)

    # The lines inside multi-line strings, past their first.
    def mark_strings(self):

        for tok in self.tokens:

            if tok.type == tokenize.STRING and tok.end[0] > tok.start[0]:

                for k in range(tok.start[0], tok.end[0]):
                    self.verbatim.add(k)

            # f-strings tokenize as several tokens in Python 3.12+.
            if getattr(tokenize, 'FSTRING_START', None) == tok.type:
                self.fstring_from = tok.start[0]

            if getattr(tokenize, 'FSTRING_END', None) == tok.type:

                for k in range(self.fstring_from, tok.end[0]):
                    self.verbatim.add(k)

    # (first line, other lines) of every docstring spanning lines, 0-based.
    def docstrings(self):

        tree = ast.parse(self.text)

        for node in ast.walk(tree):

            if not isinstance(node, _DOC_OWNERS) or not node.body:
                continue

            first = node.body[0]

            if is_docstring(first) and first.end_lineno > first.lineno:
                start = first.lineno - 1
                yield start, range(start + 1, first.end_lineno)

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
                    at = col + self.delta(k)
                    out[k] = out[k][:at] + ' ' * (target - at) + out[k][at:]
                    continue

                self.warnings = [ w for w in self.warnings if w[0] != k + 1 ]
                out[k] = ' ' * target + out[k].lstrip(' ')

    def comment_cols(self, k: int):
        return (self.trailing[k], self.alone[k])


def convert(text: str, old: int, new: int):
    conv = Converter(text, old, new)
    out = conv.run()
    return '\n'.join(out), conv.warnings


def is_docstring(stmt) -> bool:

    value = getattr(stmt, 'value', None)

    return (isinstance(stmt, ast.Expr) and isinstance(value, ast.Constant) and
            isinstance(value.value, str))


def _lead(text: str) -> int:
    return len(text) - len(text.lstrip(' ')) if text.strip() else 0

def _operand(ch: str) -> bool:
    return ch.isalnum() or ch in '_([{"\'-'


# Removes `bad-indentation` from the pylint pragmas: it was there only
# because pylint expects 4. A pragma left with nothing to disable goes,
# and so does its line. Only comments are pragmas: the same text in a
# string literal stays.
def _drop_pragmas(lines: List[str]) -> List[str]:

    out = []
    comments = _comment_columns('\n'.join(lines))

    for i, text in enumerate(lines):

        m = _PRAGMA.match(text, comments[i]) if i in comments else None

        if not m or 'bad-indentation' not in m.group(1):
            out.append(text)
            continue

        names = [ n.strip() for n in m.group(1).split(',') ]
        names = [ n for n in names if n and n != 'bad-indentation' ]
        head = text[:m.start()].rstrip()

        if names:
            out.append(text[:m.start()] + '# pylint: disable=' +
                       ', '.join(names))
        elif head:
            out.append(head)

    return out


# The column of the comment on each line that has one (0-based lines).
def _comment_columns(text: str) -> Dict[int, int]:

    cols = {}
    tokens = tokenize.generate_tokens(io.StringIO(text).readline)

    for tok in tokens:
        if tok.type == tokenize.COMMENT:
            cols[tok.start[0] - 1] = tok.start[1]

    return cols
