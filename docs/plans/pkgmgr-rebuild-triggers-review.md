# When the package manager asks for a rebuild: a review

Asked by the owner on 2026-12-25, after the check flagged 18 host installs
(six GCC versions among them) only when clang was the host compiler: "make
sure that we're rebuilding packages only when it's needed".

**Status:** review done. Decided by the owner on 2026-12-25: the rule on the
host libraries (R2) is not a bug and stays as it is. R1, M1 and M2 are
fixed (`2d6ad5c10`, `83aea2284`, `5c22fac93`), with no install rebuilt. M3
is answered: two gaps, both waiting for a decision. See "What was done".

## The short version

- **One confirmed bug:** four recipes contain the command of the host
  compiler, as a path. The digest of the recipe, which decides whether an
  install is stale, then depends on `$CC` and on where the compiler is. The
  same installs read as current with gcc and as stale with clang, and a
  rebuild under one makes them stale under the other.
- **The rebuild of every host install on 2026-12-20 was most likely not
  caused by a recipe.** The recipes of the host GCC last changed in
  September. On 2026-12-12 a system update replaced glibc, zlib and zstd,
  and by a rule that is there on purpose every install that links a host
  library is stale after that: 14 installs here, six GCC versions and
  binutils among them. That rule is the biggest source of rebuilds on a
  rolling distribution, and whether they are needed is the owner's call.
