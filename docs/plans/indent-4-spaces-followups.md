# The 4-space conversion: what whitespace could not fix

Lines that the conversion (docs/plans/indent-4-spaces.md, Phase 1) left
past 80 columns, or left ugly, because the fix needs more than
whitespace: different words, a local, a rename. Each is fixed later, on
its own, with the freedom whitespace does not give, and so with testing.

**All fixed**, one commit per row of this list (35 commits): their
messages name the row, and `git log --grep 'A follow-up of the 4-space
conversion'` lists them.
