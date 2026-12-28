# The fixed build environment: validation on macOS (hand-off)

Written on 2026-12-26 by the session that made the change on Linux, for a
session on the owner's Mac that has none of that context. Everything you
need is here or in the files this page names.

## The short version

- **What changed.** Until 2026-12-26 every build step of the package
  manager inherited the whole environment of the shell. Now a build starts
  from a fixed list of variables (`scripts/pkgmgr/base_env.rb`) and nothing
  else of the shell reaches it. It is a change for every package.
- **What you are asked to do.** Rebuild on this Mac everything the package
  manager builds here, in a fresh toolchain tree, and show that it builds
  and that Tilck built with it works. The same was done on Linux.
- **Why it needs care.** A variable that a build needs and no longer gets
  fails the build; one that changed a build silently before is now gone,
  and the result may differ. Neither can be seen from Linux.
- **The order:** read; three cheap checks; record what is installed; move
  the toolchain aside; dry runs; cheap packages; everything; compare with
  the old tree; build and run Tilck; write the result at the end of this
  page.
- **One decision may be needed before any build:** the locale (step 2).
  It is the owner's.

## Rules for this work

- Read `CLAUDE.md` first, whole. It binds you as it bound the Linux session.
- **Dry run before anything that removes or overwrites** (`-d`), and read
  what it prints.
- **No test program of your own runs on this machine.** The sandbox that
  the repository has for that (`scripts/dev/claude/sandbox`) needs Linux.
  This validation needs none: it runs the package manager, the build and
  the tests of the tree.
- **A build that fails is a finding, not a thing to work around.** Do not
  add a variable to the list to make a build pass. Report which program
  needed it and why (step 8); the owner decides.
- Do not commit `other/busybox.config`, do not push and do not dispatch CI
  unless the owner asks.
- Stop only the programs you started.

## 1. Read, and check the starting point

Read, in this order:

1. `docs/package_manager.md`, the section "The environment of a build".
2. `scripts/pkgmgr/base_env.rb`, all of it: the list and its reasons.
3. `docs/plans/pkgmgr-rebuild-triggers-review.md`, the last two sections:
   what was fixed and what is open.

Then:

```bash
git log --oneline -1          # exp-work, at 115c8173c or later
git status --short            # say what is there before you start
./scripts/build_toolchain -t  # the package manager's own tests: ~1 minute
```

The tests include `test_base_env.rb`, which runs real programs and checks
what they are given. If the suite fails on the Mac, stop and report: that
is the first result.

## 2. Three cheap checks, before any build

Run them in the shell that the owner builds from (ask him which, if there
is more than one), and keep the output for the report.

**The locale.** The list sets `LANG` and `LC_ALL` to `C.UTF-8`. Whether
macOS has that locale is not known.

```bash
locale -a | grep -ix 'c.utf-8'
LC_ALL=C.UTF-8 /bin/sh -c true      # anything on stderr?
LC_ALL=C.UTF-8 perl -e1             # anything on stderr?
LC_ALL=C.UTF-8 locale charmap
```

- If it exists and nothing is printed on stderr: go on.
- **If it does not exist, stop and bring it to the owner.** A locale that
  does not exist behaves as `C`, and perl warns at every run, in every log.
  The options, for him to choose: `en_US.UTF-8` on Darwin (it exists on
  every Mac and it is what every build there ran under until now: the
  Linux session leans to this one), `C` on Darwin, or `C.UTF-8` as it is.
  The value is in no digest: changing it makes no install stale.

**What the old builds could have used without saying.**

```bash
V='C(PP|XX)?FLAGS|LDFLAGS|LIBS|PKG_CONFIG|CPATH|LIBRARY_PATH|SDKROOT'
V="$V|MACOSX_DEPLOYMENT_TARGET|CC|CXX|TERMINFO|PYTHON|CONFIG_SITE"
V="$V|MAKEFLAGS|HOMEBREW"
env | grep -E "^($V)"
env | wc -l
```

Whatever the `grep` prints reached every build until now and
reaches none from now on. Each line is a suspect if a build fails or
differs: Homebrew tells people to export `CPPFLAGS`, `LDFLAGS` and
`PKG_CONFIG_PATH` for the libraries it does not link into its prefix. By
reading, no recipe that builds on macOS links a Homebrew library; this is
where that is tried.

**The host's tools under the list.**

