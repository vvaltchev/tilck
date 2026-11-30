# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=missing-module-docstring
# pylint: disable=missing-class-docstring, missing-function-docstring

import tempfile
import unittest

from pathlib import Path

from .. import check
from .. import fit
from .. import verify
from ..dispatch import convert_text
from ..langs import ASM, C, language_of

GOLDEN = Path(__file__).resolve().parent / 'golden'


# Each golden input `<name>.<ext>`, at width 3, converts to exactly
# `<name>.4.<ext>`, and the conversion passes verify.
class TestGolden(unittest.TestCase):

    def test_golden(self):

        inputs = [
            p for p in sorted(GOLDEN.iterdir())
            if p.is_file() and '.4.' not in p.name and p.suffix != '.yml'
        ]
        self.assertTrue(inputs)

        for src in inputs:

            with self.subTest(src.name):

                expected = src.with_name(f'{src.stem}.4{src.suffix}')
                lang = language_of(src)
                text = src.read_text()
                out, warnings = convert_text(text, lang, 3, 4)

                # A Markdown block naming no language is left for a person.
                warnings = [ w for w in warnings if 'by hand' not in w[1] ]
                self.assertEqual(warnings, [])
                self.assertEqual(out, expected.read_text())
                self.assertIsNone(verify.verify_text(text, out, lang))

    def test_idempotent_width(self):

        # Converting between equal widths changes nothing.
        for src in GOLDEN.glob('*.4.*'):
            text = src.read_text()
            out, _ = convert_text(text, language_of(src), 4, 4)
            self.assertEqual(out, text, src.name)


# The language of a file: its name, and for a header what it holds.
class TestLanguage(unittest.TestCase):

    def lang_of_header(self, text: str) -> str:
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / 'x.h'
            p.write_text(text)
            return language_of(p)

    def test_c_header(self):
        self.assertEqual(self.lang_of_header('#define A 1\nint f(void);\n'), C)

    def test_assembly_header(self):
        text = '#define A 1\n.macro save_regs\n   push %eax\n.endm\n'
        self.assertEqual(self.lang_of_header(text), ASM)


# The shell and CMake converter's own decisions.
class TestScript(unittest.TestCase):

    def convert(self, text: str) -> str:
        return convert_text(text, language_of(Path('x.cmake')), 3, 4)[0]

    def test_quotes_inside_a_substitution(self):
        text = ('if a; then\n   v="$(tr -d \'"\' <<< x)"\n'
                '   w=1\nfi\n')
        out = convert_text(text, language_of(Path('x.sh')), 3, 4)[0]
        self.assertEqual(out, text.replace('   ', '    '))

    def test_arguments_hang_after_a_first_one(self):
        self.assertEqual(
            self.convert('opt(X\n   TYPE  BOOL\n   HELP  "a"\n         "b")\n'),
            'opt(X\n    TYPE  BOOL\n    HELP  "a"\n          "b")\n'
        )

    def test_arguments_hang_from_the_argument_they_continue(self):
        self.assertEqual(
            self.convert('ep(\n   COMMAND\n      a b\n         c d\n)\n'),
            'ep(\n    COMMAND\n        a b\n            c d\n)\n'
        )

    def test_arguments_too_deep_to_hang(self):
        text = 'string(CONCAT m "a"\n' + ' ' * 12 + '"b")\n'
        self.assertEqual(self.convert(text), text)

    def test_arguments_aligned_under_the_first_one(self):
        text = 'if (1)\n   file(GLOB x\n        "y")\nendif()\n'
        self.assertEqual(
            self.convert(text),
            'if (1)\n    file(GLOB x\n         "y")\nendif()\n'
        )


# The Python converter's own decisions.
class TestPython(unittest.TestCase):

    def convert(self, text: str) -> str:
        return convert_text(text, language_of(Path('x.py')), 3, 4)[0]

    def test_pragma_goes(self):
        self.assertEqual(
            self.convert('# pylint: disable=bad-indentation, x\ny = 1\n'),
            '# pylint: disable=x\ny = 1\n'
        )

    def test_pragma_in_a_string_stays(self):
        text = "s = ('# pylint: disable=bad-indentation, x',\n     1)\n"
        self.assertEqual(self.convert(text), text)


