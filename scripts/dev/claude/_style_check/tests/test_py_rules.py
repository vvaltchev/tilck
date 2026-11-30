# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-module-docstring
# pylint: disable=missing-class-docstring, missing-function-docstring

"""
The Python rules, each on short snippets: the lines it reports in code
that breaks the style, and silence on code that keeps it. The style is
the one docs/plans/python-style.md infers from the author's Python.
"""

import ast
import os
import subprocess
import sys
import tempfile
import textwrap
import unittest

from pathlib import Path

from .. import harmony
from .. import pyctx
from ..rules.py_idioms import format_as_fstring
from ..languages import language_of
from ..rules import RULES_BY_ID
from ..rules.base import CheckContext

HERE = Path(__file__).resolve().parent
FIXTURES = HERE / 'fixtures'
SPDX = '# SPDX-License-Identifier: BSD-2-Clause\n'


def _ctx(text: str, indent: int = 4, name: str = 'snippet.py'):

    ctx = CheckContext(
        file_path=Path(name),
        source_bytes=text.encode('utf-8'),
        source_text=text,
        lines=text.split('\n'),
        is_header=False,
        is_cpp=False,
        indent=indent,
        language='python'
    )

    ctx.py = pyctx.build(text)
    return ctx


def _fixed(rule_id: str, text: str):
    """The line each finding of `rule_id` in `text` would be fixed into."""

    ctx = _ctx(text)
    return [ d.fixes[0].new_lines[0] for d in RULES_BY_ID[rule_id].check(ctx) ]


def _lines(rule_id: str, text: str, indent: int = 4):
    """The lines `rule_id` reports in `text` (dedented)."""

    ctx = _ctx(textwrap.dedent(text), indent)
    return [ d.line for d in RULES_BY_ID[rule_id].check(ctx) ]


class TestLanguageOf(unittest.TestCase):

    def test_suffixes(self):

        self.assertEqual(language_of(Path('a.py')), 'python')
        self.assertEqual(language_of(Path('a.c')), 'c')
        self.assertEqual(language_of(Path('a.hpp')), 'c')
        self.assertIsNone(language_of(Path('a.rb')))

    def test_shebangs(self):

        cases = {
            '#!/usr/bin/env python3\n': 'python',
            '#!/usr/bin/python3.11\n': 'python',
            '#!/usr/bin/env python\n': 'python',
            '#!/usr/bin/env bash\n': None,
            'print(1)\n': None,
        }

        with tempfile.TemporaryDirectory() as d:
            for i, (first, lang) in enumerate(cases.items()):
                p = Path(d) / f'script{i}'
                p.write_text(first)
                self.assertEqual(language_of(p), lang, first)

    def test_rules_pick_their_languages(self):

        py, c = Path('a.py'), Path('a.c')

        self.assertTrue(RULES_BY_ID['cols_80'].applies_to_file(py))
        self.assertTrue(RULES_BY_ID['trailing_ws'].applies_to_file(py))
        self.assertFalse(RULES_BY_ID['sizeof_parens'].applies_to_file(py))
        self.assertFalse(RULES_BY_ID['py_indent'].applies_to_file(c))
        self.assertTrue(RULES_BY_ID['py_indent'].applies_to_file(py))


class TestPyContext(unittest.TestCase):

    def test_syntax_error_is_kept_not_raised(self):

        ctx = _ctx('x = 1\ndef f(:\n   pass\n')

        self.assertTrue(ctx.py.error.startswith('SyntaxError'))
        self.assertEqual(ctx.py.error_line, 2)
        self.assertEqual(RULES_BY_ID['py_indent'].check(ctx), [])

    def test_blocks_and_chains(self):

        py = pyctx.build(textwrap.dedent('''\
         if a:
             x = 1
         elif b:
             x = 2
         else:
             x = 3
         if c: x = 4
      '''))

        keywords = [ b.keyword for b in py.blocks ]
        self.assertEqual(sorted(keywords), ['elif', 'else', 'if'])
        self.assertEqual(len({ b.chain for b in py.blocks }), 1)

    def test_logical_lines(self):

        py = pyctx.build('x = foo(1,\n        2)\ny = 3\n')

        self.assertEqual(py.logical_start[1], 1)
        self.assertEqual(py.logical_start[2], 1)
        self.assertEqual(py.logical_start[3], 3)