```bash
env -i HOME="$HOME" PATH="$PATH" TMPDIR="$TMPDIR" \
    LANG=C.UTF-8 LC_ALL=C.UTF-8 TERM=dumb \
    sh -c 'cc --version; xcrun --show-sdk-path; gmake --version | head -1;
           gsed --version | head -1; gtar --version | head -1;
           python3 --version; cmake --version | head -1; ruby --version'
```

Every tool has to answer. One that does not is a tool that reaches the
compiler, the SDK or its own files through a variable that is not let in.

## 3. Record what is installed

```bash
S=<a directory of yours for this work, outside the repository>
./scripts/build_toolchain -l -a ALL > $S/list-before.txt
./scripts/build_toolchain --list-stacks > $S/stacks-before.txt
TC=$(./scripts/build_toolchain --print-layout | sed -n 's/^TCROOT=//p')
(cd "$TC" && find . -name .install -not -path './staging/*' |
     sed 's|/.install$||' | sort) > $S/installs-before.txt
wc -l $S/installs-before.txt
```

If `--print-layout` has no `TCROOT=` line, the directory is
`<repository>/<the name in other/toolchain_conf>`. The lists say what
"everything" is on this Mac: the rebuild is done when every line of
`installs-before.txt` is there again.

On Linux the host stacks (six GCCs, glibc, the GTK libraries, six QEMUs)
were most of the work. By reading, those build on Linux x86_64 only; what
the Mac has of them, if anything, is what the lists show. Do not assume:
read the lists.

## 4. Move the toolchain aside

The old tree is kept whole, and it is the way back.

```bash
# nothing may be using it: no build, no QEMU of the tree, no other session
mv "$TC" "$TC.before-env"
mkdir "$TC"
cp -c -R "$TC.before-env/cache" "$TC/cache"   # APFS clone; or cp -R
```

The cache holds every download, each checked against its pin when it is
read: with it nothing is fetched again. To go back at any point: remove
the new directory and rename the old one to its name. A tree works only at
the path it was built at, so the old one is of no use under its new name,
and it comes back to life when renamed back.

If the Mac builds its own Ruby (the system's is too old and no newer one
is on `PATH`), the first run of `./scripts/build_toolchain` builds it
again into the fresh tree: some minutes, in bash, before the package
manager starts. That build still inherits the shell's environment: a
known leftover, not part of this validation.

## 5. Dry runs

For each target the Mac had (they are in `list-before.txt`), and for
whatever else the lists show:

```bash
ARCH=i386    BOARD=pc            ./scripts/build_toolchain -s ALL -d
ARCH=x86_64  BOARD=pc            ./scripts/build_toolchain -s ALL -d
ARCH=riscv64 BOARD=qemu-virt     ./scripts/build_toolchain -s ALL -d
ARCH=riscv64 BOARD=licheerv-nano ./scripts/build_toolchain -s ALL -d
./scripts/build_toolchain -s host_qemu:ALL -d    # if the Mac had any
```

Read each plan: the packages, in order. Together they have to cover
`installs-before.txt`; what they do not cover gets a command of its own
(on Linux: a second version of a cross compiler, and `-S aarch64`).

## 6. Build: the cheap ones first, then everything

**Start the long run from a plain terminal or a tmux window of the
owner's, not from the agent's own shell,** whose `PATH` may begin with
wrappers of the session. Give every command `< /dev/null`, so that a
question nobody sees becomes an error, and a log of its own. The script
the Linux session used, to adapt:

```bash
#!/usr/bin/env bash
S=<your directory>
cd <the repository> || exit 1
rm -f "$S/status"
echo "=== $(date) start, $(git rev-parse --short HEAD); the shell has" \
     "$(env | wc -l) variables; PATH=$PATH" | tee -a "$S/progress.log"

step() {
    local name=$1 start=$SECONDS rc
    shift
    echo "=== $(date +%T) $name: $*" | tee -a "$S/progress.log"
    "$@" > "$S/$name.log" 2>&1 < /dev/null
    rc=$?
    echo "=== $(date +%T) $name: rc=$rc, $((SECONDS - start)) s" |
        tee -a "$S/progress.log"
    [ $rc -eq 0 ] || { echo "FAILED $name" > "$S/status"; exit 1; }
}

step cheap     ./scripts/build_toolchain -s host_ncurses host_mtools \
                                            host_gtest host_elfhack
step t-i386    env ARCH=i386 BOARD=pc ./scripts/build_toolchain -s ALL
# ...one step per command of step 5, the smallest first
echo DONE > "$S/status"
```