# verify: what a conversion may change and what it may not.
class TestVerify(unittest.TestCase):

    def same(self, old: str, new: str, lang: str = C):
        self.assertIsNone(verify.verify_text(old, new, lang))

    def differ(self, old: str, new: str, lang: str = C):
        self.assertIsNotNone(verify.verify_text(old, new, lang))

    def test_whitespace_is_free(self):
        self.same('int f(void)\n{\n   return 1;\n}\n',
                  'int f(void)\n{\n    return 1;\n}\n')

    def test_wrapping_a_call_is_whitespace(self):
        self.same('   x = foo(a, b);\n', '   x = foo(a,\n           b);\n')

    def test_tokens_may_not_merge(self):
        self.differ('int a = b - -c;\n', 'int a = b --c;\n')

    def test_token_text_may_not_change(self):
        self.differ('x = 1;\n', 'x = 2;\n')

    def test_string_literals_are_exact(self):
        self.differ('p("a  b");\n', 'p("a b");\n')

    def test_string_may_split(self):
        self.same('p("abcdef");\n', 'p("abc"\n  "def");\n')

    def test_comment_may_reflow(self):
        self.same('/* one two\n * three */\nx;\n',
                  '/* one two three */\nx;\n')

    def test_comment_words_are_exact(self):
        self.differ('/* one two */\n', '/* one too */\n')

    def test_line_comments_may_reflow(self):
        self.same('// one two\n// three\n', '// one\n// two three\n')

    def test_braces_may_go_around_one_statement(self):
        self.same('if (a || b)\n   continue;\n',
                  'if (a ||\n    b)\n{\n   continue;\n}\n')
        self.same('while (x)\n   f(x, (y));\nelse_f();\n',
                  'while (x) {\n   f(x, (y));\n}\nelse_f();\n')

    def test_braces_may_not_change_the_code(self):
        self.differ('if (a)\n   f();\ng();\n', 'if (a) {\n   f();\ng();\n}\n')
        self.differ('if (a)\n   if (b) f();\nelse g();\n',
                    'if (a) {\n   if (b) f();\n}\nelse g();\n')
        self.differ('x = (a) + b;\n', 'x = (a) { + b; }\n')
        self.differ('if (a) f();\n', 'if (a) { f(); }}\n')

    def test_directive_lines_are_fixed(self):
        self.differ('#define A 1\nint x;\n', '#define A 1 int x;\n')

    def test_directive_may_gain_a_splice(self):
        self.same('#define A (1 + 2)\n', '#define A (1 + \\\n           2)\n')

    def test_asm_lines_are_fixed(self):
        self.differ('mov a, b\nret\n', 'mov a, b ret\n', 'asm')

    def test_asm_indent_is_free(self):
        self.same('foo:\n   ret  # done\n', 'foo:\n    ret   # done\n', 'asm')

    def test_raw_strings_are_exact(self):
        self.differ('x = R"(\n  a\n)";\n', 'x = R"(\n   a\n)";\n')

    def test_python_blocks(self):
        self.same('def f():\n   return 1\n',
                  'def f():\n    return 1\n', 'python')
        self.differ('if a:\n   b()\nc()\n', 'if a:\n   b()\n   c()\n', 'python')

    def test_python_strings_are_exact(self):
        self.differ("x = '''\n  a\n'''\n", "x = '''\n    a\n'''\n", 'python')

    def test_python_comments_may_reflow(self):
        self.same('if a:\n   # one two\n   # three\n   b()\n',
                  'if a:\n    # one\n    # two three\n    b()\n', 'python')
        self.same('x = 1  # one two\n      # three\n',
                  'x = 1  # one\n      # two three\n', 'python')
        self.differ('# one two\n', '# one too\n', 'python')

    def test_python_pragma_may_go(self):
        self.same('# pylint: disable=bad-indentation, x\ny = 1\n',
                  '# pylint: disable=x\ny = 1\n', 'python')

    def test_shell_lines_are_fixed(self):
        self.differ('a\nb\n', 'a b\n', 'shell')

    def test_shell_may_wrap_with_a_backslash(self):
        self.same('cmd a b\n', 'cmd a \\\n   b\n', 'shell')

    def test_script_comments_may_reflow(self):
        self.same('ls  # one two\n    # three\n',
                  'ls  # one\n    # two three\n', 'shell')
        self.same('# a b\n# c\nset(x 1)\n',
                  '# a\n# b c\nset(x 1)\n', 'cmake')
        self.differ('ls  # one two\n', 'ls  # one too\n', 'shell')
        self.differ('echo "a # b"\n', 'echo "a #  b"\n', 'shell')
        self.differ('echo $# x\n', 'echo $#  y\n', 'shell')

    def test_cmake_arguments_may_wrap(self):
        self.same('foo(a b "c d")\n', 'foo(a\n    b "c d")\n', 'cmake')
        self.same('x(#[[ one\n two ]] a)\n',
                  'x(#[[ one two ]]\n  a)\n', 'cmake')
        self.differ('foo(a b)\n', 'foo(a c)\n', 'cmake')
        self.differ('foo("a b")\n', 'foo("a "\n    "b")\n', 'cmake')
        self.differ('foo("a  b")\n', 'foo("a b")\n', 'cmake')
        self.differ('foo([[a  b]])\n', 'foo([[a b]])\n', 'cmake')

    def test_heredocs_are_exact(self):
        self.differ('cat <<E\n  x\nE\n', 'cat <<E\n    x\nE\n', 'shell')


