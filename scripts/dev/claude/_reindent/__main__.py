# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-module-docstring
# pylint: disable=missing-function-docstring

import argparse
import subprocess
import sys

from pathlib import Path

from _style_check.config import resolve_config

from . import check
from . import fit
from . import script
from . import verify
from . import widths
from .dispatch import convert_text
from .langs import language_of


def cmd_convert(args) -> int:

    rc = 0
    root = _repo_root()

    for name in args.files:

        path = Path(name)
        lang = language_of(path)

        if lang is None:
            sys.stderr.write(f'{name}: unknown language, skipped\n')
            rc = 1
            continue

        # Vendored code and test data keep their own layout.
        if resolve_config(path.resolve(), root).ignore:
            sys.stderr.write(f'{name}: ignored by .style.yml, skipped\n')
            continue

        text = path.read_text(encoding='utf-8')
        width = widths.detect(text, lang)

        if width is not None and width != args.old:
            sys.stderr.write(f'{name}: indented by {width}, not {args.old}: '
                             'skipped\n')
            continue

        try:
            out, warnings = convert_text(text, lang, args.old, args.new)
        except script.OtherWidth:
            sys.stderr.write(f'{name}: not indented by {args.old}: skipped\n')
            continue

        for line, msg in warnings:
            sys.stderr.write(f'{name}:{line}: warning: {msg}\n')

        if args.stdout:
            sys.stdout.write(out)
        elif out != text:
            path.write_text(out, encoding='utf-8')

    return rc


# Each file against its version at a revision: whitespace only.
def cmd_verify(args) -> int:

    rc = 0
    root = _repo_root()

    for name in args.files:

        path = Path(name).resolve()
        lang = language_of(path)
        rel = path.relative_to(root)

        old = subprocess.run(
            ['git', 'show', f'{args.against}:{rel}'],
            cwd=root, capture_output=True, text=True, check=False
        )

        if old.returncode != 0:
            sys.stderr.write(f'{name}: not in {args.against}\n')
            rc = 1
            continue

        err = verify.verify_text(old.stdout, path.read_text('utf-8'), lang)

        if err:
            print(f'{name}: {err}')
            rc = 1
        elif args.verbose:
            print(f'{name}: OK')

    return rc


# What each converted file still owes no checker reports.
def cmd_check(args) -> int:

    rc = 0
    root = _repo_root()

    for name in args.files:

        path = Path(name)
        lang = language_of(path)

        if lang is None or resolve_config(path.resolve(), root).ignore:
            continue

        old = None

        if args.against:
            old = _git_show(root, args.against,
                            path.resolve().relative_to(root))

        text = path.read_text('utf-8')

        for line, msg in check.check_text(text, lang, args.width, old):
            print(f'{name}:{line}: {msg}')
            rc = 1

    return rc


# Comment lines past 80 columns brought back under them; what is left
# past them is listed.
def cmd_fit(args) -> int:

    rc = 0
    root = _repo_root()

    for name in args.files:

        path = Path(name)
        lang = language_of(path)

        # Vendored code and test data keep their own layout, as in convert.
        if lang is None or resolve_config(path.resolve(), root).ignore:
            continue

        text = path.read_text('utf-8')
        out, left = fit.fit_text(text, lang)

        if out != text:
            path.write_text(out, 'utf-8')

        for line in left:
            print(f'{name}:{line}: still past {fit.MAX_COLS} columns')
            rc = 1

    return rc


def _git_show(root: Path, rev: str, rel: Path):

    out = subprocess.run(
        ['git', 'show', f'{rev}:{rel}'],
        cwd=root, capture_output=True, text=True, check=False
    )
    return out.stdout if out.returncode == 0 else None


def _repo_root() -> Path:

    out = subprocess.run(
        ['git', 'rev-parse', '--show-toplevel'],
        capture_output=True, text=True, check=True
    )
    return Path(out.stdout.strip())


def main() -> int:

    ap = argparse.ArgumentParser(prog='reindent')
    sub = ap.add_subparsers(dest='cmd', required=True)

    conv = sub.add_parser('convert', help='re-indent files in place')
    conv.add_argument('files', nargs='+')
    conv.add_argument('--old', type=int, default=3, help='width before (3)')
    conv.add_argument('--new', type=int, default=4, help='width after (4)')
    conv.add_argument('--stdout', action='store_true',
                      help='print the result instead of writing the file')

    ver = sub.add_parser(
        'verify', help='prove files changed whitespace only since a revision'
    )
    ver.add_argument('files', nargs='+')
    ver.add_argument('--against', default='HEAD',
                     help='the revision to compare with (HEAD)')
    ver.add_argument('-v', '--verbose', action='store_true')

    chk = sub.add_parser(
        'check', help='what a converted file owes that no checker reports'
    )
    chk.add_argument('files', nargs='+')
    chk.add_argument('--width', type=int, default=4,
                     help='the width the files are at (4)')
    chk.add_argument('--against', default=None,
                     help='the revision before the conversion, to find the '
                          'blank-line verdicts it flipped')

    fitp = sub.add_parser(
        'fit', help='bring comment lines past 80 columns back under them'
    )
    fitp.add_argument('files', nargs='+')

    args = ap.parse_args()

    if args.cmd == 'fit':
        return cmd_fit(args)

    if args.cmd == 'convert':
        return cmd_convert(args)

    if args.cmd == 'check':
        return cmd_check(args)

    return cmd_verify(args)


sys.exit(main())