Write the script in one step, read it, and start it in another. It stops
at the first step that fails; a fixed run is started again and skips what
is installed.

The packages most likely to show a problem, by how much they take from
their surroundings: `ncurses` (its configure bakes `TERMINFO` and
`TERMINFO_DIRS` into the library if it sees them: now it does not),
`host_ncurses` and `host_mconf`, `micropython` and `vim` and `tcc` (each
has a branch for Darwin in its recipe), `host_mtools`, `uboot` and
`licheerv_nano_boot` (kbuild and vendor scripts), `host_python` if it is
used here.

## 7. Judge the result

All of these, each with its output in the report:

1. **Every step ended with rc=0**, and `installs-before.txt` is covered:

   ```bash
   (cd "$TC" && find . -name .install -not -path './staging/*' |
        sed 's|/.install$||' | sort) > $S/installs-after.txt
   diff $S/installs-before.txt $S/installs-after.txt
   ```

2. **The check is silent**, for each target and for all:

   ```bash
   ARCH=i386 BOARD=pc ./scripts/build_toolchain --check-for-updates; echo $?
   ./scripts/build_toolchain --check-for-updates -a ALL; echo $?
   ```

3. **The shell's variables reach no build.** One small package built again
   from a hostile shell gives the same record and the same files:

   ```bash
   P=<the install directory of zlib for i386>
   cp "$P/.build_inputs" $S/zlib-record-before
   (cd "$P" && find . -type f | sort | xargs shasum -a 256) > $S/zlib-before
   export CFLAGS=-DBROKEN_ON_PURPOSE= LDFLAGS=-L/nonexistent \
          CPPFLAGS=-I/nonexistent MAKEFLAGS='-j1 -k' ARCH=nonsense \
          PKG_CONFIG_PATH=/nonexistent CROSS_COMPILE=nonsense-
   ARCH=i386 ./scripts/build_toolchain -s zlib -f -d    # read it first
   ARCH=i386 ./scripts/build_toolchain -s zlib -f
   ```

   Then the same two files again, and `diff`. (The `ARCH=i386` of the
   command line is the package manager's own input, and wins over the
   exported one.) Do it in a shell you close afterwards.

4. **What differs from the old tree, and why.** For every install that is
   in both trees, compare the list of files, and the content of each file
   that is a program or a library:

   ```bash
   cd "$TC.before-env" && find . -type f -not -path './cache/*' \
       -not -path './staging/*' -not -name '*.log' | sort |
       xargs shasum -a 256 > $S/files-before.txt
   # the same in "$TC", then: diff, and group what differs by package
   ```

   Differences are expected where a build writes a date, a user or a host
   name into what it builds (busybox, u-boot, vim, the gzip headers, `ar`
   archives). Every other difference has to be explained: read both
   `config.log` or build logs side by side (the old tree has its own) and
   find the variable. **A package that differs for a reason you cannot
   name is the most important thing to report.**

5. **Tilck built with the new toolchain works**, on i386 and on riscv64:
   configure and build as the owner does on this Mac, the unit tests
   (`make gtests`, `./build/gtests`), and Tilck booted, running programs
   of the rebuilt packages: the shell, `vim`, `lua`, `micropython`, and
   `tcc` compiling a program **and running it**
   (`-DEXTRA_TCC=1`, the test `extra`: see "Package changes MUST be
   verified by RUNNING Tilck" in `CLAUDE.md`). Which runner works on this
   Mac (there is no KVM) is in `CLAUDE.md`, "Fast iteration loop under
   QEMU (Darwin)"; ask the owner what he normally runs here.

## 8. If a build fails

1. Read the step's log, then the build's own logs: they are kept in the
   staging directory of the package under the toolchain.
2. Find the program that failed and what it wanted: a variable that is
   not there (which one, read by which program, for what), a tool not
   found (how was it found before: through `PATH`, or through a
   variable?), a library or a header not found (was it reached through
   an exported flag?).
3. To confirm, run that one program by hand under the list, with and
   without the suspected variable: `env -i HOME=... PATH=... <the list>
   <variable>=<value> <the command of the log>`. A command copied from a
   log runs in YOUR shell's environment otherwise, and may not fail.
4. **Report it to the owner before changing anything**, with the shape of
   the fix: a variable the machine alone can say goes in the list with its
   reason (`LET_IN`); a value that is the same everywhere goes in `FIXED`;
   what one package needs is said by its recipe (`Within(env: ...)`), and
   what one kind of build needs by its door. A recipe change makes the
   installs of that package stale; a change of the list does not.
5. After a fix, ask of every package already built in this run: could the
   missing variable have changed what it built, silently? If yes, it is
   built again.

## 9. What to write down

At the end of this page, under "Results on macOS", in the form of the
review documents (the short version first):

- the machine: macOS version, architecture, Xcode or Command Line Tools,
  Homebrew's prefix, the compiler the package manager detected (`HOST_CC`
  in its banner);