if __name__ == '__main__':
    unittest.main()


# fit: comment lines past 80 columns, brought back with as few changed
# lines as it can.
class TestFit(unittest.TestCase):

    PAD = ' ' * 8

    def fit(self, text: str, lang: str = C):
        out, left = fit.fit_text(text, lang)
        self.assertIsNone(verify.verify_text(text, out, lang))
        return out.split('\n'), left

    def test_assembly_hash_comments(self):

        text = (self.PAD + '# ' + 'word ' * 14 + 'end\n' +
                self.PAD + 'ret\n' +
                '#define LONG ' + 'x ' * 40 + '\n')

        lines, left = self.fit(text, 'asm')
        self.assertTrue(all(len(ln) <= 80 for ln in lines[:2]))
        self.assertEqual(lines[1], self.PAD + '# word end')
        self.assertEqual(left, [4])

    def test_words_move_to_the_next_line(self):

        text = (self.PAD + '/*\n' +
                self.PAD + ' * ' + 'word ' * 13 + 'end of the first line\n' +
                self.PAD + ' * and the second one.\n' +
                self.PAD + ' */\n')

        lines, left = self.fit(text)

        self.assertEqual(left, [])
        self.assertEqual(len(lines), len(text.split('\n')))
        self.assertTrue(lines[2].endswith('line and the second one.'))

    def test_no_orphan_word(self):

        text = self.PAD + '/* ' + 'word ' * 13 + 'alone */\n'
        lines, _ = self.fit(text)

        self.assertTrue(all(len(ln) <= 80 for ln in lines))
        self.assertGreater(len(lines[1].split()), 2)

    def test_list_items_keep_their_hang(self):

        text = (self.PAD + ' * - ' + 'item ' * 14 + 'last words\n' +
                self.PAD + ' * - another item\n')

        lines, _ = self.fit('/*\n' + text + ' */\n')

        self.assertTrue(lines[2].startswith(self.PAD + ' *   '))
        self.assertEqual(lines[3], self.PAD + ' * - another item')

    def test_line_comments(self):

        text = self.PAD + '// ' + 'word ' * 14 + 'last words\n'
        lines, left = self.fit(text)

        self.assertEqual(left, [])
        self.assertTrue(lines[1].startswith(self.PAD + '// '))

    def test_code_stays(self):

        text = self.PAD + 'x = f(' + 'aaaa, ' * 12 + 'b); /* a comment */\n'
        out, left = fit.fit_text(text, C)

        self.assertEqual(out, text)
        self.assertEqual(left, [1])


# check: the header verdicts a conversion flips.
class TestCheckFlips(unittest.TestCase):

    def test_strictly_shorter_flips(self):

        old = 'if (some_condition) {\n\n   x();\n}\n'
        new = 'if (some_condition) {\n\n    some_longer_call();\n}\n'
        self.assertEqual(len(check.check_text(new, C, 4, old)), 1)

    def test_equal_takes_either(self):

        # Header 28 and body 27 columns before, both 29 after.
        old = '   for (i = 0; i < n; i++) {\n\n      abcdefghijklmnopq(i);\n'
        new = '    for (i = 0; i < n; i++) {\n\n        abcdefghijklmnopq(i);\n'
        self.assertEqual(check.check_text(new, C, 4, old), [])