class TestSpdxHeader(unittest.TestCase):

    def test_missing(self):

        self.assertEqual(_lines('py_spdx_header', 'import os\n'), [1])
        self.assertEqual(
            _lines('py_spdx_header', '#!/usr/bin/env python3\nimport os\n'), [2]
        )

    def test_present(self):

        self.assertEqual(_lines('py_spdx_header', SPDX + 'import os\n'), [])
        self.assertEqual(
            _lines('py_spdx_header', '#!/usr/bin/env python3\n' + SPDX), []
        )

    def test_empty_file(self):
        self.assertEqual(_lines('py_spdx_header', ''), [])


class TestIndent(unittest.TestCase):

    CODE = '''\
      def f(x):
          if x:
              return 1
          return 2
   '''

    def test_width(self):
        self.assertEqual(_lines('py_indent', self.CODE, indent=3), [2, 3])
        self.assertEqual(_lines('py_indent', self.CODE, indent=4), [])

    def test_tab(self):
        self.assertEqual(_lines('py_indent', 'def f():\n\treturn 1\n'), [2])


class TestHangingBracket(unittest.TestCase):

    def test_good(self):

        self.assertEqual(_lines('py_hanging_bracket', '''\
         def f():
             x = foo(
                 a,
                 b,
             )
             return {
                 'k': [
                     1,
                 ],
             }
      '''), [])

    def test_element_column(self):

        self.assertEqual(_lines('py_hanging_bracket', '''\
         x = foo(
                 a,
             b,
         )
      '''), [2])

    def test_close(self):

        self.assertEqual(_lines('py_hanging_bracket', '''\
         x = foo(
             a,
             b)
         y = foo(
             a,
             )
      '''), [3, 6])


class TestAlignedBracket(unittest.TestCase):

    def test_good(self):

        self.assertEqual(_lines('py_aligned_bracket', '''\
         x = foo(a,
                 b + c +
                    d,
                 e)
      '''), [])

    def test_misaligned_and_close_alone(self):

        self.assertEqual(_lines('py_aligned_bracket', '''\
         x = foo(a,
                   b,
                 c
         )
      '''), [2, 4])


class TestBlankAfterBlock(unittest.TestCase):

    def test_after_a_jump_and_a_loop(self):

        self.assertEqual(_lines('py_blank_after_block', '''\
         def f(x):
             if x:
                 return 1
             for y in x:
                 print(y)
             return 2
      '''), [4, 6])

    def test_good(self):

        self.assertEqual(_lines('py_blank_after_block', '''\
         def f(x):
             for y in x:
                 if y:
                     continue

                 print(y)

             if x:
                 return 1
             else:
                 return 2
      '''), [])

    def test_a_statement_completing_the_block(self):

        self.assertEqual(_lines('py_blank_after_block', '''\
         for x in col_names:
             raw_stdout_write('+-')
             raw_stdout_write(''.center(x[1], '-'))
         raw_stdout_write('+\\n')
      '''), [])