- the output of the three checks of step 2, and the locale decision;
- the steps, each with its time and result; the totals;
- what differs from the old tree, grouped by cause;
- every failure and what it was;
- what was not tried.

Commit it only when the owner says so. The old tree
(`<toolchain>.before-env`) is removed when he says so, not before.

## What the Linux session found, for comparison

- A second review of the list added three variables before the rebuild:
  `GIT_TERMINAL_PROMPT=0`, `PYTHONNOUSERSITE=1` and
  `PIP_CONFIG_FILE=/dev/null` (commit `115c8173c`).
- Twelve small packages built from a bare shell and from one with about 25
  hostile variables gave the same records; `tcc`, `lua` and `zlib` were
  the same files, byte by byte, as the ones built before the change.
- The rebuild of everything on Linux is done: see the next section.

## Results on Linux

**The short version: everything built, at the first try, and nothing that
differs from the old tree is traced to a variable of the shell.**

The machine: Arch-based, x86_64, system GCC 16.2.1, 24 cores. Started from
a tmux shell with 229 variables, at commit `115c8173c`, in a fresh tree
with the cache alone.

| step | time | result |
|------|------|--------|
| the four targets, every target package | 4.5 min | rc=0 |
| the newest host stack: GCC 16.2, GTK, cargo, QEMU 11.1 | 14 min | rc=0 |
| the other five host stacks | 61 min | rc=0 |
| two cross compilers more (prebuilt) | under 1 min | rc=0 |

- **Covered:** the 352 installs that were there before, exactly; `-l -a
  ALL` prints the same text; `--check-for-updates` is silent for the four
  targets and with `-a ALL`.
- **Tilck with it:** a fresh i386 build, the unit tests, the system tests
  by `-kernel` and by the bootloader, the 24 interactive tests; riscv64
  both ways; x86_64 and a release build. With the extra apps in the image,
  on i386 and on riscv64: `tcc` compiles a program and the program prints
  its line, `lua -v`, `micropython -c 'print(6*7)'`, `tree`; `vim` in the
  interactive tests. All pass.

**What differs from the old tree** (`diff -rq`, 26 GB): 603 files with
another content, besides logs, records and Python's bytecode.

- **Dates and the release of the running kernel:** `ar` archives, man
  pages, busybox, u-boot, vim, the gzip headers; `tcc` and `vim` write
  down `uname -r`.
- **The six host libraries that were looked at** (libxcb, libX11, libpng,
  expat, libXtst): code, data, symbols and build id are the same bytes;
  the files differ by 8 bytes outside of them.
- **Not looked at:** the QEMU programs (five versions of six differ) and
  the image loader that cargo builds.
- **An order that is random at every build:** the `Libs.private` line of
  librsvg's `.pc` file is different in each of the six stacks of one run.
- **ncurses has one define more, `HAVE_POSIX_OPENPT`:** its configure
  makes that check only when stdin is not a terminal, and this run gave
  every command `< /dev/null`. No code uses the define; the objects of the
  library are the same. So a build started from a terminal and one in CI
  have always differed in it: **give your run `< /dev/null` too.**
- **libX11's `locale.alias`:** two names spelled in Latin-1 keep a colon
  that the build's `sed` was to remove. GNU sed does not match a byte that
  is not UTF-8 when the locale is UTF-8 (tried: `C` removes it, `C.UTF-8`
  and `en_US.UTF-8` do not). The old file is the one of a `C` locale; why
  the old build had one is not known. If the locale on the Mac comes to a
  decision, this is the one output seen to depend on it.
