#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=unused-wildcard-import, wildcard-import
# pylint: disable=missing-function-docstring, missing-class-docstring
# pylint: disable=invalid-name, broad-except

import os
import sys
import signal
import argparse
import dataclasses
import subprocess

from pathlib import Path

from . import parser as _parser_mod
from . import configs as _configs
from . import pyctx as _pyctx
from .languages import language_of, C as LANG_C, PYTHON as LANG_PYTHON
from . import reporter
from . import extents
from . import tokens as _tokens_mod
from . import aggregator as _agg
from . import config as _config
from .rules import ALL_RULES, RULES_BY_ID
from .rules.base import (
    CheckContext, Diagnostic, detect_multi_include, detect_c_dot_h,
    SCORE_HARD_RULE, SCORE_SOFT,
)


def collect_files(args, repo_root: Path) -> list:

    files = []
    root = repo_root if repo_root is not None else Path.cwd()

    for f in args.files:

        p = Path(f)

        if not p.is_absolute():
            p = root / f

        files.append(p)

    if args.since:

        try:

            out = subprocess.check_output(
                ['git', 'diff', '--name-only', args.since, 'HEAD'],
                cwd=str(root),
                stderr=subprocess.DEVNULL,
                text=True
            )

        except subprocess.CalledProcessError:
            out = ''

        for line in out.split('\n'):

            line = line.strip()

            if not line:
                continue

            p = root / line

            if p.exists() and language_of(p):
                files.append(p)

    if args.all:

        try:

            out = subprocess.check_output(
                ['git', 'ls-files'],
                cwd=str(root),
                stderr=subprocess.DEVNULL,
                text=True
            )

        except subprocess.CalledProcessError:
            out = ''

        # The tool's own bad-fixture directory contains intentionally
        # broken code -- it would generate spurious diagnostics in a
        # corpus sweep. Exclude it. This is the tool ignoring its own
        # test data, not the tool taking a stance on the codebase.
        own_fixtures = str(
            Path(__file__).resolve().parent / 'tests' / 'fixtures'
        )

        for line in out.split('\n'):

            line = line.strip()

            if not line:
                continue

            p = root / line

            if not p.exists():
                continue

            if str(p.resolve()).startswith(own_fixtures):
                continue

            if not language_of(p):
                continue

            files.append(p)

    return files


def build_context(file_path: Path,
                  need_comments: bool,
                  indent: int = 4) -> CheckContext:
    """The file's text-level context. Its parses, if a rule needs them,
    come from the Parser: see tu_contexts()."""

    source_bytes = file_path.read_bytes()

    try:
        source_text = source_bytes.decode('utf-8')
    except UnicodeDecodeError:
        source_text = source_bytes.decode('latin-1')

    lines = source_text.split('\n')

    lang = language_of(file_path) or LANG_C
    is_header = file_path.suffix == '.h'
    is_cpp = file_path.suffix in ('.cpp', '.hpp', '.cc')

    ctx = CheckContext(
        file_path=file_path,
        source_bytes=source_bytes,
        source_text=source_text,
        lines=lines,
        is_header=is_header,
        is_cpp=is_cpp,
        indent=indent,
        is_c_dot_h=detect_c_dot_h(file_path),
        is_multi_include=detect_multi_include(lines),
        language=lang,
    )

    if lang == LANG_PYTHON:
        ctx.py = _pyctx.build(source_text)

    if need_comments:
        ctx.comments = _tokens_mod.scan_comments(source_text)

    return ctx


def tu_contexts(ctx: CheckContext, fparses) -> list:
    """One context per parse of the file. A file can need several
    parses to cover all of its #if branches (see parser.py); a rule
    that reads the syntax tree runs once on each."""

    if fparses is None or not fparses.parses:
        return [ctx]

    return [
        dataclasses.replace(
            ctx,
            tu=p.tu,
            extents=extents.walk_main_file(p.tu, ctx.file_path),
        )
        for p in fparses.parses
    ]


def parse_diagnostics(file_path: Path, fparses) -> list:
    """The parse's problems as diagnostics of the pseudo-rule `parse`:
    an error one fails the file, like a hard rule."""

    if fparses is None:
        return []

    out = []

    for p in fparses.problems:

        line = max(1, p.line)
        error = p.severity == _parser_mod.ERROR
        where = f" ({'; '.join(p.where)})" if p.where else ''

        out.append(Diagnostic(
            file=str(file_path),
            line=line,
            col=1,
            end_line=line,
            end_col=1,
            rule='parse',
            severity='error' if error else 'warning',
            message=f'[{p.kind}] {p.message}{where}',
            score=SCORE_HARD_RULE if error else SCORE_SOFT,
        ))

    return out