class TestBlankAfterHeader(unittest.TestCase):

    def test_single_group_spaced(self):

        self.assertEqual(_lines('py_blank_after_header', '''\
         def f():

             x = 1
             return x
      '''), [2])

    def test_groups_not_spaced(self):

        self.assertEqual(_lines('py_blank_after_header', '''\
         def function_with_a_long_name(argument):
             x = 1
             y = 2
             z = 3

             w = 4
             return x + y + z + w
      '''), [1])

    def test_small_body_either_way(self):

        self.assertEqual(_lines('py_blank_after_header', '''\
         if len(rsline) > LINE_MAX_COLS:
             if not f in longLines:
                 longLines[f] = []

             longLines[f].append(i)
         if len(rsline) > LINE_MAX_COLS:

             if not f in longLines:
                 longLines[f] = []

             longLines[f].append(i)
      '''), [])

    def test_findings_are_judged(self):

        ctx = _ctx('def f():\n\n   x = 1\n   return x\n')
        d = RULES_BY_ID['py_blank_after_header'].check(ctx)[0]

        self.assertEqual(d.severity, 'warning')
        self.assertIn('judge it in context', d.suggestion)

    def test_short_header_does_not_hide_the_body(self):

        self.assertEqual(_lines('py_blank_after_header', '''\
         if x:
             value = compute_something(x)

             print(value)
      '''), [])

    def test_docstring_paragraphs_are_not_groups(self):

        self.assertEqual(_lines('py_blank_after_header', '''\
         def a_function_with_a_long_name():
             """The first paragraph.

             The second one.
             """
             return 1
      '''), [])

    def test_multi_line_header(self):

        self.assertEqual(_lines('py_blank_after_header', '''\
         def f(a,
               b):
             return a
      '''), [2])

    def test_multi_line_header_ending_in_a_bracket(self):

        self.assertEqual(_lines('py_blank_after_header', '''\
         if (a and
             (b or c)):

             x = 1
         if (a and
             (b or c)):
             x = 1
      '''), [6])

    def test_spaced_heavy_bodies(self):

        self.assertEqual(_lines('py_blank_after_header', '''\
         def f(x):

             for i in x:
                 print(i)

         def g(x):

             return foo(x,
                        x)
      '''), [])

    def test_spaced_like_a_peer(self):

        self.assertEqual(_lines('py_blank_after_header', '''\
         def f(x):

             if x:

                 a = 1

                 b = 2

             else:

                 c = 3

             return a
      '''), [])


class TestBranchSymmetry(unittest.TestCase):

    def test_spaced_branch(self):

        self.assertEqual(_lines('py_branch_symmetry', '''\
         if x:

             a = 1
         else:
             b = 2
      '''), [4])

    def test_compact_branch(self):

        self.assertEqual(_lines('py_branch_symmetry', '''\
         if x:
             a = 1

         else:
             b = 2
      '''), [4])

    def test_good(self):

        self.assertEqual(_lines('py_branch_symmetry', '''\
         try:

             a = 1

         except OSError:
             b = 2
         finally:
             c = 3
      '''), [])


class TestBlankBetweenDefs(unittest.TestCase):

    def test_none(self):

        self.assertEqual(_lines('py_blank_between_defs', '''\
         class A:

             def f(self):
                 pass
             def g(self):
                 pass


             # h's own comment
             def h(self):
                 pass
      '''), [5])


class TestBlankLineRuns(unittest.TestCase):

    def test_no_groups_around(self):

        self.assertEqual(_lines('py_blank_line_runs', '''\
         def f():

             a = 1


             return a
      '''), [4])

    def test_closing_a_run_of_groups(self):

        self.assertEqual(_lines('py_blank_line_runs', '''\
         if not text:

             if a:
                 b()

             c = 1
             d = 2


             time.sleep(0.1)
             continue
      '''), [])

    def test_methods_and_classes(self):

        self.assertEqual(_lines('py_blank_line_runs', '''\
         class A:

             def children(self):

                 x = 1

                 return x


             def to_string(self):
                 return "a"



         class B:
             pass
      '''), [])

    def test_four_is_too_many(self):

        self.assertEqual(_lines('py_blank_line_runs', '''\
         class A:

             def f(self):

                 x = 1

                 return x




         class B:
             pass
      '''), [8])

    def test_inside_a_string(self):

        self.assertEqual(_lines('py_blank_line_runs', '''\
         def f():
             text = """first


            second"""
             return text
      '''), [])


