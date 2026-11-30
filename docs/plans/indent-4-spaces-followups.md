# The 4-space conversion: what whitespace could not fix

Lines that the conversion (docs/plans/indent-4-spaces.md, Phase 1) left
past 80 columns, or left ugly, because the fix needs more than
whitespace: different words, a local, a rename. Each is fixed later, on
its own, with the freedom whitespace does not give, and so with testing.

| Where | What | Why whitespace is not enough |
|-------|------|------------------------------|
| `scripts/dev/claude/_style_check/__main__.py:635` | `use_color = reporter._decide_color(  # pylint: disable=protected-access`, 83 columns | a pylint pragma on the line of the access it excuses: a public name for `_decide_color` would drop it (and the one at line 328, past 80 already at width 3) |
