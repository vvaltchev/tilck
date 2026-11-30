# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-module-docstring
# pylint: disable=missing-class-docstring, missing-function-docstring
# pylint: disable=broad-except

from pathlib import Path
from typing import List

import clang.cindex
from clang.cindex import CursorKind

from .base import (
    Rule,
    Diagnostic,
    Fix,
    CheckContext,
    SEVERITY_WARNING,
    SCORE_STRONG_PREF,
)
from ..libclang import kind_of


class BlankLineAfterDeclBlock(Rule):

    id = 'blank_line_after_decl_block'
    description = (
        'Blank line required after the declaration block at the top '
        'of a FUNCTION BODY whose total statement count exceeds '
        'SMALL_BODY_THRESHOLD. Tiny bodies (<= 3 statements) are tight '
        'operations -- a blank line in them would be uglier than the '
        'absence of one. Does NOT apply to control-flow bodies '
        '(if/for/while), sub-blocks, or compiler-generated compound '
        'statements from GCC statement-expression macros like '
        '`MAX(({ ... }))`. Q18 hard rule.'
    )
    # Function bodies with at most this many statements skip the
    # rule entirely. A 2-statement body (`decl + use`) or 3-statement
    # body (`decl + use + return`) is conceptually one operation that
    # ballooned to multiple lines for line-fit; the section break
    # the rule enforces does not apply.
    SMALL_BODY_THRESHOLD = 3
    layers = 'S+R'
    needs_tu = True
    severity = SEVERITY_WARNING
    default_score = SCORE_STRONG_PREF

    def check(self, ctx: CheckContext) -> List[Diagnostic]:

        if ctx.tu is None:
            return []

        out = []
        seen = set()
        main_file = str(Path(str(ctx.file_path)).resolve())

        # Walk the AST while tracking each cursor's IMMEDIATE parent
        # kind so we can scope the rule to function bodies only.
        # `walk_preorder` loses parent context -- a manual stack walk
        # is the clean fix.
        stack = [(ctx.tu.cursor, None)]

        while stack:

            cur, parent_kind = stack.pop()

            # Push children with `cur` as their parent. We do this
            # before the rule check so a `continue` inside the rule
            # body doesn't skip the recursion.
            for ch in cur.get_children():
                stack.append((ch, kind_of(cur)))

            if kind_of(cur) != CursorKind.COMPOUND_STMT:
                continue

            # Apply ONLY to function bodies. Control-flow bodies
            # (IF_STMT / FOR_STMT / WHILE_STMT / DO_STMT / SWITCH_STMT
            # / CASE_STMT / DEFAULT_STMT) and sub-blocks (parent is
            # itself COMPOUND_STMT) are tight operations where a
            # blank line between the decl and its uses is unwanted.
            # GCC statement-expression bodies (`({ ... })`) have a
            # STMT_EXPR parent and are also skipped -- the inner
            # compound stmt's locations are pinned to the macro
            # call site and would trigger spurious reports.
            if parent_kind != CursorKind.FUNCTION_DECL:
                continue

            cursor = cur
            loc = cursor.location

            if loc.file is None:
                continue

            try:

                if str(Path(str(loc.file)).resolve()) != main_file:
                    continue

            except Exception:
                continue

            children = list(cur.get_children())

            if len(children) < 2:
                continue  # not enough children for a decl-then-code pattern

            if len(children) <= self.SMALL_BODY_THRESHOLD:
                continue  # tiny function body -- tight operation, skip

            # Only the LEADING run of DECL_STMTs counts as "the
            # declaration block." A decl that appears mid-block (after a
            # non-declaration statement) is a separate concern handled by
            # non_const_locals_top_of_block, NOT this rule.
            leading_decl_count = 0

            for ch in children:

                if kind_of(ch) == CursorKind.DECL_STMT:
                    leading_decl_count += 1
                else:
                    break

            if leading_decl_count == 0:
                continue  # no decl block at the start of this scope

            if leading_decl_count == 1:
                continue  # single decl is not a "block"; blank line is noise

            if leading_decl_count == len(children):
                continue  # all decls, no non-decl to follow

            last_decl = children[leading_decl_count - 1]
            first_non_decl = children[leading_decl_count]

            last_decl_line = last_decl.extent.end.line
            first_non_decl_line = first_non_decl.location.line

            # We expect a blank line between them. That means
            # first_non_decl_line >= last_decl_line + 2.

            if first_non_decl_line >= last_decl_line + 2:
                continue  # at least one blank line present

            key = (last_decl_line, first_non_decl_line)

            if key in seen:
                continue

            seen.add(key)

            last_decl_text = ctx.lines[last_decl_line - 1] \
                if last_decl_line - 1 < len(ctx.lines) else ''
            first_code_text = ctx.lines[first_non_decl_line - 1] \
                if first_non_decl_line - 1 < len(ctx.lines) else ''

            out.append(Diagnostic(
                file=str(ctx.file_path),
                line=first_non_decl_line,
                col=1,
                end_line=first_non_decl_line,
                end_col=len(first_code_text) + 1,
                rule=self.id,
                severity=self.severity,
                message=('blank line required between the declaration '
                         f'block (last decl at line {last_decl_line}) '
                         'and the first non-declaration statement'),
                snippet=first_code_text.strip(),
                fixes=[Fix(
                    last_decl_line,
                    first_non_decl_line,
                    [last_decl_text, '', first_code_text],
                    'insert blank line',
                )],
            ))

        return out


RULE = BlankLineAfterDeclBlock()