class TestDefDefaultSpacing(unittest.TestCase):

    def test_defaults(self):

        self.assertEqual(_lines('py_def_default_spacing', '''\
         def f(a, b=1, c = 2, *, d: int=3, e: int = 4, g: Dict[str, int]=None):
             return h(a, key = b)
      '''), [1, 1, 1])

    def test_fix(self):

        fixed = _fixed('py_def_default_spacing',
                       'def f(a, c = 2, d: int=3):\n   pass\n')

        self.assertEqual(fixed, ['def f(a, c=2, d: int = 3):'] * 2)


class TestCallKwSpacing(unittest.TestCase):

    def test_calls(self):

        self.assertEqual(_lines('py_call_kw_spacing', '''\
         f(a, key=b)
         f(a, key = b, other =c)
         f(help=('a long '
                 'text'))
         f(help = ('a long '
                   'text'))
         class A(Base, metaclass = Meta):
             pass
         f(**opts)
      '''), [2, 2, 5, 7])

    def test_fix(self):

        fixed = _fixed('py_call_kw_spacing', 'f(a, key = b, other =c)\n')
        self.assertEqual(fixed, ['f(a, key=b, other=c)'] * 2)

    def test_broken_line_is_left_alone(self):

        self.assertEqual(_lines('py_call_kw_spacing', '''\
         f(key =
              1)
      '''), [])


class TestAnnotationSpacing(unittest.TestCase):

    def test_parameters_and_variables(self):

        self.assertEqual(_lines('py_annotation_spacing', '''\
         def f(a: int, b : str, c:float, d: bool = True) -> None:
             x: int = 1
             y : int = 2
             z:int = 3
             w : List[int] = [
                 1,
             ]
      '''), [1, 1, 3, 4, 5])

    def test_aligned_column(self):

        fixed = _fixed('py_annotation_spacing', textwrap.dedent('''\
         tests_by_type : Dict[str, List[int]] = {}
         tests_to_run  : Dict[str, int]       = {}
         test_runners  : Dict[str, str]       = {}
      '''))

        self.assertEqual(fixed, [
            'tests_by_type: Dict[str, List[int]] = {}',
            'tests_to_run:  Dict[str, int]       = {}',
            'test_runners:  Dict[str, str]       = {}',
        ])

    def test_aligned_column_kept(self):

        self.assertEqual(_lines('py_annotation_spacing', '''\
         tests_by_type: Dict[str, List[int]] = {}
         tests_to_run:  Dict[str, int]       = {}
      '''), [])


class TestDictColonSpacing(unittest.TestCase):

    def test_forms(self):

        self.assertEqual(_lines('py_dict_colon_spacing', '''\
         a = {'x': 1, 'y': 2}
         b = {'x' : 1, 'y' :2}
         c = { k: [] for k in y }
         d = { k : [] for k in y }
         e = {
             'xx':   1,
             'yyyy': 2,
         }
      '''), [2, 2, 4])

    def test_fixes(self):

        self.assertEqual(_fixed('py_dict_colon_spacing', textwrap.dedent('''\
         CMAKE_CONFIG = {
             "EXTRA_VIM" : ("@EXTRA_VIM@", True),
             "MOD_fb" : ("@MOD_fb@", True),
         }
         KEYS = {
             "$"  : "shift-4",
             "%"  : "shift-5",
         }
      ''')), [
          '    "EXTRA_VIM": ("@EXTRA_VIM@", True),',
          '    "MOD_fb": ("@MOD_fb@", True),',
          '    "$": "shift-4",',
          '    "%": "shift-5",',
      ])