def python_parse(ctx: CheckContext):
    """A Python file's parse, as a FileParses: Python's own parser needs
    no build, so a file it rejects is the only possible problem."""

    fp = _parser_mod.FileParses(str(ctx.file_path))

    if ctx.py.error:
        fp.add('syntax_error', _parser_mod.ERROR, ctx.py.error_line,
               f'Python cannot parse it: {ctx.py.error}')

    return fp


def make_parser(args, repo_root):
    """The Parser over the configurations named by --build-dir, or, by
    default, over every build tree of the checkout."""

    dirs = args.build_dir

    if not dirs and repo_root is not None:
        dirs = [str(d) for d in _configs.discover(repo_root)]

    if not dirs:
        raise _configs.ConfigError(
            'no build tree with a compile DB: build Tilck first '
            '(./scripts/cmake_run && make), or pass --build-dir'
        )

    cfgs = [_configs.resolve_config(d, repo_root) for d in dirs]
    return _parser_mod.Parser(
        cfgs, _parser_mod.project_predicate(repo_root, cfgs)
    )


def filter_rules(rules_list, args) -> list:

    selected = list(rules_list)

    wanted = _split_rule_args(args.rule)
    banned = _split_rule_args(args.exclude_rule)

    if wanted:
        selected = [r for r in selected if r.id in wanted]

    if banned:
        selected = [r for r in selected if r.id not in banned]

    if args.severity == 'hard':
        selected = [r for r in selected if r.severity == 'error']
    elif args.severity == 'soft':
        selected = [r for r in selected if r.severity == 'warning']

    return selected


def _indent_arg(raw: str) -> int:
    """argparse type for `--indent`: an integer in [1, 8] (inclusive).
    The number of space chars per indentation level in the code base."""

    try:
        val = int(raw)
    except ValueError:
        raise argparse.ArgumentTypeError(
            f"indent must be an integer, got {raw!r}"
        )

    if not 1 <= val <= 8:
        raise argparse.ArgumentTypeError(
            f"indent must be between 1 and 8 (got {val})"
        )

    return val


def _split_rule_args(raw_list) -> set:
    """Each element of `raw_list` can be a single rule ID or a
    comma-separated list. Flatten to a set."""

    out = set()

    for entry in raw_list:

        for piece in entry.split(','):

            piece = piece.strip()

            if piece:
                out.add(piece)

    return out


def _status_for(diags) -> str:
    """Pick the worst severity present in `diags`. Used to label each
    file's progress line: `OK` (nothing fired), `WARN` (only
    warnings), `FAIL` (at least one error)."""

    if not diags:
        return 'OK'

    if any(d.severity == 'error' for d in diags):
        return 'FAIL'

    return 'WARN'


# Padded so all labels align in a column of width 4.
_STATUS_LABEL = {
    'OK':   ' OK ',
    'WARN': 'WARN',
    'FAIL': 'FAIL',
    'SKIP': 'SKIP',
}


def _emit_status(file_display: str, status: str, color_mode: str,
                 stream) -> None:
    """Append `... [STATUS]` after a previously-printed `Checking
    <file> ` line. Color the bracketed label only -- everything else
    stays plain so terminals without color rendering still get the
    text."""

    use_color = reporter._decide_color(color_mode, stream)  # pylint: disable=protected-access

    code = {
        'OK':   reporter._GREEN,
        'WARN': reporter._YELLOW,
        'FAIL': reporter._RED,
        'SKIP': reporter._DIM + reporter._CYAN,
    }[status]

    label = f'[{_STATUS_LABEL[status]}]'

    if use_color:
        label = reporter._BOLD + code + label + reporter._RESET

    stream.write(f'... {label}\n')
    stream.flush()


def _display_path(p: Path, repo_root) -> str:
    """Show path relative to the repo root when possible -- shorter
    and clearer in --all sweeps; absolute path for files outside
    the tree."""

    if repo_root is None:
        return str(p)

    try:
        return str(p.relative_to(repo_root))
    except ValueError:
        return str(p)


