# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-module-docstring
# pylint: disable=missing-class-docstring, missing-function-docstring

# Re-indents shell scripts and CMake files from one width to another.
#
#   - a line that starts a command is a level line: rescaled;
#   - a line continuing a command (after a backslash, or inside an open
#     parenthesis) hangs from the command's first line, a whole number of
#     levels (rescaled), or is aligned under a token of a line before it
#     (it moves with that line); a `)` starting a line goes where its
#     opener's line went;
#   - what is inside a heredoc, a quoted string spanning lines or a CMake
#     bracket argument or comment stays as it is;
#   - a comment on a line of its own is a level line, unless it shares
#     the column of the trailing comments next to it.

import re

from dataclasses import dataclass, field
from typing import List, Optional

from .langs import SHELL, CMAKE

_HEREDOC = re.compile(r'<<(-?)\s*(["\']?)([A-Za-z_][A-Za-z_0-9]*)\2')

# A `case` pattern with its first command on the same line: `-a)  cmd`.
_CASE_ITEM = re.compile(r'\s*[^()\s][^()]*\)\s+(?=\S)')


# What lexing one line found: the line with its strings and comments
# blanked, where a comment starts and whether it is all the line has,
# whether the command goes on past the line, what the line leaves open
# (a quote, a CMake bracket argument by its closing `]=]`), and the
# heredocs it starts, as (delimiter, tabs stripped).
@dataclass
class _Lexed:
    code: str = ''
    comment_col: Optional[int] = None
    comment_only: bool = False
    continued: bool = False
    open_quote: Optional[str] = None
    open_bracket: Optional[str] = None
    heredocs: List[tuple] = field(default_factory=list)


