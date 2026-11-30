# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-module-docstring
# pylint: disable=missing-class-docstring, missing-function-docstring

# Comments in Python (docs/plans/python-style.md 3.4): a prose comment is
# `# text`; an inline one sits one space after its code, or in the column
# the inline comments of its neighbouring lines share. Neither rule judges
# what only looks like a comment: an annotation using the comment mechanism
# (`#pylint: disable=...`) or commented-out code (`#raw_print(x)`).

import ast
import re
import tokenize

from collections import Counter

from .base import CheckContext, SEVERITY_WARNING, SCORE_SOFT
from .py_common import EditRule

_ANNOTATION = re.compile(
    r'^#\s*(pylint|type|noqa|fmt|isort|mypy|pyright|pragma)\b', re.I
)

# Characters that make a comment that parses as Python look like code.
_CODE_CHARS = set('()[]=.:')


# Whether a comment's text is commented-out code rather than prose.
def _is_code(text: str) -> bool:

    body = text[1:].strip()

    if not body or not _CODE_CHARS & set(body):
        return False

    try:
        ast.parse(body)
    except SyntaxError:
        return False

    return True


def _is_prose(text: str) -> bool:
    return not _ANNOTATION.match(text) and not _is_code(text)


class PyCommentForm(EditRule):

    id = 'py_comment_form'
    description = (
        'A prose comment is written `# text`, one space after the `#`. A lone '
        '`#`, a `####...` rule line, an annotation (`#pylint: ...`) and '
        'commented-out code (`#raw_print(x)`) keep their form'
    )
    severity = SEVERITY_WARNING
    default_score = SCORE_SOFT

    def sites(self, ctx: CheckContext, py):

        for t in py.tokens:

            if t.type != tokenize.COMMENT:
                continue

            text = t.string
            line, col = t.start

            if line == 1 and text.startswith('#!'):
                continue

            if text.rstrip('#') == '' or text[1:2] in (' ', '#', '!'):
                continue

            if not _is_prose(text):
                continue

            yield (line, col + 1, 'write `# text`, a space after the `#`',
                   [(line, col + 1, col + 1, ' ')])


class PyInlineComment(EditRule):

    id = 'py_inline_comment'
    description = (
        'An inline comment sits one space after its code (`x = 1 # why`), '
        'not PEP 8\'s two; the inline comments of adjacent lines may share a '
        'column instead, and then all of them do'
    )
    severity = SEVERITY_WARNING
    default_score = SCORE_SOFT

    def sites(self, ctx: CheckContext, py):

        # (line, `#` column, end of the code before it) of each inline prose
        # comment, grouped by runs of adjacent lines. A comment alone on its
        # line, in the column of the inline comment above it, continues that
        # comment: it joins the run, with no code before it (-1).
        runs = []

        for i, t in enumerate(py.tokens):

            if t.type != tokenize.COMMENT or not _is_prose(t.string):
                continue

            line, col = t.start
            prev = py.prev_code(i)
            inline = prev >= 0 and py.tokens[prev].end[0] == line
            after = runs and runs[-1][-1][0] == line - 1

            if inline:
                item = (line, col, py.tokens[prev].end[1])
            elif after and runs[-1][-1][1] == col:
                item = (line, col, -1)
            else:
                continue

            if after:
                runs[-1].append(item)
            else:
                runs.append([item])

        for run in runs:
            yield from _run_sites(run)


def _run_sites(run):

    # A column: two lines or more share a `#` column, padded to reach it,
    # or a comment continues on the next line in its column.
    cols = Counter(col for _, col, _ in run)
    common, count = cols.most_common(1)[0]
    padded = any(col - end > 1 for _, col, end in run if col == common)
    continued = any(end < 0 for _, _, end in run)

    if not continued and (count < 2 or not padded):
        want = { line: end + 1 for line, _, end in run }
        why = 'one space between the code and its comment'
    else:
        target = max(common, max(end + 1 for _, _, end in run))
        want = { line: target for line, _, _ in run }
        why = f"adjacent inline comments share a column ({target + 1})"

    for line, col, end in run:

        if col == want[line]:
            continue

        start = max(end, 0)
        edit = (line, start, col, ' ' * (want[line] - start))
        yield (line, col + 1, why, [edit])


FORM = PyCommentForm()
INLINE = PyInlineComment()