def cmd_check(args) -> int:

    repo_root = _parser_mod.find_repo_root()

    files = collect_files(args, repo_root)

    files = [f for f in files if language_of(f)]

    if not files:
        sys.stderr.write(
            "error: no C, C++ or Python files to check\n"
        )
        return 1

    rules = [] if args.parse_only else filter_rules(ALL_RULES, args)

    if not rules and not args.parse_only:
        sys.stderr.write("error: no rules selected\n")
        return 1

    parser_obj = None

    has_c = any(language_of(f) == LANG_C for f in files)

    if has_c and (args.parse_only or any(r.needs_tu for r in rules)):

        try:
            parser_obj = make_parser(args, repo_root)
        except _configs.ConfigError as e:
            sys.stderr.write(f'error: {e}\n')
            return 1

    stats = _ParseStats()

    fmt = 'jsonl' if args.json else args.format

    # Per-file progress display: text format + (--all or multi-file
    # input). JSONL stays a clean stream of records.
    show_progress = (fmt == 'text') and (args.all or len(files) > 1) \
        and not args.diff

    all_diags = []
    file_lines_map = {}

    for f in files:

        check_interrupted()

        if not f.exists():
            sys.stderr.write(
                f"warning: skipping missing file {f}\n"
            )
            continue

        # Resolve `.style.yml` cascade for this file. The config can
        # disable rules, restrict to a whitelist, or mark the file
        # entirely ignored.
        file_cfg = _config.resolve_config(f, repo_root)

        if file_cfg.ignore:

            if show_progress and not args.quiet:
                sys.stdout.write(f'Checking {_display_path(f, repo_root)} ')
                sys.stdout.flush()
                _emit_status(
                    _display_path(f, repo_root),
                    'SKIP',
                    args.color,
                    sys.stdout,
                )

            continue

        applicable = [r for r in rules if r.applies_to_file(f)]
        applicable = _config.apply_to_rules(applicable, file_cfg)

        if not file_cfg.parse:
            applicable = [r for r in applicable if not r.needs_tu]
            stats.unparsed.append((f, file_cfg.no_parse_reason))

            if args.parse_only:

                if show_progress and not args.quiet:
                    sys.stdout.write(f'Checking {_display_path(f, repo_root)} ')
                    _emit_status(_display_path(f, repo_root), 'SKIP',
                                 args.color, sys.stdout)

                continue

        if not applicable and not args.parse_only:
            continue

        lang = language_of(f)
        need_tu = lang == LANG_C and file_cfg.parse and \
            (args.parse_only or any(r.needs_tu for r in applicable))
        need_cm = any(r.needs_comments for r in applicable)

        if show_progress and not args.quiet:
            sys.stdout.write(f'Checking {_display_path(f, repo_root)} ')
            sys.stdout.flush()

        fparses = None

        if need_tu and parser_obj is not None:
            fparses = parser_obj.parse_file(str(f), args.parse_only)
            stats.add(fparses)

        ctx = build_context(f, need_cm, args.indent)
        tu_ctxs = tu_contexts(ctx, fparses)

        if lang == LANG_PYTHON:
            fparses = python_parse(ctx)
            stats.add_python(fparses)

        if args.diff:
            file_lines_map[str(f)] = ctx.source_text.splitlines(True)

        file_diags = parse_diagnostics(f, fparses)

        for r in applicable:

            try:
                diags = _run_rule(r, ctx, tu_ctxs)
            except Exception as e:
                sys.stderr.write(
                    f"error: rule '{r.id}' raised on {f}: {e}\n"
                )
                continue

            # Backfill prettiness score from the rule's default if a
            # rule didn't set it explicitly per-diagnostic.
            # Gradient diagnostics keep score=0 — their impact is
            # via prettiness_cost, not the violation score.
            for d in diags:
                if d.score == 0.0 and not d.is_gradient:
                    d.score = r.default_score

            file_diags.extend(diags)

        # Apply block-scoped style_check annotations (function-level
        # disable markers).
        block_ranges = _config.scan_block_disables(ctx.lines)
        file_diags = _config.filter_block_disables(file_diags, block_ranges)

        # Build the per-function summary with ALL diagnostics (including
        # gradient) so prettiness is computed; then split for display.
        file_summary = _agg.build_file_summary(
            file_path=f,
            tus=[p.tu for p in fparses.parses] if fparses else [],
            py=ctx.py,
            lines=ctx.lines,
            diagnostics=file_diags,
        )

        # Separate gradient diagnostics: they affect prettiness but
        # are not shown as violations in the normal output unless
        # --gradient is passed.
        if args.gradient:
            visible_diags = file_diags
        else:
            visible_diags = [d for d in file_diags if not d.is_gradient]

        if show_progress:

            if args.quiet:

                # In quiet mode, only show files that have diagnostics.
                if visible_diags:
                    sys.stdout.write(f'Checking {_display_path(f, repo_root)} ')
                    sys.stdout.flush()
                    _emit_status(
                        _display_path(f, repo_root),
                        _status_for(visible_diags),
                        args.color,
                        sys.stdout,
                    )

                    reporter.emit(
                        visible_diags,
                        fmt=fmt,
                        color_mode=args.color,
                        with_total=False,
                        context_lines=args.U,
                        all_lines=ctx.lines,
                    )

                    if args.summary and file_summary.functions:
                        reporter.emit_function_summaries(
                            file_summary,
                            color_mode=args.color,
                            stream=sys.stdout,
                        )

                    sys.stdout.write('\n')

            else:

                _emit_status(
                    _display_path(f, repo_root),
                    _status_for(visible_diags),
                    args.color,
                    sys.stdout,
                )

                has_gradient = any(
                    f.prettiness < 1.0 for f in file_summary.functions
                )

                if visible_diags:

                    reporter.emit(
                        visible_diags,
                        fmt=fmt,
                        color_mode=args.color,
                        with_total=False,
                        context_lines=args.U,
                        all_lines=ctx.lines,
                    )

                if (visible_diags or has_gradient):

                    if args.summary and file_summary.functions:
                        reporter.emit_function_summaries(
                            file_summary,
                            color_mode=args.color,
                            stream=sys.stdout,
                        )

                    sys.stdout.write('\n')

        elif (visible_diags or file_diags) and not args.json \
             and not args.diff:

            # Single-file text mode: always emit diagnostics.
            reporter.emit(
                visible_diags,
                fmt=fmt,
                color_mode=args.color,
                with_total=True,
                context_lines=args.U,
                all_lines=ctx.lines,
            )

            if args.summary and file_summary.functions:
                reporter.emit_function_summaries(
                    file_summary,
                    color_mode=args.color,
                    stream=sys.stdout,
                )

            all_diags.extend(visible_diags)

            if args.diff:
                all_diags.extend(
                    d for d in file_diags
                    if d.is_gradient and d.fixes
                )

            continue

        all_diags.extend(visible_diags)

        if args.diff:
            all_diags.extend(
                d for d in file_diags
                if d.is_gradient and d.fixes
            )

    if show_progress:

        # Grand summary across all files.
        total = sum(d.score for d in all_diags)

        if total != 0.0:

            use_color = reporter._decide_color(  # pylint: disable=protected-access
                args.color, sys.stdout
            )
            line = (f'total prettiness: {total:+.1f} across {len(all_diags)} '
                    f'diagnostic(s) in {len(files)} file(s)\n')

            if use_color:
                line = reporter._BOLD + line + reporter._RESET

            sys.stdout.write(line)

    elif fmt == 'jsonl':

        # JSONL: no per-file emission happened above; flush the whole
        # collected stream now.
        reporter.emit(all_diags, fmt=fmt, color_mode=args.color)

    # Single-file text mode: per-file emit already happened in the
    # elif branch above (or no diagnostics, no emit). Nothing left
    # to print here.

    if args.diff and all_diags:
        reporter.emit_diff(
            all_diags, file_lines_map, repo_root=repo_root,
        )

    if args.parse_only and fmt == 'text':
        stats.emit(parser_obj, sys.stdout, args.verbose)

    # Style findings leave the exit status alone; a file that could not
    # be parsed means the check itself did not happen.
    return 1 if stats.failed else 0


