# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-module-docstring
# pylint: disable=missing-function-docstring

# The proof that a conversion changed whitespace only: the two versions
# of a file, lexed, give the same tokens.
#
# Whitespace between tokens may change freely, newlines included where
# the language treats them as whitespace. What may not change: the
# text of every token, string literals byte for byte, the words of every
# comment, and, where a newline ends something (a directive, a line
# comment, a line of assembly), the lines themselves. Three additions
# are allowed: a backslash-newline (a line splice), a string literal
# split into adjacent literals, and braces around the one simple
# statement an if/for/while controls.

import ast
import inspect
import io
import re
import textwrap
import tokenize

from typing import List, Optional, Tuple

from . import python
from .langs import C, ASM, LD, PYTHON, SHELL, CMAKE, MARKDOWN

_DIRECTIVE_WORDS = frozenset({
    'include', 'define', 'undef', 'if', 'ifdef', 'ifndef', 'elif', 'else',
    'endif', 'error', 'warning', 'pragma', 'line', 'include_next', 'elifdef',
    'elifndef',
})

_TOKEN = re.compile(
    r'[A-Za-z_][A-Za-z_0-9]*|\.?\d(?:[\w.]|[eEpP][+-])*|'
    r'<<=|>>=|\.\.\.|->|\+\+|--|<<|>>|<=|>=|==|!=|&&|\|\||::|##|'
    r'[-+*/%&|^!=<>]=|\S'
)

_CONTROL = frozenset({'if', 'for', 'while'})
_NOT_SIMPLE = frozenset({'if', 'else', 'for', 'while', 'do', 'switch'})

Token = Tuple[str, object, int] # kind, value, line


class Mismatch(Exception):
    pass


def c_tokens(text: str, lang: str) -> List[Token]:

    lx = _CLexer(text, lang)
    return _merge(lx.run())


class _CLexer:

    def __init__(self, text: str, lang: str):
        self.t = text
        self.lang = lang
        self.i = 0
        self.line = 1
        self.out: List[Token] = []

    def peek(self, k: int = 0) -> str:
        j = self.i + k
        return self.t[j] if j < len(self.t) else ''

    def run(self) -> List[Token]:

        line_start = True

        while self.i < len(self.t):

            c = self.peek()

            if c == '\\' and self.peek(1) == '\n':
                self.i += 2
                self.line += 1
                continue

            if c == '\n':

                if self.lang == ASM:
                    self.out.append(('nl', None, self.line))

                self.i += 1
                self.line += 1
                line_start = True
                continue

            if c in ' \t\r\f\v':
                self.i += 1
                continue

            if line_start and c == '#' and self.directive_here():
                self.directive()
                continue

            line_start = False
            self.one()

        return self.out

    def directive_here(self) -> bool:

        if self.lang != ASM:
            return True

        m = re.match(r'#\s*([A-Za-z_]+)', self.t[self.i:])
        return bool(m) and m.group(1) in _DIRECTIVE_WORDS

    # A directive is one token: its own tokens, up to the newline that
    # ends it.
    def directive(self):

        start = self.line
        inner = _CLexer('', self.lang)
        inner.t = self.t
        inner.i = self.i
        inner.line = self.line

        while inner.i < len(self.t):

            c = inner.peek()

            if c == '\\' and inner.peek(1) == '\n':
                inner.i += 2
                inner.line += 1
                continue

            if c == '\n':
                break

            if c in ' \t\r\f\v':
                inner.i += 1
                continue

            inner.one()

        self.i = inner.i
        self.line = inner.line
        self.out.append(('directive', tuple(_strip_lines(_merge(inner.out))),
                         start))

    # One token at the current position.
    def one(self):

        t = self.t
        i = self.i
        line = self.line

        if t.startswith('/*', i):
            j = t.find('*/', i + 2)
            j = len(t) if j < 0 else j
            self.out.append(('comment', _comment_words(t[i + 2:j]), line))
            self.advance(j + 2)
            return

        if t.startswith('//', i) or (self.lang == ASM and t[i] == '#'):
            j = t.find('\n', i)
            j = len(t) if j < 0 else j
            start = i + (1 if t[i] == '#' else 2)
            self.out.append(('line_comment', tuple(t[start:j].split()), line))
            self.advance(j)
            return

        m = re.match(r'(u8|[uUL])?R"([^ ()\\]{0,16})\(', t[i:])

        if m and self.lang == C:
            end = ')' + m.group(2) + '"'
            j = t.find(end, i + m.end())
            j = len(t) if j < 0 else j + len(end)
            self.out.append(('raw', t[i:j], line))
            self.advance(j)
            return

        m = re.match(r'(u8|[uUL])?"', t[i:])

        if m or (t[i] == "'" and self.lang == C):

            q = '"' if m else "'"
            j = i + (m.end() if m else 1)

            while j < len(t) and t[j] != q and t[j] != '\n':
                j += 2 if t[j] == '\\' else 1

            kind = 'str' if q == '"' else 'char'
            self.out.append((kind, t[i:j + 1], line))
            self.advance(j + 1)
            return

        m = _TOKEN.match(t, i)
        self.out.append(('tok', m.group(0), line))
        self.advance(m.end())

    def advance(self, j: int):
        self.line += self.t.count('\n', self.i, j)
        self.i = j