- **Because the tree was built from nothing, not because of the
  environment:** `.git` directories that the old clones had (now a pack
  and a `.ref` file; dtc's version string lost its commit); the host GCCs
  have no private copy of an X11 header, which the ones rebuilt alone on
  2026-12-20 had made from a stack that was already full.

**Three defects it showed, none of them about variables** (they are in
`pkgmgr-rebuild-triggers-review.md`):

- glibc builds `memusagestat` against the libgd of the SYSTEM when one is
  installed (it was not in September, it is now).
- What GCC keeps as "fixed" headers depends on what its stack holds when
  it is built.
- Builds that run our Python write its bytecode into the installs of
  `host_python` and `host_meson`, which so change after they are recorded.

**After that, the same day** (commit `9ee69b31f` and the ones before it): seven
more defects of the same family were fixed, all of them about what a build
takes from its host: see `pkgmgr-rebuild-triggers-review.md`, "The third
round". What it changes for you:

- **A build has `/dev/null` on its standard input by itself now**; the
  `< /dev/null` of the script does no harm.
- **`PYTHONDONTWRITEBYTECODE=1` is in the list.**
- **An install that is refused comes out again, and a failed rebuild puts
  the old install back**: before, it could leave one inside the other.
- The recipes that changed (glibc, binutils, our Python, QEMU, a new
  `host_zstd`) are of the host stacks, which are built on Linux only: by
  reading, nothing becomes stale on a Mac. `--check-for-updates` says.
- One more is coming with the next rebuild of the CI images: the host's
  ncurses without gpm. It WILL make `host_ncurses` stale on the Mac, and
  `host_mconf` is then installed again by hand (`-s host_mconf -f`).

**And a fourth round** (commit `f6cf80b00` and the ones before it; the same
document, "The fourth round"). What it changes for you:

- **A build starts from its sources**: what a stopped or failed build left
  in `staging/` is removed by the next build of the same package, and no
  longer cleaned and reused. A second attempt extracts again.
- **What the system's compiler builds takes its compiler from one owner**
  (`scripts/pkgmgr/system_compiler.rb`), which says the CPU on Linux and
  FreeBSD. **On macOS it says none**, so the compile flags there are what
  they were. The recipes that changed so far are of the host stacks, which
  are built on Linux only: by reading, nothing becomes stale on a Mac.
- With the next rebuild of the CI images, mtools, ncurses, mconf, elfhack
  and gtest change to take their compiler from that owner. Their recipes'
  text changes, so they WILL be stale on the Mac too, with the same flags as
  before. cmake is then told its compiler by `CC`/`CXX` in the environment
  and no longer by `-DCMAKE_C_COMPILER`: worth one look at `cmake.log` of
  elfhack and gtest, that the compiler found is the one `$CC` names.
- With the same rebuild, U-Boot's make is told `HOSTCC` by that owner, for
  the `mkimage` that Tilck's riscv64 build runs: `uboot` WILL be stale where
  riscv64 is built. Its host tools were compiled by `cc` and are then by
  what `$CC` names, or gcc: on a Mac that is one more thing to look at in
  its build log, and then a riscv64 boot through U-Boot
  (`run_all_tests -c --boot loader`).

**And a fifth round** (commit `708abab24` and the ones before it; the same
document, "The fifth round"). It is about what a run leaves that is stopped
or killed, and it is the part of all this that depends most on the system:
none of it was run on a Mac. What to check there, beyond the suite passing:

- **Signals and process groups** (`scripts/pkgmgr/program.rb`,
  `stops.rb`). Every program of a build is started in a process group of its
  own, is asked to end on INT, TERM, HUP or QUIT and killed after five
  seconds, and inherits the lock of its build as an open file
  (`File#flock`). Start a build of something that takes a minute, press
  Ctrl-C, and look: one line, `*** Interrupted ***`, exit code 1, no `make`
  or compiler left (`ps`), and the same build starts again at once. Then
  Ctrl-Z and `fg` in the middle of a build: all of it stops, and goes on.
- **The tests of `tests/test_program.rb` send real signals**, each to one
  process that the test started. They were written to use Ruby's own
  primitives only; if one fails or hangs on a Mac, that is a finding, with
  the test's name and the seed (the first line of the run says `SEED=<n>`).
- **An install is whole when it has its `.build_inputs`.** Every install
  made before has it, so nothing changes state. If
  `--check-for-updates` now names an install under `NEEDS_REBUILD` that was
  fine before, look whether that file is there.
- **`-s <pkg> -f` no longer removes first**: the old install goes under
  `staging/replaced/` and is back if the build fails.
- With the next rebuild of the CI images, busybox gets a patch (the check
  for ncurses of its menu) and WILL be stale on the Mac too.

## Results on macOS

(yours)