def _run_rule(rule, ctx, tu_ctxs) -> list:
    """Run a rule on the file. One that reads the syntax tree runs on
    each parse, and what several parses report alike is kept once."""

    if not rule.needs_tu:
        return rule.check(ctx)

    out = []
    seen = set()

    for c in tu_ctxs:
        for d in rule.check(c):

            key = (d.rule, d.line, d.col, d.end_line, d.end_col, d.message)

            if key not in seen:
                seen.add(key)
                out.append(d)

    return out


class _ParseStats:
    """What --parse-only reports at the end of a run."""

    def __init__(self):

        self.files = 0
        self.failed = 0
        self.parses = 0
        self.py_files = 0
        self.py_failed = 0
        self.intended = 0
        self.dropped = set()
        self.asm_only = []         # (path, region)
        self.dead = []             # (path, region)
        self.unparsed = []         # (path, why): not parsed by design

    def add(self, fp):

        self.files += 1
        self.failed += fp.failed
        self.parses += len(fp.parses)
        self.intended += len(fp.intended)
        self.dropped |= fp.dropped
        self.asm_only += [(fp.path, r) for r in fp.asm_only]
        self.dead += [(fp.path, r) for r in fp.dead]

    def add_python(self, fp):

        self.py_files += 1
        self.py_failed += fp.failed
        self.failed += fp.failed

    def emit(self, parser_obj, out, verbose):

        dead_code = [(p, r) for p, r in self.dead if r.code]

        if parser_obj is not None:
            cfgs = ', '.join(c.name for c in parser_obj.configs)
        else:
            cfgs = 'none (no C or C++ file to parse)'

        out.write('\n')
        out.write(f'configurations: {cfgs}\n')
        out.write(f'parsed {self.files} C/C++ file(s) with {self.parses} '
                  f'parse(s): {self.failed - self.py_failed} failed\n')
        out.write(f'parsed {self.py_files} Python '
                  f'file(s): {self.py_failed} failed\n')
        out.write(
            'branches where libclang differs from the compiler, as '
            f'expected (compiler-specific or on CLANGD): {self.intended}\n'
        )

        if self.dropped:
            out.write('compiler flags libclang does not know (dropped): '
                      f"{' '.join(sorted(self.dropped))}\n")

        reasons = {}

        for _, why in self.unparsed:
            reasons[why] = reasons.get(why, 0) + 1

        details = ''.join(f'\n   {n} -- {why}'
                          for why, n in sorted(reasons.items()))

        out.write(f'not parsed by design: {len(self.unparsed)} file(s)'
                  f'{details}\n')
        out.write(
            f'branches only assembly files compile: {len(self.asm_only)}\n'
        )
        hint = '' if verbose else ' -- list them with -v'
        out.write(
            f'branches no configuration compiles: {len(self.dead)} '
            f'({len(dead_code)} with code){hint}\n'
        )

        if verbose:
            for p, r in self.dead:
                short = _parser_mod._short(p) # pylint: disable=protected-access
                conds = ' '.join(r.conditions)
                code = '' if r.code else ' (no code)'
                out.write(f'   {short}:{r.id}: {conds}{code}\n')