- **Two cases where a rebuild is needed and nothing says so:** the content
  of `other/busybox.config` (and of u-boot's files) is not part of what an
  install was built from; and CMake asks about the architecture of the
  environment, not the one being configured.
- **Where it stands, 2026-12-26:** all of the above is fixed, but the rule
  of the host libraries, which the owner keeps. A second round fixed seven
  more defects found on the way, the environment of a build among them. A
  third was about what a build takes from its host when it is there, and a
  fourth about the CPU that a host build is for (the first x86-64, by the
  owner's decision, said by one owner) and about what a stopped build
  leaves. What is open is at the end of each round's section.

## What decides that an install is stale

`Package#build_inputs_state_of` compares the record beside the install
(`.build_inputs`) with what the tree says now:

| Input | How it is compared |
|---|---|
| the recipe | a digest of the build steps, as they read at the install's coordinates |
| the patches | a digest of each `.diff` under the package's patch directory |
| the sources | each cache file with its pinned hash |
| the host's libraries the binaries link | the path and the digest of the content of each file |

An install with no record, or with a record of a format that cannot be
compared (2 or older; today's is 5), is stale too.

## Rebuilds that are not needed

### R1. The command of the host compiler is in the recipe (confirmed)

- **Where:** `Package#host_compiler_gnu17` (`CC=<command> -std=gnu17`, used
  by the host GCC and by gmp, mpfr, mpc and isl), `elfhack.rb` and
  `gtest.rb` (`-DCMAKE_C_COMPILER=<command>`).
- **What the command is:** `HOST_CC_CMD`, a constant read from `$CC` and
  made canonical with `realpath`. Here: `/usr/bin/gcc`, or
  `/usr/bin/clang-23` with `CC=clang`. On Debian and Ubuntu the real path
  of `gcc` has the major version in it as well.
- **What happens:** with gcc the check is silent; with `CC=clang` it says
  `NEEDS_REBUILD host_elfhack host_gcc host_gmp host_isl host_mpc
  host_mpfr`, and the dry run of `--rebuild` lists 18 installs. Nothing was
  rebuilt to try the other half; by reading, a rebuild under clang writes
  records that are stale under gcc.
- **Who meets it:** the build generator `clang_wconv` sets `CC=clang` for
  CMake, CMake runs the check, and the configure stops. That configuration
  has not configured here for that reason, also right after the rebuild of
  2026-12-20. On a distribution where the path has a version, an upgrade of
  the system compiler does the same to every machine.
- **The host compiler is in the path only for the tier that says so.**
  Building one host tool with two host compilers is supported: a package
  of the `:compiler` tier (gtest, for the C++ ABI) installs under
  `<distro>/<host-cc>`, here `omarchy/gcc-16.2.1`, and clang would get a
  directory of its own. The host GCC, its four prerequisites and elfhack
  declare the `:distro` tier, which says that the compiler does not matter:
  one install under `omarchy/any`, whoever built it. Their recipes then
  contradict their own tier by hashing the compiler's path.
- **Why it is a bug and not a choice:** these installs live at coordinates
  that do not name the host compiler (`linux-x86_64/<distro>/any`). The
  design already says so twice: a recipe names a file of the tree as
  `$SRC/...` and python as `$PYTHON`, "machine-independent in the digest";
  and the digest "may depend on the sources and on nothing else". The host
  compiler was left out of that. For gtest, whose coordinates do name the
  compiler, the path is redundant.
- **The fix:** two tokens, `$HOST_CC` and `$HOST_CXX`, expanded when a
  build runs, as `$PYTHON` is. The digest then says "the host compiler",
  not which one.
- **Without a rebuild:** the change moves the digest of those recipes. A
  record of today's format that matches the digest computed the old way,
  with the command of the compiler that is checking, is proved current: it
  is rewritten with the new digest, as records of an older spelling already
  are. Only a record that matches neither is stale.

### R2. A host library that changes makes every install that links it stale

- **The rule,** from `system_libs.rb`: an install of the tiers that link
  the distribution's libraries records each library file with the digest
  of its content, and is stale when a file changed or is gone.
- **What it costs here:** 14 installs record host libraries: the six host
  GCC versions, binutils, python, ninja, gperf, ncurses, mtools, mconf and
  elfhack. All 14 link `libc.so.6`.
- **How often:** this machine's package log shows glibc replaced on
  2026-10-17 and on 2026-12-12, both times a newer snapshot of the same
  release, 2.44. The second update also moved zstd from 1.5.7 to 1.6.0.
  Seven installs link it, and they record the file behind the name: for an
  install built before the update that file, `libzstd.so.1.5.7`, is gone,
  while the name it loads, `libzstd.so.1`, is still served.
- **The rebuild of 2026-12-20:** every host install here carries that
  date, eight days after the second update. In git, the recipes of the
  host GCC and of its prerequisites last changed on 2026-09-13. So the
  update is the most likely trigger; what the check printed that day was
  not kept, so it cannot be proved.
- **Is the rebuild needed?** For the binary to run, no: a program built
  against an older glibc runs on a newer one, and a library that keeps its
  name keeps its interface. It is needed only if "installed" has to mean
  "built against exactly these files", which is what the rule says today.
- **Decided: A.** The options were:
  - A. Keep the rule. Every system update that touches glibc costs six
    GCC builds.
  - B. Stale only when the install can no longer run: a name it loads is
    not served any more. The content and the file behind the name may
    change.
  - C. As B, and a flag for who wants the strict reading:
    `--rebuild --against-host`.
- **2027-01-01: the rule stays, and a build of Tilck does not pay for it.** An
  update of glibc made the 14 installs stale again, and no build could be
  configured until all of them were built again, six GCCs among them, while a
  build uses four of the 14 (ncurses, mtools, elfhack, and mconf for the
  menus). The owner: "Stale qemu host stacks and their dependencies do not
  affect Tilck's build". So each host package has a flag now that says whether
  a build uses it (`needed_by_tilck`), and CMake asks with
  `--needed-by-tilck`, which leaves the others out. Without the option the
  check, `--rebuild` and `-l` are as before. See "What a build of Tilck uses of
  the host's packages" in `docs/package_manager.md`.

### R3. What was looked at and is fine

- The format of the records: formats 3, 4 and 5 (today's) are compared
  with each other; only a record of format 1 or 2 is stale by its format.
- The other values of the machine that recipes use (the name of the host
  architecture, of the operating system) cannot differ inside one tree.
- The paths of the tree: recipes name them by token.

## Rebuilds that are needed and not asked for

### M1. The content of a configuration file

- A recipe copies `other/busybox.config` with a step that names the file
  as `$SRC/other/busybox.config`: the digest has the name, not the content.
  The comment on `Package#build_files` says that busybox and u-boot add
  their configuration to the inputs; no package overrides that method.
- Seen on 2026-12-25: with a changed config, `--rebuild -d` said that
  every install was built from the sources we have. Only CMake's own
  comparison of the two files notices, for busybox.
- **The fix:** those packages declare the files in `build_files`, as the
  comment says.

### M2. CMake asks about the wrong architecture

- `CMakeLists.txt` runs `--check-for-updates` with the environment as it
  is. Configured with `-DARCH=riscv64`, as `CLAUDE.md` shows, the check
  runs for i386: a package that only riscv64 has is not looked at. The
  u-boot of riscv64 was stale until it was rebuilt on 2026-12-25 (its
  recipe had changed in November), and every riscv64 configure done that
  way was silent; with `ARCH=riscv64` in the environment it stopped.
- **The fix:** CMake passes the architecture and the board it configures
  for. With R1 fixed, the compiler it was started with no longer matters.

### M3. Not verified

- Whether an install is stale when a package it was built against was
  rebuilt from a different recipe. By reading, only a missing one is
  reported (`NEEDS_INSTALL`).
- Whether a variable of the environment at build time (`CFLAGS`, for
  example) can change an install without a trace.

## What is proposed

1. R1, M1 and M2, by an agent, under the package manager's own rules: the
   model says the right answer first, the exhaustive lane finds every
   instance, and a mutant proves that the tests would notice a recurrence.
   No install is rebuilt by the fix.
2. R2: the owner's decision between A, B and C.
3. M3: two questions to answer before or with step 1.

## What was done

- **R1, `2d6ad5c10`.** The recipes name the compiler as `$HOST_CC` and
  `$HOST_CXX`, expanded when a build runs. Records get a new format, 6. A
  record of format 5 or older is read, never rewritten: its digest is
  computed again from today's steps with a command in place of the token,
  trying the compiler that asks and the names of the one that built the
  install (its `.install` says which). A match proves that every other word
  of the steps is the same; with no match the install is stale, as before.
  A lint rule and a test that renders every recipe as another machine would
  keep it from coming back.
- **M1, `83aea2284`.** The files of the repository that a recipe reads are
  found in its steps, not declared, so no recipe can forget one: busybox,
  u-boot and the host's `mconf` (which declares that the content of
  busybox's config does not matter to it). For a record from before, the
  copy that the install kept is compared with the file as it is now.
- **M2, `5c22fac93`.** CMake passes what it is configuring (the root of the
  toolchain, the architecture, the board, the version of the cross
  compiler, the host compiler) to every question it asks.
- **Seen on the real tree, with read-only runs:** the check is silent for
  i386, x86_64 and both riscv64 boards, with gcc and with clang; the dry
  run of a rebuild under clang says that every install was built from the
  sources we have (it listed 18 before). With `CONFIG_ASH_JOB_CONTROL=y`
  in a scratch copy, the check names busybox and the dry run lists its
  four installs and nothing else. `clang_wconv` configures.
- **Know before a rebuild:** a new build writes a record of format 6. A
  checkout from before these commits reads such an install as stale.

## M3, answered

- **A package that was built against another one is not stale when that
  one is rebuilt from a different recipe** (tried in a test tree). It
  matters for what is linked statically: vim with ncurses, `mconf` with the
  host's ncurses, the host GCC with gmp, mpfr, mpc and isl. A way to fix
  it: a line per dependency with the digest of its recipe, files and
  sources. The cost: a change in gmp's recipe rebuilds the GCCs. **Decided
  by the owner on 2026-12-26: no.** A rebuild of a dependency does not make
  what was built against it stale.
- **The variables of the shell reach a build and leave no trace** (tried):
  `CFLAGS`, `LDFLAGS`, `CPPFLAGS`, `PKG_CONFIG_PATH`, `MAKEFLAGS`. The
  record is the same and the check is silent. An exported `MAKEFLAGS=-j20`
  would also build tcc in parallel, which its recipe avoids on purpose (by
  reading). **The owner on 2026-12-26:** "I thought each build started with
  the same env and had a rock solid way to expose new env variables to a
  build." So this is a defect against the intended contract, not a choice:
  a build starts from a fixed environment, and everything else comes in
  through what a recipe and its dependencies declare. Fixed in
  `fa8818245`: see below.

## Found after the review, and fixed

- **`-a` and `-b` were accepted and ignored by `--check-for-updates`,
  `--rebuild` and `--upgrade`.** Fixed in `4730a3c18`. The three look at the
  installs of the target: the arch and board of the call, with `-a` and `-b`
  in their place; `-b ALL` is every board of the arch, `-a ALL` every arch at
  every board. An install is of a target when its package builds for it and,
  for a target package, when it is at the coordinates that an install made now
  would take. So an i386 configure does not stop for a busybox of riscv64, and
  `--rebuild` no longer takes away an install made by another version of the
  cross compiler.
- **Under clang, `$HOST_CXX` was the C driver.** Fixed in `a1a721765`: a
  command keeps its name, and only its directory is made canonical. `clang-23
  hello.cpp` does not link; `clang++` does (tried in the sandbox). Older
  records are read as before: what they said was the file behind the command.
- **A patch for one architecture made the installs of every architecture
  stale.** Fixed in `f424e2ced`: a record names the patches applied to that
  install (format 7). In a record of format 6 or older, the lines about the
  patches of another architecture are passed over. No record is rewritten.
- **The build of freedoom was not in its digest.** Fixed in `b0cdd92c2`: it
  has a recipe as every other package. The installs made before are current:
  the empty recipe they recorded stands for the steps that ran then
  (`former_recipes`). A real install in a test tree is the same file, byte by
  byte, as the ones in use.
- **Every run created directories in the toolchain.** Fixed in `9912e33bf`: a
  question and a dry run create nothing, and a law of the test suite compares
  the whole tree around every question.
- **A change of a recipe, a patch or a config did not make `make` run CMake
  again.** Fixed in `dcd4eda12`: CMake asks the package manager which files
  its answer depends on (`--list-inputs`, 0.2 s) and makes them its configure
  dependencies. Tried in a real build directory: nothing changed, no
  configure; a recipe touched, one.
- **The variables of the shell reached a build.** Fixed in `fa8818245`:
  `BaseEnv` (`scripts/pkgmgr/base_env.rb`) is the list of what a build starts
  from, each variable with its reason: `LANG` and `LC_ALL` (`C.UTF-8`), `TERM`
  (`dumb`), `GIT_CEILING_DIRECTORIES`, and from the shell `PATH`, `HOME`,
  `TMPDIR`, `DEVELOPER_DIR`. Cargo also gets its own directories and the
  proxy; `-C` also gets the terminal. A lint rule refuses a read of the
  environment outside its owners. Tried with real builds of twelve small
  packages in a test tree, from a bare shell and from one with about 25
  hostile variables: the same records, and no program of a build saw one of
  the variables.

## Still open

- **The fixed environment was not tried with the big builds**: the host GCC,
  glibc, QEMU, the GTK stack, and anything built with cargo or meson. That
  part is by reading. A variable that one of them needs and no longer gets
  fails the build, loudly.
- **`C.UTF-8` on macOS is not verified.** It stays the value: the bootstrap
  has exported it since April for a shell with no UTF-8 locale, so CI has
  always built under it, and every host stack here was built under a UTF-8
  locale. Where it does not exist it behaves as `C`, with warnings. To check
  on a Mac before the long build: `locale -a | grep -ix c.utf-8`, and
  `LC_ALL=C.UTF-8 perl -e1`.
- **What the stack's toolchain adds to a build is not in the digest**: what a
  dependency publishes through `with_stack_toolchain` (ninja's variables), and
  the variables of `with_cc`. What a recipe names of a dependency is. Open,
  for the owner.
- The bootstrap's own build of Ruby, in bash, still runs in the shell's
  environment (by reading).
- `-C busybox` fails on this host, before these changes too: its ncurses probe
  no longer compiles, and only `host_mconf` has the patch (tried). `-C`
  ignores `-a` (tried), and for the second board of riscv64 it seems to act on
  the install of the first (by reading).
- After a version bump, `--upgrade` leaves the old install and the check keeps
  answering 2 until it is uninstalled (tried).
- A package of more than one architecture, like gnuefi, is in no shape of the
  exhaustive lane: planner and model disagree on its marks and on its rebuild
  (tried).
- `--autoremove` and `--clean` accept `-a` and `-b` and ignore them;
  `--contrib -d` runs the bash `install_packages` in a dry run; a malformed
  record ends in a NoMethodError; `scripts/dev/claude/restamp` calls a method
  that no longer exists; the example of a new package in the reference passes
  `url:` where `source:` is taken (all by reading).
- **A second review of the list of variables, on 2026-12-26, before everything
  is rebuilt.** Three were added: `GIT_TERMINAL_PROMPT=0` (the fixed
  environment had dropped the one that the fetch sets, and the configure of
  QEMU 9.2, 10.2 and 11.1 runs git), `PYTHONNOUSERSITE=1` and
  `PIP_CONFIG_FILE=/dev/null` (what `HOME` would let into our Python and into
  QEMU's virtual environment). The rest of the list stood.
- **Three QEMU builds use the network**, since before these changes (read in
  the logs of the installs): 9.2, 10.2 and 11.1 clone `dtc` from gitlab during
  configure, at a commit that QEMU's own wrap file names; 11.1 also installs
  `wheel` from PyPI, with no pin. They get no proxy. The fix is to give them
  both from the cache and to pass `--disable-download`: it changes those three
  recipes.
- The check of the host's Rust before a build asks `rustc` in the shell's
  environment, and the build runs in the fixed one: a user who selects a
  toolchain with `RUSTUP_TOOLCHAIN` and has no default passes the check and
  fails at librsvg.
- A `CC` in the shell reaches only the recipes that name `$HOST_CC`. binutils,
  glibc, the host's ncurses, mtools, ninja and gperf take the `gcc` or `cc` of
  `PATH`, as they do with no `CC` set.
- Not variables, and not fixed: the umask (it reaches `vr.tgz`, which is in
  the image), the stdin of a build step (a prompt would wait unseen;
  `/dev/null` would make it an error), `~/.cargo/config.toml`, and the dates
  and names that some builds write into what they build. A log does not say
  which environment its step had.
- **Everything was rebuilt with the fixed environment on 2026-12-26**, in a
  fresh tree, from a shell with 229 variables: the four targets and the six
  host stacks, 352 installs, about 80 minutes, no failure. Tilck built with it
  passes its tests on i386 and riscv64. The whole of it, and the comparison
  with the tree from before, is in `pkgmgr-build-env-macos-handoff.md`,
  "Results on Linux".
- **Found by comparing the two trees, and open:** glibc builds `memusagestat`
  against the system's libgd when the host has one (`--without-gd` would say
  no: it makes the six glibcs stale). The "fixed" headers of a host GCC depend
  on what the stack holds when it is built: one rebuilt alone in a full stack
  keeps a copy of an X11 header. Builds that run our Python write bytecode
  into the installs of `host_python` and `host_meson`. And the stdin of a
  build step decides one check of ncurses' configure (a define that no code
  uses).
- **The "fixed" headers of a host GCC: left as they are, the owner's decision
  of 2026-12-26.** GCC keeps a corrected copy of some headers of its stack and
  reads it before the real one: GCC 11 to 15 have copies of glibc's
  (`pthread.h`; 11.5 also files under `bits/` and `sys/`), and one built alone
  into a full stack also has one X11 header that nothing on Linux includes.
  Turning that step off would change what five compilers compile against, and
  on GCC 11 its own `limits.h` is installed by the same step. What follows
  from leaving it: **when the version of glibc changes in a stack, the GCC of
  that stack is rebuilt too**, since it would go on reading its copies of the
  old glibc's headers; the package manager does not ask for it, by the rule
  that a rebuilt dependency makes nothing else stale.

## The third round, 2026-12-26: what a build takes from its host

Found by comparing the tree rebuilt from nothing with the one before it,
and by the sweeps that followed. All of it is in the tree in use: the
installs it made stale were rebuilt the same day.

### Fixed

- **glibc built a program against the system's libgd** when the host had one.
  `--without-gd` (`7fb62b128`).
- **The portability audit passed that program.** It asked the loader in a way
  that ends, with no output, at the first library that is nowhere, and read
  the silence as nothing to check. It asks as `ldd` does now (`faf7d2f4d`): on
  the tree of that morning it finds that one program, six times, and nothing
  else.
- **The standard input of a build was the one of whoever started the package
  manager.** ncurses' configure makes one check more when it is no terminal,
  and a program with a question would wait unseen. A build has `/dev/null`, by
  the same owner as its environment; the menu of `-C` keeps the terminal and
  the build after it does not (`38520042f`).
- **An install that was refused after it was moved into place stayed there**,
  and a rebuild put the old install back inside of the new one; gnuefi, which
  writes its installs where they go, did it with no refusal at all. Now what a
  build writes over goes aside through one undo of the executor's, and comes
  back on any way out but an accepted install; the records are written last
  (`80e4f78a6`).
- **Builds wrote Python's bytecode into the installs of our Python and of
  meson.** `PYTHONDONTWRITEBYTECODE=1` in the list (`c8a0cd603`).
- **QEMU 9.2, 10.2 and 11.1 cloned dtc while they were configured, and 11.1
  took `wheel` from PyPI with no pin.** dtc is a second source of the package
  at the commit that QEMU names, `wheel` is one of the wheels of our Python,
  and from 8.2 on configure is told `--disable-download`, with the libfdt of
  its own tree (`277d77590`, `87b7399af`). QEMU 11.1 was built with no
  network.
- **binutils and the host GCCs took the host's zstd** when it had one, and
  were stale at each update of it. `host_zstd` is a package of ours, static,
  that publishes nothing, since the whole stack depends on the compiler and
  QEMU would find it; binutils names it (`0cf2bf221`). The same commit says no
  to debuginfod, which had brought 25 libraries of the host into readelf and
  objdump, and to msgpack; and `9ee69b31f` to libfl. What binutils links of
  the host went from 30 libraries to the C library alone.

### Ready, and held back

- **The host GCCs with our zstd**: it waited for two decisions about the same
  recipe, so that the six were rebuilt once. Both were taken, and it went in
  with the fourth round, below.
- **The host's ncurses without gpm** (local branch `exp-containers`): it is in
  the default set, so the images of CI have one from the old recipe and every
  kernel job would stop at configure. It goes in with the next rebuild of the
  images, as `other/busybox.config` does. `host_mconf` has that ncurses linked
  in and is installed again by hand then.

### Open

- The dry run of `--rebuild` does not name a NEW dependency that the real run
  installs (seen with `host_zstd`), and installs it as `pinned`.
- `-s <pkg> -f` removes first, so a refused build leaves nothing where the old
  install was: it is what the option says, and unlike `--rebuild`.
- Two package managers that build different packages of one stack at the same
  time are not safe: the sysroot has no lock.
- More that a configure takes from the host when it is there, by reading: QEMU
  from 8.2 compiles its device trees with the host's `dtc` program, and
  records the host's `gdb`; fontconfig's tests find json-c through the host's
  cmake, which the stack does not hide as it hides pkg-config; the X libraries
  would build more documentation with `xmlto`; glibc and GCC install info
  pages because the host has `makeinfo`; ninja would regenerate its lexers
  with `re2c`.
- GCC 16.2 does not give the same code twice for three functions of QEMU's
  riscv64 translator (seen in two builds from the same sources).
- gnuefi for i386 needs the x86_64 cross compiler and does not declare it; a
  build that raises ends in a traceback with `-s`; after a version bump, `-u`
  recomposes the sysroots without the old version (the last by reading).
- `wheel` 0.45.1 has an advisory about `wheel unpack`, which nothing here
  runs; the versions after it need a package more.

## The fourth round, 2026-12-26 and 27: for which CPU a host build is, and what a stopped build leaves

It began with the two decisions that the host GCCs waited for, and went on
to a question that the experiments for them raised: an install under
`linux-x86_64/` is meant to run on every x86-64 machine, and some did not.

### Fixed

- **The host GCCs are built with our zstd** (`d6d375d38`), **keep no copies of
  their stack's headers** (`3f392a32e`: `--disable-fixincludes` from 13 on, a
  patch of `mkfixinc.sh` for 11.5 and 12.5, and a postcondition), and **have
  the C++ runtime inside and no `libcc1`** (`989d0000d`), so that no program
  of a GCC links the host's libstdc++. The record of what a GCC links of the
  host no longer asks the host's loader about the runtime it carries for its
  stack (`de338b79e`).
- **gmp, isl and libffi were built for the CPU of the machine that built
  them.** gmp's configure reads the CPU and takes its assembly and its
  `-march`: the gmp inside every GCC here was a Nehalem's, with SSE4 in its
  copy and division routines, and stopped at an illegal instruction on a CPU
  without it. isl and libffi asked the compiler for the local CPU
  (`--with-gcc-arch`). gmp is told the plain triple, the other two are told
  no CPU (`8e915aa68`, `83d556038`, `4e578fa44`).
- **Everything that the system's compiler builds took the distro's default
  CPU.** That default is the first x86-64 here, and a later one on some
  distros. With a compiler made to default to x86-64-v3, binutils, zstd,
  ninja, gperf, mtools, ncurses, mconf, elfhack, gtest and glibc came out
  with AVX. There is one owner now, `SystemCompiler`: a recipe asks it for
  its compiler and gets a command that says the CPU, and a test walks the
  steps of every recipe, as each kind of host reads them, and fails on one
  that is not told, that names a compiler itself, or that says a `-march`, a
  `-O` or a `CFLAGS` of ours (`78461114a`, `0a5b10fd0`). The flags are in
  `other/toolchain_conf`, by machine. gmp's configure added `-march=k8` after
  them, the one x86-64 with 3DNow!: those lines go (`9cc8e4cf9`).
- **fontconfig cloned a gperf**, from a branch, with no pin, each time it was
  built: its source says where to get one when none is on `PATH`, and the
  option that we give meson is about libraries, not programs. It declares
  our gperf (`942533b30`). The logs of every install were searched: nothing
  else but the three packages in Rust fetches while it builds.
- **meson was told not to fall back, and not that it may not download.** The
  first is about libraries only. Every package that meson configures has
  `--wrap-mode=nodownload` now (`ac3287579`), and a test holds each recipe to
  it: a library or a program whose source would have to be fetched stops the
  build. meson takes one mode, so what the old one stopped and this one does
  not is a fallback to a source that is in the tarball already; of the
  eighteen archives one has such a source, fontconfig's `libintl`, which our
  options do not ask for. It made the 19 packages stale in every stack, 114
  installs, which were built again.
- **dbus had its X11 autolaunch or not by the moment it was built**: it looks
  for libX11, which its recipe does not declare. Built from nothing, dbus
  comes before libx11 and has none; built again later, it has it. The recipe
  says no (`f6cf80b00`), and a dbus built again is the one in use, bit for
  bit.
- **A build took the tree that a stopped or failed one left** in staging, to
  save an extraction. The tree could be patched already (every later build
  failed, until somebody deleted it), pruned, without its subsources, or
  complete and for another architecture: a micropython stopped when it was
  built for i386 was installed for riscv64, and the check said ok. A build
  starts from its sources now, whatever is there (`b8c49ab12`).

### Measured: the CPU level and the optimization of the compiler itself

GCC 16.2.0 and all that is in it (binutils, gmp, mpfr, mpc, isl, zstd) were
built three ways, and each compiler built the whole gcc-16.2.0 stack up to
QEMU 11.1, 43 packages, on 20 jobs. The three emit the same code: the stacks
are the same bytes but for the files that differ between any two builds.

| built for | wall | CPU | the 40 packages in C and C++ | code of `cc1` |
|---|---|---|---|---|
| x86-64, `-O2` (mean of 2) | 434.4 s | 2745.9 s | 249.5 s | 32.9 MB |
| x86-64-v2, `-O2` (mean of 2) | 431.5 s | 2740.2 s | 246.7 s | 33.2 MB |
| x86-64-v2, `-O3` (1 run) | 434.7 s | 2766.6 s | 246.3 s | 37.1 MB |

Two runs of one compiler differ by 0.4% in wall time and up to 0.7% in CPU
time. Pinned to one core, on six large files, the v2 compiler executes 0.3%
fewer instructions than the plain one and takes 0.08% less CPU time, which
is inside the noise of a run. v2 puts 11,838 instructions that a plain
x86-64 does not have into the 7.6 million of `cc1`, 43% of them in zstd.

**The owner's decision: the first x86-64, and the level of optimization that
each package's own build chooses** (`-O2 -g` for GCC). No `-O` of ours
anywhere; no profile feedback.

### Held back, for the next rebuild of the CI images

On the local branch `exp-containers`, over the two that waited already (the
host's ncurses without gpm, `other/busybox.config`): **mtools, ncurses,
mconf, elfhack and gtest take their compiler from `SystemCompiler`, and so
does the bootstrap's Ruby.** Every host builds these five and the images
hold installs of them, which the change makes stale, and CMake refuses a
stale tree. Until then the test names the five as not yet held to the rule,
and fails if one of them is.

**U-Boot's `mkimage` is there too.** U-Boot is a package of a target, and
its build compiles programs of the host with the system's compiler; one of
them, `tools/mkimage`, stays in the install, and Tilck's build for riscv64
runs it from there. Its make is told `HOSTCC` by the same owner, and the
test reads from each board's `board_bsp.cmake` which program makes its image,
so that the next package of that kind is seen. Its install is in the riscv64
image, so it waits with the others.

### Open

- The boot package of the LicheeRV Nano leaves a `mkimage` of the same kind,
  and takes the distro's default CPU still: it is built by the vendor's
  scripts, whose makefiles say `HOSTCC = cc` and pass on no compiler. It
  would take a patch of those, or a `MAKEFLAGS` in the recipe (not tried on
  the vendor's build), and can be booted on the real board only. **The owner
  accepts it (2026-12-27): the support of that board is second tier.** The
  helpers that busybox, ncurses, tcc and micropython leave in their installs
  are not run by anything once the package is built, but for the menu of
  `-C`.
- glibc links pieces of the distro's own static libgcc, built for whatever
  CPU the distro chose.
- A change of `dep_list` alone makes no install stale: the digest is of the
  steps. fontconfig was built again in a copy and is the same, bit for bit.
- pixman finds glib and libpng when it is built again in a stack that has
  them, and did not when the stack was built from nothing; its files are the
  same. More packages may look into the sysroot for what they do not declare:
  only what changed an install was followed up.
- By reading: a stopped build of the bootstrap's Ruby leaves a `source/` that
  the next one stops at; `--clean` leaves `staging/`. gnuefi builds in its
  final place, so two sentences of the manual on atomic installs do not hold
  for it.
- The bootstrap's Ruby does not build against OpenSSL 4. mconf is compiled
  without `-O2`, since our include flags replace busybox's `HOSTCFLAGS`.
- QEMU 6.2 was not built again with the corrected headers of GCC 11.5: it is
  not stale, and one of its files (`nbd/client.c`) would compile to other
  code.

What this list had about a build that is stopped or killed, about `-s -f` and
about dbus is in the fifth round, fixed.

## The fifth round, 2026-12-27: what a run leaves that is stopped or killed

The fourth round ended with a list of ways in which a run that did not come
to its end left the toolchain in a state that the next one could not repair,
or did not see. The owner asked for all of them to be fixed, and set the
rules.

### The owner's rules

- **An install says of itself that it is whole**, with a file that is written
  last. One without it is repaired by removing it and building it from its
  sources. The file is `.build_inputs`, which was the last one written
  already, and which all the 353 installs of the tree have: nothing had to be
  migrated.
- **A signal that we can handle leaves nothing half done; only a `SIGKILL`
  ends the run at once.** A stop that comes during a removal waits for it and
  for the sysroots.
- **The old install is deleted only when the new one is accepted**, for
  `-s -f` as for `--rebuild`, and whatever is left under staging is bounded:
  one tree of a build and one old install for each package and version.
- **A download that is stopped says so**, and the next run resumes it.

### Fixed

- **A record is written whole, or not at all** (`69f522517`), **a sysroot is
  never seen in part** (`ae01435ec`: composed beside the old one and renamed
  in), and **a removal takes an install out whole** (`a6e0b8297`: renamed out
  to staging and deleted there). A run killed during an uninstall left a part
  of an install that read as whole: 8 files of 24.
- **`-s A -s B -f` built in an order that missed a dependency behind an
  installed package**, and stopped at a traceback with eleven packages
  removed and not built (`8f186d888`). What fails is said in one place,
  whatever the command line was (`938a21a00`).
- **dbus says no to libaudit** (`28f26297b`), as to X11: it would have taken
  it from the sysroot the day a package brought it.
- **Every program of a build is started in one place** (`1cfa9e9c1`,
  `program.rb`), in a process group of its own. **A signal to the package
  manager alone ends its `make` and all that is under it** (`68c90ac22`):
  asked to end, and killed after five seconds. Before, the `make` ran on with
  the lock free. The lock of a build is held by its programs too
  (`2f9f450e9`), so after a `SIGKILL` of the package manager the next build
  waits for what still runs. Ctrl-Z stops the build and not the package
  manager alone (`05509f184`).
- **Wherever a stop comes, what is there is the old install or the new one,
  whole** (`6e0331c87`). A test puts a Ctrl-C after every rename, move,
  deletion, check and record of a rebuild; three places broke: a second
  Ctrl-C while the old install was put back, a stop between moving the old
  tree aside and noting it, and one between the sysroot's acceptance and the
  install's, which were two instants and are one.
- **A stop ends the run in one way** (`bb26640bf`, `stops.rb`): one line,
  exit code 1, no traceback of Ruby, in every mode. A signal that was ignored
  before the start stays ignored, in the build step too.
- **A download that is stopped is no failed install** (`da3bb0f34`): a line
  names the file and the bytes that are kept, and the next run asks for the
  rest. A file that was complete and not yet renamed was thrown away and
  fetched again: it is recognized and held to its pin.
- **A stop in a removal waits** for the removal and for the sysroots
  (`7b78692e0`): 0.04 seconds for the largest install, 2.3 for the six
  sysroots. Before, a stop between the rename and the empty directories left
  a stack that the next composition refused.
- **An install is whole, or it is not installed** (`2d23bef8b`, `whole.rb`).
  While an install is built again its place is held by its `.install` alone,
  so a killed build leaves something for the check to report
  (`NEEDS_REBUILD`) and to build again as what it was: a pinned version stays
  pinned, and a package asked for by name is not made a dependency.
- **The old install that a killed build had set aside comes back**
  (`b3532245b`), at the next build of the same package and version, before
  anything else. A sysroot with links to what is gone is composed by the next
  run that writes.
- **`-s -f` replaces, and does not remove first** (`758873299`). The lane
  found on the way that `-s A X -f`, where A pins X at another version than
  its default, removed X's default version and never built it again.
- **`-C` holds the build while it rebuilds**, from the end of its menu, and
  enters the install of the board that was asked for (`6685e4fcf`): with
  `BOARD=licheerv-nano` it rebuilt qemu-virt's busybox. Its install is not
  whole from the start of its make to the end.
- **`--rebuild` and `--check-for-updates` are about the stack of `-H`**
  (`d0fb7cc5b`), and **the suite says its seed** (`708abab24`), since a
  failure that came once was one of the order of the tests (`fb7dcb9b8`:
  every test has a package manager of its own).

Kill trials on an overlay of the real toolchain, in the sandbox: `-H 11.5.0
-s host_fribidi -f` killed with `SIGKILL` at 26 different times. In the
eight that fell in the build or before the acceptance, the check said
`NEEDS_REBUILD`, and the next `-s` put the old install back, built the new
one, and left nothing under staging and no link to nothing.

### Held back, for the next rebuild of the CI images

One more on the local branch `exp-containers`: **`-C busybox` with a host
compiler that is GCC 14 or later.** BusyBox 1.36.1 looks for ncurses by
compiling a `main() {}` with no return type, which those compilers refuse,
and says that ncurses is missing. The patch is the one that mconf has, a
second copy for busybox. A patch makes every busybox install stale, the
ones of the images too. The owner upgrades BusyBox to releases that its
upstream calls stable only: 1.37.0 and 1.38.0 are not, so it stays at 1.36.1.

### Decided and fixed after it: which installs are asked, and what a removal breaks

The owner's decisions are in `scripts/pkgmgr/CLAUDE.md`, with their reasons.

- **`NEEDS_UPGRADE` is of a package, and ends when its default version is
  installed** (`8b6edbf90`). Since `6741d5268` the check went on saying it
  after an upgrade that went well, for as long as the old version stayed:
  CMake refused to configure and `--upgrade` had nothing left to build. A
  second defect was in the same place: a stale install of the new version
  was neither reported nor rebuilt while the old one was there.
- **Only a version that this tree builds is judged** (`5a91e0ff5`,
  `182c1294b`): the default one, those that a package offers, and those at
  which another pins it (`PackageManager#known_versions`). An install of
  another version, or in the stack of a compiler that the tree no longer
  builds, is `unknown`: the check, `--rebuild` and CMake say nothing of it,
  and it stays until somebody removes it. There is no code to build it with
  any more, so nothing true could be said about it.
- **`-u` asks before it removes what other installs were built against**
  (`36304568c`): it lists them and offers to build them again without it
  first, to remove them too, or to do nothing. Without a terminal it removes
  nothing. With `-f` it removes, and warns with the list. A Tilck stack is
  never in the list: it is a list of packages and was built against nothing.
  `-u` and the marks take any version that is installed (`3c34c1111`), so
  that an old one can be removed by name.
- **What was built against a version that is gone for good is built again**
  (`6bdd4e762`): `NEEDS_REBUILD`, and `--rebuild` builds it against what a
  new install would get. A dependency that can be installed again is
  `NEEDS_INSTALL`, as before. Both are read from the tree each time.
- **`-f` is refused where it means nothing** (`244d2142b`): `--rebuild -f`
  was accepted and did what `--rebuild` does.
- **The cache is no longer read at every run that writes** (`2249961af`):
  the step that gives old records their sources computed the digest of
  every cached file first, 4.65 GB, and then found that every record had
  them. 11.06 seconds before, 0.02 after.
- `PackageManager#force_remove`, which only its tests called after `-s -f`
  began to replace, is gone (`e39a60339`).

The exhaustive lane has 6.67 million cases now, from 3.33 before this round:
the suite with the lane takes 196 seconds here.

### Open

- Flags that a mode accepts and ignores: `-c` and `--contrib` nearly
  everywhere, and `-a`, `-b` in `--autoremove`, `--clean` and `-C`, where
  they look as if they narrowed the command and do not. The modes that only
  answer (`-l`, `-L`, `--print-layout`, `--deps`, `--list-installable`)
  ignore `-d` and `--with-host-packages` too. Refusing them, as `-f` is
  now, is the owner's to decide.
- Several methods of `PackageManager` have no caller but their tests
  (`uninstall`, `resolve_install_plan`, `get_stale_packages` and ten more).
- `--rebuild`, and so the "build again" answer of `-u`, does not check the
  host's programs before it starts, as `-s` does.
- If one package manager composes the sysroot of a stack while the rebuild
  of another in that stack then fails, the old install can be left without
  its links until the next composition.
- `-u` of a package does not wait for a `-C` of it that is running.
- `-s -f` and `--rebuild` do not get through a file that moved from one
  package to another: remove both and install them.
- In the instant between two renames nothing is at the place of an install,
  and the check is silent; a kill can leave the few bytes of a record's
  temporary file, or the empty directory of a package.
- While a stop waits for a removal, nothing on the screen says that it was
  heard. A Ctrl-C in the few instructions before the handlers of the undo
  are in place leaves the old install under staging, as a kill does, and is
  repaired the same way.
- `-C` asks about updating the config file, and rebuilds, when its menu was
  left without saving.
- The next upgrade of BusyBox has to move `HOST_VER_MCONF` with it: mconf's
  build runs its own release's `silentoldconfig` on `other/busybox.config`,
  and stops at an option that the file does not have.
- macOS and FreeBSD: none of this round was run there.