class Converter:

    def __init__(self, lines: List[str], old: int, new: int, lang: str):
        self.lines = lines
        self.old = old
        self.new = new
        self.lang = lang
        self.n = len(lines)
        self.old_ind = [ _lead(t) for t in lines ]
        self.new_ind = list(self.old_ind)
        self.trailing: List[Optional[int]] = [None] * self.n
        self.alone: List[Optional[int]] = [None] * self.n
        self.warnings = []
        self.levels_fit = 0 # level lines at a multiple of the width
        self.levels_off = 0

    def delta(self, i: int) -> int:
        return self.new_ind[i] - self.old_ind[i]

    def warn(self, i: int, msg: str):
        self.warnings.append((i + 1, msg))

    def level(self, i: int) -> int:

        old = self.old_ind[i]

        if old:
            if old % self.old == 0:
                self.levels_fit += 1
            else:
                self.levels_off += 1

        if old % self.old == 0:
            return old // self.old * self.new

        self.warn(i, f'indent {old} is not a multiple of {self.old}')
        return old

    # Hanging from line `ref` by a whole number of levels, at most `most`
    # of them: rescaled; anything else moves with `ref`.
    def hanging(self, i: int, ref: int, most: int = 0) -> int:

        old = self.old_ind[i]
        off = old - self.old_ind[ref]
        levels = off // self.old

        if off > 0 and off % self.old == 0 and (not most or levels <= most):
            return self.new_ind[ref] + levels * self.new

        return old + self.delta(ref)

    # The nearest code line above `i`, back to `top`, indented less than
    # it; `top` when there is none.
    def indented_less(self, i: int, top: int) -> int:

        for k in range(i - 1, top, -1):

            body = self.lines[k].lstrip()
            code = body and not body.startswith('#')

            if code and self.old_ind[k] < self.old_ind[i]:
                return k

        return top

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

    def aligned_with(self, col: int, ref: int, i: int) -> Optional[int]:

        for k in range(i - 1, ref - 1, -1):

            text = self.lines[k]

            if not 0 < col < len(text) or text[col] in ' \\':
                continue

            if text[col - 1] in ' (':
                return k

        return None

    def run(self) -> List[str]:

        heredocs = []           # (delimiter, strip tabs) still to read
        quote = None            # a quoted string open across lines
        bracket = None          # a CMake bracket argument open across lines
        stack = []              # (line of an open `(`, aligned)
        cmd_line = None         # first line of the command being continued

        for i, text in enumerate(self.lines):

            if heredocs:

                delim, strip = heredocs[0]
                body = text.lstrip('\t') if strip else text

                if body == delim:
                    heredocs.pop(0)

                continue

            if quote is not None or bracket is not None:

                lx = self.lex(text, quote, bracket)
                quote, bracket = lx.open_quote, lx.open_bracket
                stack_update(stack, lx.code, i)

                # The literal ended: so did its command, unless it goes on.
                if not (lx.continued or stack or quote or bracket):
                    cmd_line = None

                continue

            if not text.strip():
                continue

            lx = self.lex(text, None, None)
            self.place(i, lx, stack, cmd_line)

            if lx.comment_col is not None and not lx.comment_only:
                self.trailing[i] = lx.comment_col

            stack_update(stack, lx.code, i)

            if lx.continued or stack or lx.open_quote or lx.open_bracket:
                cmd_line = cmd_line if cmd_line is not None else i
            else:
                cmd_line = None

            quote, bracket = lx.open_quote, lx.open_bracket
            heredocs.extend(lx.heredocs)

        out = []

        for i, text in enumerate(self.lines):

            if text.strip() and self.new_ind[i] != self.old_ind[i]:
                out.append(' ' * self.new_ind[i] + text.lstrip(' '))
            else:
                out.append(text)

        self.align_comment_columns(out)
        _realign_backslashes(self.lines, out)
        return out

    def place(self, i: int, lx: _Lexed, stack, cmd_line):

        old = self.old_ind[i]
        first = lx.code.lstrip()[:1]

        if lx.comment_only:

            self.alone[i] = old
            above = self.comment_column_above(i, old)

            if above is not None:
                self.new_ind[i] = old + self.delta(above)
                return

        if stack:

            opener, aligned = stack[-1]

            # Under a token of a line since the `(`: it moves with that
            # line. Else it hangs from the `(` by levels, even when an
            # argument follows the `(` (`tilck_option(X` then `TYPE ...`).
            under = self.aligned_with(old, opener if aligned else opener + 1, i)

            if first == ')':
                self.new_ind[i] = self.hanging(i, opener)
            elif under is not None:
                self.new_ind[i] = old + self.delta(under)
            else:
                # It hangs from the nearest line above it indented less
                # (its call, or the start of the argument it continues);
                # deeper than two levels, it was meant to align.
                ref = self.indented_less(i, opener)
                self.new_ind[i] = self.hanging(i, ref, most=2)

            return

        if cmd_line is not None and not lx.comment_only:

            under = self.aligned_with(old, cmd_line, i)

            if under is not None:
                self.new_ind[i] = old + self.delta(under)
            else:
                self.new_ind[i] = self.hanging(i, cmd_line)

            return

        # Not a level, but under a token of the line before: it moves with
        # that line. Under the command after a `case` pattern, it does so
        # even at a multiple of the width.
        prev = i - 1

        while prev >= 0 and not self.lines[prev].strip():
            prev -= 1

        m = _CASE_ITEM.match(self.lines[prev]) if prev >= 0 else None

        if m and m.end() == old:
            self.new_ind[i] = old + self.delta(prev)
            return

        if old % self.old and prev >= 0:

            under = self.aligned_with(old, prev, i)

            if under is not None:
                self.new_ind[i] = old + self.delta(under)
                return

        self.new_ind[i] = self.level(i)

    # --- lexing -------------------------------------------------------------

    def lex(self, text: str, quote: Optional[str], bracket: Optional[str]):

        out = list(text)
        lx = _Lexed()
        i = 0
        n = len(text)
        seen_code = False

        def blank(a, b):
            for k in range(a, min(b, n)):
                out[k] = ' '

        while i < n:

            if bracket is not None:

                j = text.find(bracket, i)

                if j < 0:
                    blank(i, n)
                    lx.open_bracket = bracket
                    break

                blank(i, j + len(bracket))
                i = j + len(bracket)
                bracket = None
                continue

            if quote is not None:

                j = i

                while j < n and text[j] != quote:

                    # `"$(... '"' ...)"`: the substitution has its quotes.
                    if quote == '"' and text.startswith('$(', j):
                        j = _skip_substitution(text, j)
                        continue

                    j += 2 if text[j] == '\\' and quote == '"' else 1

                if j >= n:
                    blank(i, n)
                    lx.open_quote = quote
                    break

                blank(i, j)
                i = j + 1
                quote = None
                continue

            c = text[i]

            if c == '#' and (i == 0 or text[i - 1] in ' \t;('):

                m = (re.match(r'#\[(=*)\[', text[i:])
                     if self.lang == CMAKE else None)

                if m:
                    bracket = ']' + m.group(1) + ']'
                    blank(i, i + m.end())
                    i += m.end()
                    continue

                lx.comment_col = i
                lx.comment_only = not seen_code
                blank(i, n)
                break

            if self.lang == CMAKE:

                m = re.match(r'\[(=*)\[', text[i:])

                if m:
                    bracket = ']' + m.group(1) + ']'
                    blank(i + 1, i + m.end())
                    i += m.end()
                    seen_code = True
                    continue

            if c in '"\'' and not (self.lang == CMAKE and c == "'"):
                quote = c
                seen_code = True
                i += 1
                continue

            if c == '\\' and self.lang == SHELL:
                i += 2
                seen_code = True
                continue

            if c not in ' \t':
                seen_code = True

            i += 1

        if quote is not None:
            lx.open_quote = quote

        if bracket is not None:
            lx.open_bracket = bracket

        code = ''.join(out)
        lx.code = code
        tail = code.rstrip()

        # A shell command continues past a backslash, a pipe or a `&&`.
        lx.continued = (
            self.lang == SHELL and lx.open_quote is None and
            tail.endswith(('\\', '|', '&&'))
        )

        # A heredoc's delimiter may be quoted: matched in the text, at a
        # `<<` that is code.
        if self.lang == SHELL:
            for m in _HEREDOC.finditer(text):
                if code[m.start():m.start() + 2] == '<<':
                    lx.heredocs.append((m.group(3), m.group(1) == '-'))

        return lx

    # The lines whose text a conversion must keep: heredoc bodies, and the
    # lines inside quoted strings or bracket arguments past their first.
    def verbatim_lines(self) -> List[int]:

        out = []
        heredocs = []
        quote = bracket = None

        for i, text in enumerate(self.lines):

            if heredocs:

                out.append(i)
                delim, strip = heredocs[0]

                if (text.lstrip('\t') if strip else text) == delim:
                    heredocs.pop(0)

                continue

            if quote is not None or bracket is not None:
                out.append(i)

            lx = self.lex(text, quote, bracket)
            quote, bracket = lx.open_quote, lx.open_bracket
            heredocs.extend(lx.heredocs)

        return out

    # --- what stays aligned past the indent ---------------------------------

    def comment_cols(self, k: int):
        return (self.trailing[k], self.alone[k])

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