def _severity_tag(r) -> str:
    """Short label used in `list-rules`: HARD for error-severity
    rules (defects), SOFT for warning-severity prettiness rules."""

    return 'HARD' if r.severity == 'error' else 'SOFT'


def _tier_of(r) -> str:

    if r.severity == 'error':
        return 'HARD'

    s = r.default_score

    if s <= -3.0:
        return 'STRONG'

    if s <= -1.0:
        return 'MEDIUM'

    if s <= -0.4:
        return 'SOFT'

    return 'NUDGE'


_TIER_ORDER = ['HARD', 'STRONG', 'MEDIUM', 'SOFT', 'NUDGE']
_TIER_LABEL = {
    'HARD':   'HARD   (defects)',
    'STRONG': 'STRONG (-3.0, strong prefs)',
    'MEDIUM': 'MEDIUM (-1.5, conventions)',
    'SOFT':   'SOFT   (-0.5, mild prefs)',
    'NUDGE':  'NUDGE  (-0.2, low-threshold)',
}


def cmd_list_rules(args) -> int:  # pylint: disable=unused-argument

    buckets = {t: [] for t in _TIER_ORDER}

    for r in ALL_RULES:
        buckets[_tier_of(r)].append(r)

    for t in _TIER_ORDER:

        if not buckets[t]:
            continue

        sys.stdout.write(f'\n=== {_TIER_LABEL[t]} -- '
                         f'{len(buckets[t])} rule(s) ===\n')

        for r in buckets[t]:
            desc = r.description.split('\n')[0]

            if len(desc) > 70:
                desc = desc[:67] + '...'

            sys.stdout.write(
                f"  {r.id:45} [{r.layers}] (score "
                f"{r.default_score:+.1f}) {desc}\n"
            )

    sys.stdout.write('\n')
    return 0


