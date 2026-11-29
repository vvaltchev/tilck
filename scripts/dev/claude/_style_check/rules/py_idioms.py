# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=bad-indentation, missing-module-docstring
# pylint: disable=missing-class-docstring, missing-function-docstring

# Python idioms (docs/plans/python-style.md 3.5): f-strings, not
# `.format()` on a literal; comments above a definition, not docstrings;
# imports grouped `import`, then `from`, then the project's own.
#
# The f-string fix is offered only when it is proven: the f-string it
# writes, parsed back, must be the syntax tree `.format()` means
# (format_as_fstring()), its expressions are those of the arguments, each
# evaluated once and in order, and every line it writes fits in 80 columns.
# Anything else is converted by hand.

import ast
import copy
import io
import string
import tokenize

from typing import List, Optional

from .base import (
   CheckContext,
   Diagnostic,
   Fix,
   LAYER_STRUCTURAL,
   SEVERITY_WARNING,
   SCORE_SOFT,
   SCORE_NUDGE,
)
from .py_common import PyRule

_MAX_COLS = 80


# The f-string a `.format()` call on a literal means, as a syntax tree (a
# JoinedStr, or a Constant when the template has no field); None when it
# cannot be written as one: *args or **kwargs, a field naming an attribute
# or an index, a nested format spec, an argument used twice or not at all,
# or arguments evaluated out of their order.
def format_as_fstring(call: ast.Call) -> Optional[ast.expr]:

   template = call.func.value.value

   starred = any(isinstance(a, ast.Starred) for a in call.args)

   if starred or any(k.arg is None for k in call.keywords):
      return None

   try:
      parts = list(string.Formatter().parse(template))
   except ValueError:
      return None

   kwargs = { k.arg: k.value for k in call.keywords }
   used = []
   auto = 0
   values = []

   for literal, field, spec, conversion in parts:

      if literal:
         _append_constant(values, literal)

      if field is None:
         continue

      if field == '':
         key, auto = auto, auto + 1
      elif field.isdigit():
         key = int(field)
      elif field.isidentifier():
         key = field
      else:
         return None

      if spec and ('{' in spec or '}' in spec):
         return None

      if isinstance(key, int) and key < len(call.args):
         expr = call.args[key]
      elif isinstance(key, str) and key in kwargs:
         expr = kwargs[key]
      else:
         return None

      used.append(key)
      values.append(ast.FormattedValue(
         value=copy.deepcopy(expr),
         conversion=ord(conversion) if conversion else -1,
         format_spec=ast.JoinedStr([ast.Constant(spec)]) if spec else None
      ))

   every = list(range(len(call.args))) + list(kwargs)

   if sorted(map(str, used)) != sorted(map(str, every)):
      return None # an argument used twice, or not at all

   if used != [ k for k in every if k in used ]:
      return None # evaluated out of order

   if not any(isinstance(v, ast.FormattedValue) for v in values):
      return ast.Constant(''.join(v.value for v in values))

   return ast.JoinedStr(values)


def _append_constant(values, text: str):

   if values and isinstance(values[-1], ast.Constant):
      values[-1] = ast.Constant(values[-1].value + text)
   else:
      values.append(ast.Constant(text))


def _is_format_call(node) -> bool:

   return (isinstance(node, ast.Call) and
           isinstance(node.func, ast.Attribute) and
           node.func.attr == 'format' and
           isinstance(node.func.value, ast.Constant) and
           isinstance(node.func.value.value, str))


class PyFString(PyRule):

   id = 'py_fstring'
   description = (
      'An f-string, not `.format()` on a literal string (the author\'s '
      'decision). A template kept in a variable stays `.format()`. The fix '
      'is offered where it is proven to mean the same'
   )
   layers = LAYER_STRUCTURAL
   severity = SEVERITY_WARNING
   default_score = SCORE_SOFT

   def check_py(self, ctx: CheckContext, py) -> List[Diagnostic]:

      out = []

      for node in ast.walk(py.tree):

         if not _is_format_call(node):
            continue

         d = self.diag(ctx, node.lineno, node.col_offset + 1,
                       'write an f-string instead of `.format()`')
         fix = _fstring_fix(ctx, py, node)

         if fix:
            d.fixes = [fix]

         out.append(d)

      return out