# Adjacent string literals are one literal; line comments one after the
# other are one comment (a reflowed comment keeps its words).
def _merge(tokens: List[Token]) -> List[Token]:

    out: List[Token] = []

    for kind, val, line in tokens:

        if out and kind == 'str' and out[-1][0] == 'str':
            prev = out[-1]
            out[-1] = ('str', _concat(prev[1], val), prev[2])
            continue

        if out and kind == 'line_comment' and out[-1][0] == 'line_comment':
            prev = out[-1]
            out[-1] = ('line_comment', prev[1] + val, prev[2])
            continue

        # Assembly keeps its newlines: a comment line continuing the
        # comment that ended the line before is one comment with it.
        if (kind == 'line_comment' and len(out) > 1 and
            out[-1][0] == 'nl' and out[-2][0] == 'line_comment'):

            out.pop()
            prev = out[-1]
            out[-1] = ('line_comment', prev[1] + val, prev[2])
            continue

        out.append((kind, val, line))

    return out


# The words of a block comment, without the ` * ` that starts each of
# its lines past the first (reflowing a comment moves them).
def _comment_words(body: str) -> tuple:

    lines = body.split('\n')
    rest = [ re.sub(r'^\s*\*(?!/)', '', ln) for ln in lines[1:] ]
    return tuple(' '.join([lines[0]] + rest).split())


def _concat(a: str, b: str) -> str:

    pa = a[:a.index('"')]
    pb = b[:b.index('"')]
    return pa + a[len(pa):-1] + b[len(pb) + 1:] if pa == pb else a + ' ' + b


def _strip_lines(tokens: List[Token]) -> List[Tuple[str, object]]:
    return [ (k, v) for k, v, _ in tokens ]


def compare(old: List[Token], new: List[Token]) -> Optional[str]:

    new = _drop_added_braces(old, new)

    for k, (a, b) in enumerate(zip(old, new)):

        if a[:2] != b[:2]:
            return (f'line {a[2]} (now {b[2]}): {_show(a)} became {_show(b)}')

    if len(old) != len(new):
        longer = old if len(old) > len(new) else new
        extra = longer[min(len(old), len(new))]
        side = 'removed' if longer is old else 'added'
        return f'line {extra[2]}: {_show(extra)} {side}'

    return None


def _is(tok: Token, text: str) -> bool:
    return tok[0] == 'tok' and tok[1] == text


# The new tokens without the braces a fix added around the one-statement
# body of an if/for/while (a condition wrapped over lines needs them).
# Only a simple statement qualifies: braces around more than one, or
# around an `if` that an `else` follows, would change what the code does.
def _drop_added_braces(old: List[Token], new: List[Token]) -> List[Token]:

    out: List[Token] = []
    j = 0

    while j < len(new):

        tok = new[j]
        here = old[len(out)] if len(out) < len(old) else None
        added = _is(tok, '{') and not (here and _is(here, '{'))

        if added and out and _closes_control_header(out):

            end = _simple_statement_end(new, j + 1)

            if (end is not None and end + 1 < len(new) and
                _is(new[end + 1], '}')):

                out.extend(new[j + 1:end + 1])
                j = end + 2
                continue

        out.append(tok)
        j += 1

    return out


# Whether the last token of `toks` is the `)` of an if/for/while header.
def _closes_control_header(toks: List[Token]) -> bool:

    depth = 0

    for k in range(len(toks) - 1, -1, -1):

        if _is(toks[k], ')'):
            depth += 1
        elif _is(toks[k], '('):
            depth -= 1
            if depth == 0:
                prev = toks[k - 1] if k > 0 else ('', None, 0)
                return prev[0] == 'tok' and prev[1] in _CONTROL

        if depth == 0:
            return False

    return False


# The index of the `;` ending the simple statement that starts at `k`, or
# None when what starts there is not one.
def _simple_statement_end(toks: List[Token], k: int) -> Optional[int]:

    depth = 0

    for m in range(k, len(toks)):

        kind, text, _ = toks[m]

        if kind != 'tok':
            continue

        if depth == 0 and text in _NOT_SIMPLE:
            return None

        if text in ('(', '[', '{'):
            depth += 1
        elif text in (')', ']', '}'):
            depth -= 1
            if depth < 0:
                return None
        elif text == ';' and depth == 0:
            return m

    return None