def cmd_explain(args) -> int:

    r = RULES_BY_ID.get(args.rule_id)

    if r is None:
        sys.stderr.write(f"error: no such rule: {args.rule_id}\n")
        return 1

    sys.stdout.write(f"rule:      {r.id}\n")
    sys.stdout.write(f"class:     {_severity_tag(r)} ({r.severity} severity)\n")
    sys.stdout.write(
        f"score:     {r.default_score:+.1f} (default per-diagnostic "
        "prettiness penalty)\n"
    )
    sys.stdout.write(f"layers:    {r.layers}\n")
    sys.stdout.write("\n")
    sys.stdout.write(r.explain())
    sys.stdout.write("\n")

    return 0


# Directory containing the `_style_check` package -- which is also
# `scripts/dev/claude/`. We anchor coverage HTML output here.
_PACKAGE_PARENT = Path(__file__).resolve().parent.parent

# Test modules the `test` sub-command runs: the rules, and the parsing
# they stand on.
_TEST_MODULES = (
    '_style_check.tests.test_rules',
    '_style_check.tests.test_parsing',
    '_style_check.tests.test_py_rules',
)

# Coverage HTML output goes to `scripts/dev/claude/htmlcov/`.
_HTMLCOV_DIR = _PACKAGE_PARENT / 'htmlcov'


def _run_tests_plain(verbose: bool, failfast: bool) -> int:

    cmd = [sys.executable, '-m', 'unittest']

    if verbose:
        cmd.append('-v')

    if failfast:
        cmd.append('-f')

    cmd.extend(_TEST_MODULES)

    env = os.environ.copy()
    env['PYTHONPATH'] = str(_PACKAGE_PARENT)

    return subprocess.run(cmd, cwd=str(_PACKAGE_PARENT), env=env,
                          check=False).returncode


def _run_tests_with_coverage(verbose: bool, failfast: bool) -> int:

    # Require coverage to be importable -- give a clear hint if missing.
    try:
        import coverage as _cov  # noqa: F401  pylint: disable=import-outside-toplevel,unused-import
    except ImportError:
        sys.stderr.write(
            "error: --coverage requires the `coverage` package.\n"
            "Install with:  pip3 install --user coverage\n"
            "(on Debian/PEP-668 systems add --break-system-packages)\n"
        )
        return 2

    env = os.environ.copy()
    env['PYTHONPATH'] = str(_PACKAGE_PARENT)

    # 1) Run tests under coverage. Scope to `_style_check.rules` --
    # that is the meaningful code that synthetic fixtures exercise.
    # The rest of the package (CLI dispatcher, parser wrapper, raw-
    # text helpers) is covered implicitly by every rule invocation
    # that uses it, but the headline number tracks rule coverage.
    run_cmd = [
        sys.executable, '-m', 'coverage', 'run',
        '--source=_style_check.rules',
        '-m', 'unittest'
    ]

    if verbose:
        run_cmd.append('-v')

    if failfast:
        run_cmd.append('-f')

    run_cmd.extend(_TEST_MODULES)

    rc = subprocess.run(run_cmd, cwd=str(_PACKAGE_PARENT), env=env,
                        check=False).returncode

    if rc != 0:
        sys.stderr.write(
            "error: tests failed -- HTML coverage report not generated\n"
        )
        return rc

    # 2) Emit text summary to stdout.
    subprocess.run(
        [sys.executable, '-m', 'coverage', 'report'],
        cwd=str(_PACKAGE_PARENT), env=env, check=False
    )

    # 3) Generate HTML report into scripts/dev/claude/htmlcov/.
    subprocess.run(
        [sys.executable, '-m', 'coverage', 'html',
         '-d', str(_HTMLCOV_DIR)],
        cwd=str(_PACKAGE_PARENT), env=env, check=False
    )

    sys.stdout.write(
        f"\nHTML coverage report: {_HTMLCOV_DIR}/index.html\n"
    )
    return 0


def cmd_test(args) -> int:

    if args.coverage:
        return _run_tests_with_coverage(args.verbose, args.failfast)

    return _run_tests_plain(args.verbose, args.failfast)