# The fix rewriting a `.format()` call as an f-string, or None. Each piece
# of the template (a string token) is rewritten in place, and the
# `.format(...)` is dropped, along with the line break before it.
def _fstring_fix(ctx, py, call) -> Optional[Fix]:

   expected = format_as_fstring(call)

   if expected is None:
      return None

   template = call.func.value
   first = py.token_starts.get((template.lineno, template.col_offset), -1)
   last = py.token_ends.get((template.end_lineno, template.end_col_offset), -1)

   if first < 0 or last < 0:
      return None

   pieces = [ i for i in range(first, last + 1)
             if py.tokens[i].type == tokenize.STRING]

   # The `.` of `.format`, after the `)` of a template in parentheses.
   dot = py.next_code(last)
   closers = 0

   while dot >= 0 and py.tokens[dot].string == ')':
      closers += 1
      dot = py.next_code(dot)

   if dot < 0 or py.tokens[dot].string != '.':
      return None

   if any(t.type == tokenize.COMMENT for t in py.tokens[last:dot]):
      return None

   rewritten = _rewrite_pieces(ctx, py, call, pieces)

   if rewritten is None:
      return None

   # The new text of lines [L1, L2]: the pieces rewritten, then the
   # closers of the template's parentheses, then whatever followed the
   # call on its last line.
   l1 = py.tokens[pieces[0]].start[0]
   l2 = call.end_lineno
   lines = ctx.lines[l1 - 1:l2]
   text = '\n'.join(lines)

   def offset(line, col):
      return sum(len(x) + 1 for x in lines[:line - l1]) + col

   out = []
   pos = 0

   for i, new in zip(pieces, rewritten):
      t = py.tokens[i]
      out.append(text[pos:offset(*t.start)])
      out.append(new)
      pos = offset(*t.end)

   # Between the last piece and the `.`: only spaces, line breaks and the
   # closers, which stay.
   out.append(text[pos:offset(*py.tokens[last].end)])
   out.append(')' * closers)
   out.append(text[offset(call.end_lineno, call.end_col_offset):])

   new_lines = ''.join(out).split('\n')

   if any(len(x) > _MAX_COLS for x in new_lines):
      return None

   # The proof: the new expression, parsed back, is the expected tree.
   start = py.tokens[pieces[0]].start
   new_text = ''.join(out)
   end = len(new_text) - len(text) + offset(call.end_lineno,
                                            call.end_col_offset)
   expr_text = new_text[offset(*start):end]

   try:
      got = ast.parse('(' * (closers + 1) + expr_text + ')', mode='eval')
   except SyntaxError:
      return None

   got = got.body

   if ast.dump(got) != ast.dump(expected):
      return None

   return Fix(l1, l2, new_lines, 'py_fstring')


# The text of each piece of the template as an f-string, or as a plain
# string when it has no field; None when an argument's text cannot go
# inside an f-string on Python 3.10 (a backslash, a comment, the piece's
# own quote, braces, a top-level `:`, or a line break).
def _rewrite_pieces(ctx, py, call, pieces):

   src = '\n'.join(ctx.lines)
   args = list(call.args)
   kwargs = { k.arg: k.value for k in call.keywords }
   auto = 0
   out = []

   for i in pieces:

      raw = py.tokens[i].string
      body_start = len(raw) - len(raw.lstrip('rRbBuU'))
      prefix, rest = raw[:body_start], raw[body_start:]

      if 'b' in prefix.lower() or 'f' in prefix.lower():
         return None

      prefix = prefix.replace('u', '').replace('U', '') # no `fu"..."`

      quote = rest[:3] if rest[:3] in ('"""', "'''") else rest[0]
      body = rest[len(quote):-len(quote)]

      if '\\N{' in body:
         return None

      try:
         parts = list(string.Formatter().parse(body))
      except ValueError:
         return None

      text = ''
      fields = False

      for literal, field, spec, conversion in parts:

         if field is None:
            text += literal
            continue

         fields = True

         if field == '':
            expr, auto = args[auto], auto + 1
         elif field.isdigit():
            expr = args[int(field)]
         else:
            expr = kwargs[field]

         code = ast.get_source_segment(src, expr)

         if code is None or not _fits_in_fstring(code, quote):
            return None

         text += literal.replace('{', '{{').replace('}', '}}')
         text += '{' + code
         text += '!' + conversion if conversion else ''
         text += ':' + spec if spec else ''
         text += '}'

      if fields:
         out.append('f' + prefix + quote + text + quote)
      else:
         out.append(prefix + quote + text + quote)

   return out