class TestDictColonColumns(unittest.TestCase):

    def test_dicts_aligned_across_lines(self):

        self.assertEqual(_lines('py_dict_colon_spacing', '''\
         tests_by_type = { k: [] for k in TEST_TYPES }
         tests_to_run  = { k:  0 for k in TEST_TYPES }
         alone = { k:  0 for k in TEST_TYPES }

         elsewhere = { k:  0 for k in y }
      '''), [3, 5])


class TestBracketPadding(unittest.TestCase):

    def test_forms(self):

        self.assertEqual(_lines('py_bracket_padding', '''\
         a = [ x for x in y ]
         b = [x for x in y]
         c = ['a', 'b']
         d = [ 'a', 'b' ]
         e = [ ['runall', 10] ]
         g = f(a)
         h = f( a )
         i = x[ 0 ]
         j = f()
      '''), [2, 4, 7, 8])

    def test_fixes(self):

        self.assertEqual(_fixed('py_bracket_padding', 'b = [x for x in y]\n'),
                         ['b = [ x for x in y ]'])


class TestOperatorSpacing(unittest.TestCase):

    def test_spaced(self):

        self.assertEqual(_lines('py_operator_spacing', '''\
         a = b + c * d
         e = f(g, h - 1)
         i = x[1:-1] + f(*args, **kw)
         j = (-k) ** 2
      '''), [])

    def test_compact(self):

        self.assertEqual(_lines('py_operator_spacing', '''\
         a = b+c
         e = f(g, h-1)
         i = f(a+1,b-2)
         j = k +l
      '''), [1, 2, 3, 3, 3, 4])

    def test_compact_to_fit(self):

        long = 'x = some_function_name(first_argument+1,second_argument-2)'
        line = '         ' + long + ' # ' + 'a' * 9
        spaced = line.replace('+', ' + ').replace('-', ' - ').replace(',', ', ')

        self.assertLessEqual(len(line), 80)
        self.assertGreater(len(spaced), 80)
        text = 'if a:\n   if b:\n      if c:\n' + line + '\n'
        self.assertEqual(_lines('py_operator_spacing', text), [])

    def test_fixes(self):

        self.assertEqual(_fixed('py_operator_spacing', 'e = f(g, h-1)\n'),
                         ['e = f(g, h - 1)'])


class TestCommentForm(unittest.TestCase):

    def test_forms(self):

        self.assertEqual(_lines('py_comment_form', '''\
         # a comment
         #a comment
         x = 1 #pylint: disable=unused-variable
         #raw_print(stripped)
         #
         ##########
      '''), [2])

    def test_fixes(self):

        self.assertEqual(_fixed('py_comment_form', '#a comment\n'),
                         ['# a comment'])


class TestInlineComment(unittest.TestCase):

    def test_one_space(self):

        self.assertEqual(_lines('py_inline_comment', '''\
         pass # Do nothing
         diffs = {}  # file -> sizes
         x = 1     # pylint: disable=unused-variable
      '''), [2])

    def test_a_column(self):

        text = textwrap.dedent('''\
         get_list_elems(
             proc['children'].address,    # pointer to list object
             tt.task,                # container type
             "siblings_node"              # its node member
         )
      ''')

        self.assertEqual(_lines('py_inline_comment', text), [3])
        self.assertEqual(_fixed('py_inline_comment', text),
                         ['    tt.task,                     # container type'])


class TestInlineCommentContinued(unittest.TestCase):

    def test_a_comment_on_two_lines(self):

        self.assertEqual(_lines('py_inline_comment', textwrap.dedent('''\
         keyword: str                   # def, class, for, while, with,
                                        # if, elif, else, try, except
         header_line: int               # the line of the header's colon
      ''')), [])


class TestNoBackslash(unittest.TestCase):

    def test_backslashes(self):

        text = 'x = a + \\\n    b\ny = (a +\n     b)   # a comment \\\n'

        self.assertEqual(_lines('py_no_backslash', text), [1])