def _show(tok: Token) -> str:

    kind, val, _ = tok

    if kind == 'directive':
        return 'a directive (' + ' '.join(str(v) for _, v in val)[:60] + ')'

    if kind in ('comment', 'line_comment'):
        return f'a comment ({" ".join(val)[:60]})'

    if kind == 'nl':
        return 'a line break'

    return repr(val)


def verify_text(old: str, new: str, lang: str) -> Optional[str]:

    if lang in (C, ASM, LD):
        return compare(c_tokens(old, lang), c_tokens(new, lang))

    if lang == PYTHON:
        return verify_python(old, new)

    if lang == CMAKE:
        return verify_cmake(old, new)

    if lang == SHELL:
        return verify_script(old, new, lang)

    if lang == MARKDOWN:
        return verify_markdown(old, new)

    raise ValueError(f'no verifier for {lang}')


# Markdown: the prose and the fences the same, and each code sample
# verified as its language (one that names none, byte for byte).
def verify_markdown(old: str, new: str) -> Optional[str]:

    from . import markdown   # pylint: disable=import-outside-toplevel

    a = list(markdown.segments(old))
    b = list(markdown.segments(new))

    if len(a) != len(b):
        return 'the fences changed'

    for (lang, x), (_, y) in zip(a, b):

        if lang is None:

            if x != y:
                return f'prose or an unnamed block changed: {x[0][:60]!r}'

            continue

        # An excerpt from inside a function starts indented.
        a_text = textwrap.dedent('\n'.join(x))
        b_text = textwrap.dedent('\n'.join(y))
        err = verify_text(a_text, b_text, lang)

        if err:
            return f'a {lang} sample: {err}'

    return None


# CMake: the same tokens. A newline inside a command's parentheses is
# whitespace, so arguments may wrap; quoted and bracket arguments are
# compared byte for byte (a split string would be two arguments), the
# comments by their words.
def verify_cmake(old: str, new: str) -> Optional[str]:

    a_toks, a_words = _cmake_tokens(old)
    b_toks, b_words = _cmake_tokens(new)

    for (la, x), (lb, y) in zip(a_toks, b_toks):
        if x != y:
            return f'line {la} (now {lb}): {x[:60]!r} became {y[:60]!r}'

    if len(a_toks) != len(b_toks):
        return 'a token was added or removed'

    if a_words != b_words:
        return 'the words of the comments changed'

    return None


_CMAKE_BRACKET = re.compile(r'\[(=*)\[')


def _cmake_tokens(text: str):

    toks: List[Tuple[int, str]] = []
    words: List[str] = []
    i = 0
    line, seen = 1, 0

    while i < len(text):

        c = text[i]
        line, seen = line + text.count('\n', seen, i), i
        bracket = _CMAKE_BRACKET.match(text, i + (c == '#'))

        if c in ' \t\r\n':
            i += 1
        elif c == '#':
            if bracket:
                end = text.find(']' + bracket.group(1) + ']', bracket.end())
                end = len(text) if end < 0 else end
                words += text[bracket.end():end].split()
                i = end + len(bracket.group(1)) + 2
            else:
                end = text.find('\n', i)
                end = len(text) if end < 0 else end
                words += text[i + 1:end].split()
                i = end
        elif bracket:
            close = ']' + bracket.group(1) + ']'
            end = text.find(close, bracket.end())
            end = len(text) if end < 0 else end + len(close)
            toks.append((line, text[i:end]))
            i = end
        elif c == '"':
            j = _scan_to(text, i + 1, '"') + 1
            toks.append((line, text[i:j]))
            i = j
        elif c in '()':
            toks.append((line, c))
            i += 1
        else:
            j = _scan_to(text, i, ' \t\r\n()#"')
            toks.append((line, text[i:j]))
            i = j

    return toks, words


# The index of the first of `stops` from `i` on, past backslash escapes
# (the end of the text when there is none).
def _scan_to(text: str, i: int, stops: str) -> int:

    while i < len(text) and text[i] not in stops:
        i += 2 if text[i] == '\\' else 1

    return min(i, len(text))