# The open parentheses after a line: pushed with whether code follows
# them on their line, popped by their `)`. A `)` with nothing open (a
# shell `case` pattern) is no bracket.
# The index past the `)` closing the `$(` at `j`, past the quotes and
# the nested substitutions inside it; the end of the line when it goes on.
def _skip_substitution(text: str, j: int) -> int:

    depth = 0
    k = j + 1

    while k < len(text):

        c = text[k]

        if c == '\\':
            k += 2
        elif c == "'":
            end = text.find("'", k + 1)
            k = len(text) if end < 0 else end + 1
        elif c == '"':
            k = _skip_double_quoted(text, k + 1)
        elif c == '(':
            depth += 1
            k += 1
        elif c == ')':
            depth -= 1
            k += 1
            if depth == 0:
                return k
        else:
            k += 1

    return len(text)


# The index past the `"` closing a string whose text starts at `k`.
def _skip_double_quoted(text: str, k: int) -> int:

    while k < len(text) and text[k] != '"':

        if text.startswith('$(', k):
            k = _skip_substitution(text, k)
        else:
            k += 2 if text[k] == '\\' else 1

    return min(k + 1, len(text))


def stack_update(stack, code: str, i: int):

    for m in re.finditer(r'[()]', code):

        if m.group(0) == '(':
            rest = code[m.end():].strip().rstrip('\\').strip()
            stack.append((i, bool(rest)))
        elif stack:
            stack.pop()


class OtherWidth(Exception):
    pass


# Raises OtherWidth for a file most of whose level lines are not at a
# multiple of `old`: written at another width.
def convert(text: str, old: int, new: int, lang: str):

    conv = Converter(text.split('\n'), old, new, lang)
    out = conv.run()

    if conv.levels_off > conv.levels_fit:
        raise OtherWidth()

    return '\n'.join(out), conv.warnings


def _lead(text: str) -> int:
    return len(text) - len(text.lstrip(' ')) if text.strip() else 0


# Backslashes ending continued lines that shared a column share one
# again: the same, if every line still fits before it, else one past the
# longest line.
def _realign_backslashes(old: List[str], new: List[str]):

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

        if (len(cols) == 1 and len(run) > 1 and
            any(new[k] != old[k] for k in run)):

            col = cols.pop()
            bodies = [ new[k].rstrip()[:-1].rstrip() for k in run ]
            col = max(col, max(len(b) for b in bodies) + 1)

            for k, b in zip(run, bodies):
                new[k] = b.ljust(col) + '\\'

        i = j