class TestBreakBeforeOperator(unittest.TestCase):

    def test_breaks(self):

        self.assertEqual(_lines('py_break_before_operator', '''\
         if (a and
             b):
             pass
         x = (a
              + b)
         y = f(a,
               not b)
      '''), [5])


class TestMultilineCondition(unittest.TestCase):

    def test_alignment(self):

        self.assertEqual(_lines('py_multiline_condition', '''\
         if (g_qemu_died and not g_keyboard_interrupt and
             get_fail_reason() != Fail.timeout):
             pass
         while (a and
                  b):
             pass
         if foo(a,
                b):
             pass
      '''), [5])


class TestStaircase(unittest.TestCase):

    def test_steps(self):

        self.assertEqual(_lines('py_staircase', '''\
         rows = (subprocess
                   .check_output(['nm', KERNEL_FILE])
                      .decode("utf-8")
                         .split("\\n"))
         raw_print("{} passed"
                     .format(name))
         x = ("text"
              .format(1))
         y = ("text"
                    .format(1))
      '''), [8, 10])


class TestTrailingComma(unittest.TestCase):

    def test_forms(self):

        self.assertEqual(_lines('py_trailing_comma', '''\
         a = [
             1,
             2,
         ]
         b = [
             1,
             2
         ]
         c = f(
             1,
             2
         )
         d = f(
             1,
             2,
         )
         e = f(x, [
             1,
         ])
      '''), [7, 15])

    def test_fixes(self):

        self.assertEqual(_fixed('py_trailing_comma', 'b = [\n   1\n]\n'),
                         ['   1,'])
        self.assertEqual(_fixed('py_trailing_comma', 'c = f(\n   1,\n)\n'),
                         ['   1'])


class TestFString(unittest.TestCase):

    def test_fixes(self):

        self.assertEqual(_fixed('py_fstring', textwrap.dedent('''\
         msg = "{} and {:02x}".format(a, b)
         w = ("abc {{}} " "def {}").format(q)
         v = '{0!r}: {name}'.format(x, name=n)
         c = "{}".format(d["key"])
         e = "{{{}}}".format(tmp)
      ''')), [
          'msg = f"{a} and {b:02x}"',
          'w = ("abc {} " f"def {q}")',
          "v = f'{x!r}: {n}'",
          'c = f\'{d["key"]}\'',
          'e = f"{{{tmp}}}"',
      ])

    def test_a_multi_line_template(self):

        ctx = _ctx(textwrap.dedent('''\
         raw_print(
             "ERROR: No tests matching "
             "the '{}' regex having timeout <= {}"
                 .format(reg, max_timeout)
         )
      '''))
        fix = RULES_BY_ID['py_fstring'].check(ctx)[0].fixes[0]

        self.assertEqual((fix.start_line, fix.end_line), (2, 4))
        self.assertEqual(fix.new_lines, [
            '    "ERROR: No tests matching "',
            '    f"the \'{reg}\' regex having timeout <= {max_timeout}"',
        ])

    def test_no_fix_when_not_proven(self):

        ctx = _ctx(textwrap.dedent('''\
         a = "{0} {0}".format(f(x))
         b = "{}".format(*args)
         c = "it's {}".format(d["key"])
         e = "{0.name}".format(x)
         g = "{}".format(lambda: 1)
      '''))
        diags = RULES_BY_ID['py_fstring'].check(ctx)

        self.assertEqual(len(diags), 5)
        self.assertEqual([ d.fixes for d in diags ], [[]] * 5)

    def test_the_meaning(self):

        call = ast.parse('"{1}-{0:>3}".format(a, b)', mode='eval').body
        self.assertIsNone(format_as_fstring(call)) # out of order

        call = ast.parse('"{}-{:>3}".format(a, b)', mode='eval').body
        self.assertEqual(ast.dump(format_as_fstring(call)),
                         ast.dump(ast.parse('f"{a}-{b:>3}"', mode='eval').body))