# Shell: the lines a conversion must keep (heredoc bodies, the lines of
# quoted strings spanning lines) byte for byte; every other line, with
# the lines a backslash continues joined to it (a newline ends a
# shell command, an agent may wrap one), the same but for the indent and
# the runs of spaces outside quotes.
def verify_script(old: str, new: str, lang: str) -> Optional[str]:

    a_keep, a_code, a_words = _script_parts(old, lang)
    b_keep, b_code, b_words = _script_parts(new, lang)

    if a_keep != b_keep:
        return 'a heredoc or a string spanning lines changed'

    for (la, x), (lb, y) in zip(a_code, b_code):
        if _squeeze(x) != _squeeze(y):
            return f'line {la} (now {lb}): {x.strip()[:60]!r} changed'

    if len(a_code) != len(b_code):
        return f'{len(a_code)} logical lines became {len(b_code)}'

    if a_words != b_words:
        return 'the words of the comments changed'

    return None


def _script_parts(text: str, lang: str):

    from . import script     # pylint: disable=import-outside-toplevel

    lines = text.split('\n')
    keep_idx = set(script.Converter(lines, 3, 3, lang).verbatim_lines())
    keep = [ lines[k] for k in sorted(keep_idx) ]
    code = []
    words: List[str] = []
    pending = None

    for k, line in enumerate(lines):

        if k in keep_idx:
            continue

        # A comment's words, in the order of all the comments: a
        # reflowed comment moves them between lines, and keeps them.
        line, comment = _split_comment(line, lang)
        words += comment.split()

        if pending is not None:
            pending = (pending[0], pending[1] + ' ' + line.strip())
        else:
            pending = (k + 1, line)

        if pending[1].rstrip().endswith('\\'):
            pending = (pending[0], pending[1].rstrip()[:-1])
            continue

        if pending[1].strip():
            code.append(pending)

        pending = None

    if pending is not None and pending[1].strip():
        code.append(pending)

    return keep, code, words


# A line of shell or CMake split at its comment: a `#` outside quotes,
# starting the line or after a blank (`$#` and `${#x}` are not one).
# CMake has no single quotes.
def _split_comment(line: str, lang: str) -> Tuple[str, str]:

    quotes = '"' if lang == CMAKE else '"\''
    quote = None
    i = 0

    while i < len(line):

        c = line[i]

        if c == '\\' and quote != "'":
            i += 2
            continue

        if quote:
            quote = None if c == quote else quote
        elif c in quotes:
            quote = c
        elif c == '#' and (i == 0 or line[i - 1] in ' \t'):
            return line[:i], line[i + 1:]

        i += 1

    return line, ''


def _squeeze(line: str) -> str:

    out = []
    quote = None

    for c in line.strip():

        if quote:
            out.append(c)

            if c == quote:
                quote = None

            continue

        if c in '"\'':
            quote = c

        if c == ' ' and out and out[-1] == ' ':
            continue

        out.append(c)

    return ''.join(out)


# Python: the same syntax tree (docstrings compared as inspect.cleandoc
# makes them, since their lines move), and the same comments, but for
# the `bad-indentation` pylint pragmas the conversion drops.
def verify_python(old: str, new: str) -> Optional[str]:

    try:
        new_tree = ast.parse(new)
    except SyntaxError as e:
        return f'line {e.lineno}: no longer parses: {e.msg}'

    if _py_dump(ast.parse(old)) != _py_dump(new_tree):
        return 'the syntax tree changed'

    a = _py_comments(old)
    b = _py_comments(new)

    for (la, wa), (lb, wb) in zip(a, b):
        if wa != wb:
            return (f'line {la} (now {lb}): comment '
                    f'{" ".join(wa)[:60]!r} changed')

    if len(a) != len(b):
        return 'a comment was added or removed'

    return None


def _py_dump(tree) -> str:

    for node in ast.walk(tree):

        body = getattr(node, 'body', None)

        if not isinstance(body, list) or not body:
            continue

        if python.is_docstring(body[0]):
            body[0].value.value = inspect.cleandoc(body[0].value.value)

    return ast.dump(tree)


def _py_comments(text: str):

    out = []
    toks = tokenize.generate_tokens(io.StringIO(text).readline)

    for tok in toks:

        if tok.type != tokenize.COMMENT:
            continue

        words = tuple(_unpragma(tok.string[1:]).split())
        alone = not tok.line[:tok.start[1]].strip()

        # A comment line continuing the comment of the line before is
        # one comment with it (a reflowed comment keeps its words).
        if words and alone and out and out[-1][2] == tok.start[0] - 1:
            out[-1] = (out[-1][0], out[-1][1] + words, tok.start[0])
        elif words:
            out.append((tok.start[0], words, tok.start[0]))

    return [ (line, words) for line, words, _ in out ]


def _unpragma(text: str) -> str:

    m = re.match(r'\s*pylint:\s*disable=(.*)$', text)

    if not m:
        return text

    names = [ n.strip() for n in m.group(1).split(',') ]
    names = [ n for n in names if n and n != 'bad-indentation' ]
    return 'pylint: disable=' + ', '.join(names) if names else ''
