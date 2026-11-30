# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-module-docstring
# pylint: disable=missing-function-docstring

# The code samples of a Markdown document: each fenced block that names
# its language is converted as a file of that language would be. A block
# that names none (a directory tree, a transcript) is left as it is and
# reported when it is indented at all, to be judged by hand.

import re
import tokenize

from typing import List, Tuple

from .langs import C, ASM, PYTHON, SHELL, CMAKE

_FENCE = re.compile(r'^(\s*)(```+|~~~+)\s*([\w+-]*)')

_AT_NEW = 'at the new width'

_LANGS = {
    'c': C,
    'h': C,
    'cpp': C,
    'c++': C,
    'python': PYTHON,
    'py': PYTHON,
    'sh': SHELL,
    'bash': SHELL,
    'shell': SHELL,
    'cmake': CMAKE,
    'asm': ASM,
    'gas': ASM,
}


# (the converted text, warnings), the warnings naming the line of the
# document.
def convert(text: str, old: int, new: int):

    lines = text.split('\n')
    out: List[str] = []
    warnings: List[Tuple[int, str]] = []
    i = 0

    while i < len(lines):

        m = _FENCE.match(lines[i])

        if not m:
            out.append(lines[i])
            i += 1
            continue

        end = _closing(lines, i, m.group(2))
        body = lines[i + 1:end]
        lang = _LANGS.get(m.group(3).lower())
        out.append(lines[i])

        # A block inside a list item carries the item's indent: the code
        # starts past it.
        pad = m.group(1)
        inner = [ ln[len(pad):] if ln.startswith(pad) else ln for ln in body ]

        converted = None

        if lang is not None and body:
            converted = _convert_sample(inner, lang, old, new)

        if converted not in (None, _AT_NEW):
            sample, warns = converted
            out += [ (pad + ln if ln else ln) for ln in sample.split('\n') ]
            warnings += [ (i + 1 + line, msg) for line, msg in warns ]

        elif converted == _AT_NEW:
            out += body

        elif lang is not None and body:
            out += body
            warnings.append((i + 1, f'{lang} sample that does not parse: '
                                    'check by hand'))

        else:
            out += body

            if any(ln.startswith(' ') and ln.strip() for ln in body):
                tag = m.group(3) or 'no language'
                warnings.append((i + 1, 'indented block '
                                        f'({tag}): check by hand'))

        if end < len(lines):
            out.append(lines[end])

        i = end + 1

    return '\n'.join(out), warnings


# The document cut at its fences: (language or None, the lines without
# the list indent of a fenced block), prose and fences coming as None.
def segments(text: str):

    lines = text.split('\n')
    i = 0

    while i < len(lines):

        m = _FENCE.match(lines[i])

        if not m:
            yield None, [lines[i]]
            i += 1
            continue

        end = _closing(lines, i, m.group(2))
        pad = m.group(1)
        body = [ ln[len(pad):] if ln.startswith(pad) else ln
                 for ln in lines[i + 1:end] ]

        yield None, [lines[i]]
        yield _LANGS.get(m.group(3).lower()), body

        if end < len(lines):
            yield None, [lines[end]]

        i = end + 1


# A sample that is not real code (pseudo-code under a Python fence) is
# left for a person: None. One already at `new` is left alone: _AT_NEW.
def _convert_sample(lines: List[str], lang: str, old: int, new: int):

    from .dispatch import convert_text  # pylint: disable=import-outside-toplevel
    from .script import OtherWidth      # pylint: disable=import-outside-toplevel

    # An excerpt from inside a function starts indented: converted without
    # that offset (Python would not parse it), then given it back rescaled.
    leads = [ len(ln) - len(ln.lstrip(' ')) for ln in lines if ln.strip() ]
    offset = min(leads) if leads else 0
    rest = [ ln[offset:] for ln in lines ]

    if _written_at(rest, new, old):
        return _AT_NEW

    try:
        text, warnings = convert_text('\n'.join(rest), lang, old, new)
    except (SyntaxError, tokenize.TokenError, OtherWidth):
        return None

    pad = ' ' * (offset // old * new if offset % old == 0 else offset)
    text = '\n'.join(pad + ln if ln.strip() else ln for ln in text.split('\n'))
    return text, warnings


# Whether a sample is written at width `new`, not `old`: it has indents
# only `new` explains (4 and 8, not 12, which 3 explains too), and none
# only `old` does. Alignment, at any column, is no evidence either way.
def _written_at(lines: List[str], new: int, old: int) -> bool:

    leads = [ len(ln) - len(ln.lstrip(' ')) for ln in lines if ln.strip() ]
    mine = [ n for n in leads if n and n % old == 0 and n % new ]
    theirs = [ n for n in leads if n and n % new == 0 and n % old ]
    return bool(theirs) and not mine


def _closing(lines: List[str], start: int, fence: str) -> int:

    for k in range(start + 1, len(lines)):
        if lines[k].lstrip().startswith(fence):
            return k

    return len(lines)