class TestDocstring(unittest.TestCase):

    def test_hints(self):

        self.assertEqual(_lines('py_docstring', '''\
         """The file."""

         # Documented above.
         def f():
             return 1

         def g():
             """Documented inside."""
             return 2
      '''), [1, 8])


class TestImportOrder(unittest.TestCase):

    def test_groups(self):

        self.assertEqual(_lines('py_import_order', '''\
         import os
         import sys
         from typing import List
         from . import utils

         sys.path.append(RUNNERS_DIR)
         import lib
         from lib.utils import *
         import re
         import a, b
      '''), [9, 10, 10])


class TestBackslashAlign(unittest.TestCase):

    def test_columns(self):

        self.assertEqual(_lines('py_backslash_align', '''\
         x = a +    \\
             b +    \\
             c
         y = a + \\
             b +    \\
             c
      '''), [4])


class TestAssertParens(unittest.TestCase):

    def test_forms(self):

        self.assertEqual(_lines('py_assert_parens', '''\
         assert(x)
         assert x
         assert x, 'message'
      '''), [2])


class TestHarmony(unittest.TestCase):

    BODY = '''\
      def foo(a, b):

          x = a + b
          y = a - b
          z = x * y
          w = z + 1
          v = w + 2
          {}
          u = v + 3
          return u
   '''

    def test_outlier(self):

        long = ('result_of_it_all = compute_something_long(x, y) + '
                'other_thing(z, w)')
        self.assertEqual(_lines('py_harmony', self.BODY.format(long)), [8])

    def test_message_lines_are_excused(self):

        long = 'print("the value of the long computation is: {}".format(v))'
        self.assertEqual(_lines('py_harmony', self.BODY.format(long)), [])

    def test_continuation_lines_are_not_judged(self):

        long = f"q = foo(x,\n            {'a' * 60})"
        self.assertEqual(_lines('py_harmony', self.BODY.format(long)), [])

    def test_shared_model(self):

        # The C rule and the Python rule judge with one model.
        normal = [ (n, 12) for n in range(1, 8) ] + [(8, 76)]
        lens = [ length for _, length in normal ]
        found = harmony.outliers(lens, normal, lambda n: False)

        self.assertEqual([ o.line for o in found ], [8])
        self.assertEqual(harmony.outliers(lens, normal, lambda n: True), [])


class TestCli(unittest.TestCase):
    """`check` on Python files alone: no build is needed, and a file
    Python cannot parse fails the run."""

    def _run(self, *args):

        env = dict(os.environ, PYTHONPATH=str(HERE.parent.parent))
        cmd = [sys.executable, '-m', '_style_check', 'check'] + list(args)

        return subprocess.run(cmd, env=env, capture_output=True, text=True,
                              check=False)

    def test_parse_only(self):

        with tempfile.TemporaryDirectory() as d:

            good = Path(d) / 'good.py'
            bad = Path(d) / 'bad.py'
            good.write_text(SPDX + 'x = 1\n')
            bad.write_text(SPDX + 'def f(:\n   pass\n')

            res = self._run('--parse-only', str(good))
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertIn('parsed 1 Python file(s): 0 failed', res.stdout)

            res = self._run('--parse-only', str(good), str(bad))
            self.assertEqual(res.returncode, 1, res.stderr)
            self.assertIn('parsed 2 Python file(s): 1 failed', res.stdout)
            self.assertIn('bad.py:2:', res.stdout)


class TestGoodFile(unittest.TestCase):
    """A whole file in the style: no Python rule reports anything."""

    def test_good_python_style(self):

        path = FIXTURES / 'good_python_style.py'
        text = path.read_text()
        ctx = _ctx(text, name=str(path))
        found = []

        for rule in RULES_BY_ID.values():
            if rule.applies_to_file(path):
                found += [ f'{d.rule}:{d.line}' for d in rule.check(ctx) ]

        self.assertEqual(found, [])


if __name__ == '__main__':
    unittest.main()