_DESCRIPTION = (
    'Tilck coding-style checker for C (libclang + raw text) and\n'
    'Python (tokenize + ast).\n\n'
    'Reports formatting violations as machine-readable JSONL or\n'
    'human-readable text. Rules are derived from CLAUDE.md +\n'
    'docs/contributing.md + the empirical kernel/userspace corpus,\n'
    'and the Python ones from the author\'s own Python\n'
    '(docs/plans/python-style.md).\n\n'
    'Sub-commands:\n'
    '  check       Check files for style violations\n'
    '  list-rules  List every registered rule, one per line\n'
    '  explain     Print the full description of one rule\n'
    '  test        Run the unit test suite (optional --coverage)\n'
)

_EPILOG = (
    'Examples:\n'
    '  # Human-readable check of two files\n'
    '  style_check check kernel/poll.c kernel/sched.c\n\n'
    '  # JSONL output (one diag per line) for tooling consumption\n'
    '  style_check check --json kernel/poll.c\n\n'
    '  # Files changed since master\n'
    '  style_check check --since master\n\n'
    '  # Sweep every C and Python file tracked by git (defects in the\n'
    '  # source, not in the tool)\n'
    '  style_check check --all\n\n'
    '  # Run a single rule across selected files\n'
    '  style_check check --rule sizeof_parens kernel/*.c\n\n'
    '  # Skip a noisy rule\n'
    '  style_check check --exclude-rule blank_line_after_decl_block ...\n\n'
    '  # List rules / look up one rule\n'
    '  style_check list-rules\n'
    '  style_check explain include_order\n\n'
    '  # Run unit tests; --coverage also writes HTML to\n'
    '  # scripts/dev/claude/htmlcov/index.html\n'
    '  style_check test\n'
    '  style_check test --coverage\n'
)