def _fits_in_fstring(code: str, quote: str) -> bool:

   if any(c in code for c in ('\\', '#', '\n', '{', '}')):
      return False

   if quote[0] in code:
      return False

   depth = 0

   try:
      for t in tokenize.generate_tokens(io.StringIO(code).readline):

         if t.type == tokenize.OP and t.string in '([':
            depth += 1
         elif t.type == tokenize.OP and t.string in ')]':
            depth -= 1
         elif t.type == tokenize.OP and t.string in (':', ':=') and not depth:
            return False

   except tokenize.TokenError:
      return False

   return True


class PyDocstring(PyRule):

   id = 'py_docstring'
   description = (
      'A hint: a function, class or file is documented by `#` comments '
      'above it, not by a docstring, so that its body stays shorter (the '
      'author\'s preference; a docstring is not a serious problem)'
   )
   layers = LAYER_STRUCTURAL
   severity = SEVERITY_WARNING
   default_score = SCORE_NUDGE

   def check_py(self, ctx: CheckContext, py) -> List[Diagnostic]:

      out = []

      for node in ast.walk(py.tree):

         if not isinstance(node, (ast.Module, ast.ClassDef, ast.FunctionDef,
                                  ast.AsyncFunctionDef)):

            continue

         body = node.body

         if not (body and isinstance(body[0], ast.Expr) and
                 isinstance(body[0].value, ast.Constant) and
                 isinstance(body[0].value.value, str)):

            continue

         module = isinstance(node, ast.Module)
         what = 'the file' if module else f"`{node.name}`"
         out.append(self.diag(
            ctx, body[0].lineno, body[0].col_offset + 1,
            f"a docstring: document {what} with comments above it instead"
         ))

      return out


class PyImportOrder(PyRule):

   id = 'py_import_order'
   description = (
      'One module per `import` line, and the imports in groups: the `import` '
      'lines first, then the `from` lines, then the project\'s own (relative '
      'imports). A statement between imports (a `sys.path.append()`) starts '
      'a new group. Inside a group, the most important modules first and the '
      'more specific last: a judgment this rule does not make'
   )
   layers = LAYER_STRUCTURAL

   def check_py(self, ctx: CheckContext, py) -> List[Diagnostic]:

      out = []
      rank = -1

      for node in py.tree.body:

         if not isinstance(node, (ast.Import, ast.ImportFrom)):
            rank = -1
            continue

         if isinstance(node, ast.Import):

            mine = 0

            if len(node.names) > 1:
               out.append(self.diag(
                  ctx, node.lineno, node.col_offset + 1,
                  'one module per `import` line'
               ))

         else:
            mine = 2 if node.level else 1

         if mine < rank:
            out.append(self.diag(
               ctx, node.lineno, node.col_offset + 1,
               _ORDER_MESSAGES[mine]
            ))

         rank = max(rank, mine)

      return out


_ORDER_MESSAGES = {
   0: 'an `import` line after the `from` lines: the `import` lines come first',
   1: 'a `from` line after the project\'s own imports: those come last',
}

FSTRING = PyFString()
DOCSTRING = PyDocstring()
IMPORT_ORDER = PyImportOrder()
