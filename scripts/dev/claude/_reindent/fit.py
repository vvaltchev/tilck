# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-module-docstring
# pylint: disable=missing-function-docstring

# Brings the comment lines a conversion pushed past 80 columns back
# under it, changing as few lines as it can: the words past the limit
# move to the start of the next line of the same paragraph, which may
# push its own last words further, or, when the paragraph ends there,
# onto a new line with the same prefix. Only prose moves: a comment
# after code on its line, a line with no space to break at, a line of
# a list or a drawing that the next line does not continue, stay, and
# are left for a person.

import re

from typing import List, Optional, Tuple

from .langs import C, ASM, LD, PYTHON, SHELL, CMAKE

MAX_COLS = 80

# The prefix of a comment line on its own and its text: ` * text`,
# `/* text`, `// text`, `# text`.
_C_LINE = re.compile(r'^(\s*(?:/\*+|\*|//+)\s*)(\S.*)$')
_HASH_LINE = re.compile(r'^(\s*#+\s*)(\S.*)$')

_DIRECTIVE = re.compile(
    r'#\s*(include|define|undef|if|ifdef|ifndef|elif|else|endif|error|'
    r'warning|pragma|line)\b'
)

# A line that starts a list item, or is not prose: it never takes words
# from the line above.
_NOT_PROSE = re.compile(r'^([-*+]\s|\d+[.)]\s|[A-Z_]+:\s*$|\||\\)')


def fit_text(text: str, lang: str) -> Tuple[str, List[int]]:

    lines = text.split('\n')
    i = 0

    while i < len(lines):

        if len(lines[i]) <= MAX_COLS or not _comment_line(lines, i, lang):
            i += 1
            continue

        _break_line(lines, i, _HASH_LINE if _hash_comment(lines[i], lang)
                              else _C_LINE)
        i += 1

    left = [ k + 1 for k, ln in enumerate(lines) if len(ln) > MAX_COLS ]
    return '\n'.join(lines), left


# Whether line `i` is a comment on a line of its own (C: inside a block
# comment or a `//` run; the others: a `#` line), and not code.
def _comment_line(lines: List[str], i: int, lang: str) -> bool:

    body = lines[i].lstrip()

    if _hash_comment(lines[i], lang):
        return True

    if lang in (C, ASM, LD):

        if body.startswith('//') or body.startswith('/*'):
            return '*/' not in body or body.rstrip().endswith('*/')

        return body.startswith('*') and _inside_block_comment(lines, i)

    return False


# Whether a line is a `#` comment: in Python, shell and CMake every `#`
# line but a shebang; in assembly (GAS on x86) one that is not a
# preprocessor directive.
def _hash_comment(line: str, lang: str) -> bool:

    body = line.lstrip()

    if lang in (PYTHON, SHELL, CMAKE):
        return body.startswith('#') and not body.startswith('#!')

    if lang == ASM and body.startswith('#'):
        return not _DIRECTIVE.match(body)

    return False


def _inside_block_comment(lines: List[str], i: int) -> bool:

    for k in range(i - 1, -1, -1):

        t = lines[k]

        if '*/' in t:
            return False

        if '/*' in t:
            return True

        if not t.lstrip().startswith('*'):
            return False

    return False


def _break_line(lines: List[str], i: int, pattern):

    while len(lines[i]) > MAX_COLS:

        m = pattern.match(lines[i])

        if not m:
            return

        prefix, body = m.group(1), m.group(2)
        cut = _cut_point(lines[i], len(prefix))

        if cut is None:
            return

        head = lines[i][:cut].rstrip()
        moved = lines[i][cut:].strip()
        nxt = _continuation(lines, i, prefix, body)

        lines[i] = head

        if nxt is not None:
            lines[nxt] = _join(lines[nxt], moved)
            i = nxt
            continue

        # A new last line of one word reads as an orphan: it takes one
        # more from the line above, when that one keeps two.
        head_words = head[len(prefix):].split()

        if ' ' not in moved and len(head_words) > 2:
            word = head_words[-1]
            head = head[:head.rindex(word)].rstrip()
            moved = word + ' ' + moved

        lines[i] = head
        lines.insert(i + 1, _hang(prefix, body) + moved)
        i += 1


# Where to break a line: before the first word that ends past the
# limit, keeping at least one word after the prefix; None if there is
# no such place.
def _cut_point(line: str, start: int) -> Optional[int]:

    cut = None

    for m in re.finditer(r' +', line):

        if m.start() <= start:
            continue

        if m.start() > MAX_COLS:
            break

        cut = m.end()

    return cut


# The next line, when it goes on with the same paragraph: same prefix,
# its text starting where this line's does, prose, and not the end of
# the comment alone. A paragraph ending in `*/` takes the words before
# its `*/`.
def _continuation(lines, i: int, prefix: str, body: str) -> Optional[int]:

    if i + 1 >= len(lines):
        return None

    nxt = lines[i + 1]
    want = _hang(prefix, body)

    if not nxt.startswith(want) or len(nxt) <= len(want):
        return None

    rest = nxt[len(want):]

    if rest[0] == ' ' or _NOT_PROSE.match(rest) or rest.startswith('*/'):
        return None

    return i + 1


# The prefix of a line continuing a paragraph: ` * ` under `/*`, the
# same for the others, and past a list item's marker.
def _hang(prefix: str, body: str) -> str:

    stripped = prefix.rstrip()

    if stripped.endswith('/*') or stripped.endswith('/**'):
        star = prefix.index('/') + 1
        prefix = ' ' * star + '* ' + ' ' * (len(prefix) - star - 2)

    m = re.match(r'([-*+]|\d+[.)])\s+', body)

    if m and not prefix.rstrip().endswith(('/*', '/**')):
        return prefix + ' ' * m.end()

    return prefix


def _join(line: str, words: str) -> str:

    m = _C_LINE.match(line) or _HASH_LINE.match(line)
    prefix = m.group(1)
    return prefix + words + ' ' + line[len(prefix):]