def build_argparser():

    ap = argparse.ArgumentParser(
        prog='style_check',
        description=_DESCRIPTION,
        epilog=_EPILOG,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )

    sub = ap.add_subparsers(dest='cmd', required=True, metavar='COMMAND')

    check_p = sub.add_parser('check', help='Check files for violations')

    check_p.add_argument('files', nargs='*', help='Files to check')

    check_p.add_argument(
        '--since',
        help='Also check files changed since this git ref'
    )

    check_p.add_argument(
        '--all',
        action='store_true',
        help=('Also check every C and Python file tracked by git in the '
              'current repository (corpus sweep -- failures are '
              'defects in the source code, not the tool)')
    )

    check_p.add_argument(
        '--format',
        choices=['jsonl', 'text'],
        default='text',
        help='Output format (default: text -- human-friendly)'
    )

    check_p.add_argument(
        '--json',
        action='store_true',
        help='Shortcut for --format jsonl (machine-readable output)'
    )

    check_p.add_argument(
        '--color',
        choices=['auto', 'always', 'never'],
        default='auto',
        help=('Colorize text output. `auto` (default) enables colors '
              'when stdout is a TTY and NO_COLOR is unset; `always` '
              'forces them on (e.g. when piping into a pager that '
              'understands ANSI); `never` disables them')
    )

    check_p.add_argument(
        '-r', '--rule',
        action='append',
        default=[],
        metavar='RULES',
        help=('Only run this rule. Accepts a single rule ID or a '
              'comma-separated list; repeatable. Examples: '
              '`-r cols_80`, `-r cols_80,pragma_once`, '
              '`-r cols_80 -r pragma_once`.')
    )

    check_p.add_argument(
        '-x', '--exclude-rule',
        action='append',
        default=[],
        metavar='RULES',
        help=('Skip this rule. Accepts a single rule ID or a '
              'comma-separated list; repeatable.')
    )

    check_p.add_argument(
        '--severity',
        choices=['hard', 'soft', 'all'],
        default='all',
        help=('Filter by rule class. `hard` shows error-severity '
              'defects only; `soft` shows warning-severity prettiness '
              'preferences only; `all` (default) shows both')
    )

    check_p.add_argument(
        '--summary',
        action=argparse.BooleanOptionalAction,
        default=True,
        help=('Show per-function prettiness summary (total / '
              'normalized score / verdict) under each file with '
              'diagnostics. Default: on. Use --no-summary to disable.')
    )

    check_p.add_argument(
        '--build-dir',
        action='append',
        default=[],
        metavar='DIR',
        help=('A build tree (or its compile_db/ directory) whose compile '
              'commands style_check parses with; repeatable. Default: '
              'every build tree of the checkout, build/ and build-*/. '
              'A file is parsed only with the commands of the trees '
              'that compile it (see --parse-only).')
    )

    check_p.add_argument(
        '--parse-only',
        action='store_true',
        help=('Check no style: parse each file as the rules would and '
              'report what goes wrong in the parsing -- a file no '
              'configuration compiles, a libclang error, an #if branch '
              'libclang takes differently from the compiler. With '
              '--all, the proof that the whole tree parses. Exits 1 on '
              'any failure.')
    )

    check_p.add_argument(
        '-v', '--verbose',
        action='store_true',
        help=('With --parse-only, also list the #if branches that no '
              'configuration compiles.')
    )

    check_p.add_argument(
        '--indent',
        type=_indent_arg,
        default=4,
        metavar='N',
        help=('Number of space chars per indentation level in the code '
              'base (1-8). Drives the width-sensitive rules: tab '
              'expansion (indent_spaces), each line\'s nesting depth '
              '(indent_depth) and the case-label step '
              '(switch_case_indent). Default: 4 (Tilck style).')
    )

    check_p.add_argument(
        '-q', '--quiet',
        action='store_true',
        help=('Suppress per-file progress lines for clean files. '
              'Only files with diagnostics are shown.')
    )

    check_p.add_argument(
        '-U',
        type=int,
        default=0,
        metavar='N',
        help=('Show N lines of context around each violation, like '
              'git diff -U<N>. The violation line is highlighted.')
    )

    check_p.add_argument(
        '--diff',
        action='store_true',
        help=('Emit a unified diff for all auto-fixable violations. '
              'Pipe to `git apply` to apply all fixes at once.')
    )

    check_p.add_argument(
        '--gradient',
        action='store_true',
        help=('Show gradient diagnostics (prettiness reductions) '
              'alongside violations. Normally hidden; use this '
              'to see every per-line prettiness impact.')
    )

    check_p.set_defaults(func=cmd_check)

    list_p = sub.add_parser('list-rules', help='List all rules')
    list_p.set_defaults(func=cmd_list_rules)

    explain_p = sub.add_parser('explain', help='Explain a rule')
    explain_p.add_argument('rule_id', help='Rule ID')
    explain_p.set_defaults(func=cmd_explain)

    test_p = sub.add_parser(
        'test',
        help='Run the unit test suite (optional --coverage)',
        description=(
            'Run the unit tests under _style_check/tests/. With '
            '--coverage, also collect line coverage via coverage.py '
            'and write an HTML report to scripts/dev/claude/htmlcov/.'
        ),
    )

    test_p.add_argument(
        '--coverage',
        action='store_true',
        help='Collect coverage and write HTML to scripts/dev/claude/htmlcov/'
    )

    test_p.add_argument(
        '-v', '--verbose',
        action='store_true',
        help='Verbose unittest output (one line per test)'
    )

    test_p.add_argument(
        '-f', '--failfast',
        action='store_true',
        help='Stop on first failing test'
    )

    test_p.set_defaults(func=cmd_test)

    return ap


_interrupted = False


def _sigint_handler(_signum, _frame):

    global _interrupted
    _interrupted = True

    # Restore the default handler so a second Ctrl-C kills
    # immediately (no "Exception ignored in ctypes callback" noise).
    signal.signal(signal.SIGINT, signal.SIG_DFL)


def check_interrupted():
    """Call from the main loop between files. Raises KeyboardInterrupt
    when safe (outside ctypes callbacks)."""

    if _interrupted:
        raise KeyboardInterrupt()


def main():

    signal.signal(signal.SIGINT, _sigint_handler)

    ap = build_argparser()
    args = ap.parse_args()
    return args.func(args)


###############################
if __name__ == '__main__':

    try:
        sys.exit(main() or 0)
    except KeyboardInterrupt:
        sys.stderr.write('\nERROR: User interrupted (Ctrl-C)\n')
        sys.exit(130)   # 128 + SIGINT(2) -- POSIX convention
    except BrokenPipeError:
        # Output piped to `head` etc. that closed early. Exit cleanly
        # without dumping the BrokenPipe traceback to stderr.
        try:
            sys.stderr.close()
        except Exception:
            pass
        sys.exit(0)
