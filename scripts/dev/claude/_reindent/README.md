# reindent

Converts Tilck's sources from one indentation width to another, keeping
every alignment, and proves that a conversion changed nothing but
whitespace. Dev-only: nothing in the build calls it. Its plan is
`docs/plans/indent-4-spaces.md`.

```bash
scripts/dev/claude/reindent convert FILE...          # 3 -> 4, in place
scripts/dev/claude/reindent convert --stdout FILE    # print, don't write
scripts/dev/claude/reindent convert --old 2 --new 4 FILE

scripts/dev/claude/reindent verify FILE...           # vs HEAD
scripts/dev/claude/reindent verify --against REV FILE...

scripts/dev/claude/reindent check FILE...            # at width 4
scripts/dev/claude/reindent check --against REV FILE...

scripts/dev/claude/reindent fit FILE...              # comments past 80
```

The languages, by file name or shebang (`langs.py`): C and C++, assembly
(`.S`, and a `.h` holding GAS `.macro`s for them under `ASM_FILE`),
linker scripts (`.ld`), Python, shell, CMake, and Markdown, whose
code samples are converted as their fence's language says (a block
naming none is reported, to be judged by hand). A file a
`.style.yml` marks `ignore: true` (vendored code, test data) is skipped,
and so is a Python file, or a shell or CMake one, written at another
width than `--old`.

## convert

Each line's new indent depends on what the line is:

- **a level line** (a statement, a declaration, a member, an element of
  a braced list, a case, a label, a brace, a Python logical line, a shell
  command, a CMake command): rescaled, measured from its block's opener
  line where there is one;
- **aligned under an open bracket**, or under an operand of a line of
  the statement it continues: moves with that line;
- **a hanging continuation** (its bracket ends a line, or a statement
  goes on without one): a whole number of levels past the line it hangs
  from, rescaled;
- **a closing bracket** starting a line: where its opener's line went;
- **a block comment's lines**: with the line the comment starts on;
- **verbatim**: C++ raw strings, string literals continued by a
  backslash, Python strings spanning lines (but a docstring, which moves
  with its first line), heredocs, shell strings spanning lines, CMake
  bracket arguments;
- **directives**: one at column 0 stays; an indented one is a level
  line; the body of a multi-line `#define` is code of its own, from
  column 0.

Then what was aligned past the indent stays aligned: comments sharing a
column over lines that moved by different amounts (trailing ones, and
the comments on lines of their own between or under them, or at the
column of a trailing comment higher in the block), and the
backslashes that ended a run of lines at one column. Python's
`bad-indentation` pylint pragmas, there only because pylint expects 4,
go.

A line it cannot place (an indent that is not a whole number of levels
where a level belongs) is kept where it is, and reported as a warning:
such a line is a slip to fix at the old width first.

## verify

The gate of every conversion commit. Each file against its version at a
revision (HEAD by default):

- **C, C++, assembly, linker scripts**: the same tokens. Whitespace
  between tokens is free, newlines included, but a directive, a line
  comment and a line of assembly end at a newline, so their lines are
  kept. String and character literals are compared byte for byte, a
  comment by its words (a reflowed comment passes).
- **Python**: the same syntax tree, docstrings compared as
  `inspect.cleandoc` makes them, and the same comments (by their words)
  but for the `bad-indentation` pragmas.
- **Shell**: heredocs and strings spanning lines byte for byte; every
  other line, joined with the lines a backslash continues, the same but
  for the indent, the runs of spaces outside quotes and its comment,
  compared with all the comments by their words.
- **CMake**: the same tokens. A newline inside a command's parentheses
  is whitespace, so arguments may wrap; quoted and bracket arguments
  are compared byte for byte (a split string would be two arguments),
  comments by their words.

Allowed on top: a backslash-newline, a string literal split into
adjacent literals (in C and Python), and braces around the one simple statement an
`if`/`for`/`while` controls (a condition wrapped over lines needs them).
Braces around anything else, more than one statement or an `if` that an
`else` may follow, could change the code and do not pass.

## check

What a converted file still owes that no checker reports:

- in shell, CMake, assembly and linker scripts, the lines whose indent
  is not a whole number of levels where a level belongs (style_check
  judges C and Python);
- the lines over 80 columns;
- with `--against`, in C: the headers whose blank-line verdict the
  conversion flipped. A blank line goes after a header longer than its
  body's first line and none after a shorter one (one as long takes
  either), and a body moves one column further per level than its
  header, so the verdict can change. Lines are matched by their content,
  so lines wrapped since do not get in the way.

## fit

Brings the comment lines a conversion pushed past 80 columns back under
them, changing as few lines as it can: the words past the limit move to
the start of the next line of the same paragraph (which may push its own
last words on), or onto a new line with the same prefix when the
paragraph ends there, a new line taking two words rather than one. A
list item's lines keep its hang. A comment after code, a line with no
space to break at, are left, and listed. `verify` passes what it does:
the words of a comment are compared, not its lines.

A wrapped comment can make a body's first line shorter than its header:
`check --against` lists those headers too.

## Tests

```bash
cd scripts/dev/claude && python3 -m unittest _reindent.tests.test_reindent
```

`tests/golden/` holds an input at width 3 per case and its expected
conversion, `<name>.4.<ext>`, for every bug class the plan lists; the
tests also check that `verify` passes each golden conversion, and what
`verify` must reject.
