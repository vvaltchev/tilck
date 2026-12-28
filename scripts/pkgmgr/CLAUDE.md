# The package manager: decisions of the owner

This file holds decisions that the code alone does not explain: what the
owner decided, when, and why. The manual is `docs/package_manager.md`; the
rules for working on this code are in the `CLAUDE.md` at the root of the
repository. Read both first.

## Which installs are asked whether they are up to date

Decided on 2026-12-27.

### The short version

- **`NEEDS_UPGRADE` is per package.** A package needs an upgrade when an
  install made as its default version is there and the default has moved,
  and it stops needing one as soon as the new default version is installed
  whole. The old version stays where it is.
- **`NEEDS_REBUILD` is per package and version, and only for the versions
  that this source tree supports.** An install of any other version, older
  or newer, is ignored: it is not judged, not reported, and not rebuilt.
- **`--rebuild` never upgrades.** It builds an install again at the version
  that it has.
- **Old versions are not removed.** They can go on being used until they are
  purged, and the command and the workflow for that do not exist yet.

### Why an old version is not judged

Several versions of one package can be installed at once, and in principle
each has its own answer to "was this built from the sources we have?". An
old version would need a rebuild only if its recipe changed while it was
still the default. A change made after the version was bumped was written
for the new version, not for the old one.

The tree cannot tell the two apart, and it could not act on the answer
either, for one reason: **it does not keep the code that builds old
versions.** That is on purpose, to keep the package manager small and
simple. A recipe is the code for the versions that the tree supports now. So:

- Comparing the record of an old install with today's recipe compares it
  with code that was never meant to build it. The answer would be noise.
- The remedy the check names, `--rebuild`, would run today's recipe on a
  version that it may not build.

The same holds for an install of a version newer than the tree supports,
which is what a checkout of an older commit sees.

### What follows

- With the current commit, the installs of the supported versions are
  judged, and the others are left alone.
- With an older commit checked out, the version that was the default then
  is a supported one again, and is judged; the newer ones are ignored. The
  rule needs no special case for going back in history.
- A package that the tree supports at several versions at once is judged at
  each of them: the host GCCs, one per stack, are the example.
- An install in the host stack of a compiler that the tree no longer builds
  is not judged either, whatever its own version: nothing here can build
  into that stack.
- `-u` and the marks take any version that is installed, offered by the
  package or not: an old version has to be removable by name. `-s` builds
  only the versions that the tree supports.

### What not to do

- Do not make the check or `--rebuild` look at an install of a version that
  the tree does not support, "to be complete".
- Do not keep, or bring back, build code for an old version so that its
  installs can be judged.
- Do not remove an old version as a side effect of an upgrade, a rebuild or
  a check. Removing them is the job of the purge, when it exists.

## Removing a package that others were built against

Decided on 2026-12-27.

### The short version

- **`-u` knows what it breaks.** Every install records what it was built
  against (`against:` in its `.install`), so the installs built against the
  one that is removed are known exactly.
- **Without `-f`, `-u` asks.** When there are such installs, it lists them
  and offers: build them again against the current version of the package
  and then remove the old one; remove them too; or do nothing. Where nobody
  can answer (no terminal), it removes nothing, lists them, and says what
  can be run instead.
- **Only `-f` removes a package and leaves the toolchain broken.** It still
  looks, and prints a warning (yellow on a real terminal only) with every
  install that it breaks.
- **What is broken that way is found by `--check-for-updates` and repaired
  by its remedy.** Which remedy depends on whether the tree can still build
  the version that is gone, see below.

### `NEEDS_INSTALL` and `NEEDS_REBUILD` for a dependency that is gone

Both stay, since each is the cheapest remedy that is right in its case:

- **The version that is gone is one that this tree builds:** the check says
  `NEEDS_INSTALL` for it, as before, and `-s` puts it back. Nothing that was
  built against it has to be built again. A stack whose GCC was removed
  needs one build, not one for every package of the stack.
- **The version that is gone is one that this tree no longer builds:**
  nothing can put it back. The installs built against it read
  `NEEDS_REBUILD`, and `--rebuild` builds each again against the current
  default version of the package, which it installs first if it is not
  there.

That an install is in this state is read from the tree each time: its
record names a dependency, and no install of it is there. Nothing is
written into the installs that a removal breaks, so a removal that is
killed, or a directory deleted by hand, leaves the same state as one that
went to its end.
