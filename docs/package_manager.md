
# Tilck Package Manager

## Contents

  * [Overview](#overview)
  * [Quick reference](#quick-reference)
  * [Architecture](#architecture)
    - [Toolchain layout](#toolchain-layout)
    - [Host tool tiers](#host-tool-tiers)
    - [Package lifecycle](#package-lifecycle)
    - [The environment of a build](#the-environment-of-a-build)
    - [The system's compiler, and the CPU it builds for](#the-systems-compiler-and-the-cpu-it-builds-for)
  * [Dependency resolution](#dependency-resolution)
    - [Where a version comes from](#where-a-version-comes-from)
    - [A package's own version can decide its dependencies'](#a-packages-own-version-can-decide-its-dependencies)
  * [System dependencies](#system-dependencies)
  * [Default packages and upgrades](#default-packages-and-upgrades)
    - [Removing what others were built against](#removing-what-others-were-built-against)
  * [Build identity](#build-identity)
    - [Which installs a question is about](#which-installs-a-question-is-about)
    - [What a build of Tilck uses of the host's packages](#what-a-build-of-tilck-uses-of-the-hosts-packages)
  * [How the build system finds the toolchain](#how-the-build-system-finds-the-toolchain)
  * [Atomic installs and signal safety](#atomic-installs-and-signal-safety)
    - [An install can be refused when it is in place](#an-install-can-be-refused-when-it-is-in-place)
  * [Pinned sources](#pinned-sources)
  * [One package manager at a time](#one-package-manager-at-a-time)
  * [Resumable downloads](#resumable-downloads)
  * [Retried downloads and mirrors](#retried-downloads-and-mirrors)
  * [Retried clones](#retried-clones)
  * [Package reconfiguration](#package-reconfiguration)
  * [Test infrastructure](#test-infrastructure)
    - [Unit tests](#unit-tests)
    - [System tests](#system-tests)
    - [Correctness guarantees](#correctness-guarantees)
    - [Code coverage](#code-coverage)
  * [Adding a new package](#adding-a-new-package)

## Overview

Tilck's package manager is implemented in Ruby (`scripts/pkgmgr/`) and manages
the cross-compilation toolchain: downloading, building, installing, uninstalling,
and upgrading packages. The entry point is `./scripts/build_toolchain`, which
bootstraps Ruby (>= 3.2, auto-downloaded if needed) and then exec's into
`scripts/pkgmgr/main.rb`.

The package manager handles three categories of packages:

  * **Target packages** (busybox, zlib, vim, tcc, ...): cross-compiled for the
    target architecture (i386, x86_64, riscv64) and linked into Tilck's image.

  * **Host packages** (mtools, gtest, cross-compilers): run on the build host.

  * **Noarch packages** (acpica, gnuefi_src, libmusl, lcov): source or headers
    used during the build, not compiled per-arch.

## Quick reference

```bash
# First-time setup (installs default packages for the current ARCH)
./scripts/build_toolchain

# List all packages and their install status: Tilck's packages, the host
# tools, the host stacks (packages in each, and how many its compiler
# holds), the QEMUs (and how much of their stack each holds), then the
# current stack's own list
./scripts/build_toolchain -l

# Install specific packages (dependencies resolved automatically)
./scripts/build_toolchain -s vim tcc lua

# Uninstall a package
./scripts/build_toolchain -u vim

# Install cross-compiler for a specific arch
./scripts/build_toolchain -S riscv64

# Reconfigure a package interactively (make menuconfig)
./scripts/build_toolchain -C busybox
./scripts/build_toolchain -C busybox:1.36.1   # a specific version

# Install or remove a specific version (-s, -u and -C all take PKG:VER)
./scripts/build_toolchain -s host_ncurses:6.4
./scripts/build_toolchain -u host_ncurses:6.4

# Remove the installs that came in as dependencies and that nothing still
# installed needs (like apt); mark an install as asked for by name, or not,
# with the modifiers -u takes
./scripts/build_toolchain --autoremove
./scripts/build_toolchain --mark-manual host_glib2
./scripts/build_toolchain --mark-auto host_qemu:8.2.0 -c 12.5.0

# Upgrade packages after a version bump in one of the version files
./scripts/build_toolchain --upgrade

# Check if anything needs upgrading or rebuilding
./scripts/build_toolchain --check-for-updates

# ...of what a build of Tilck uses, and not of what is there to build QEMU
# (CMake runs this); --rebuild and --upgrade take it too
./scripts/build_toolchain --check-for-updates --needed-by-tilck

# Rebuild every install whose recipe or patches changed since it was built,
# each where it is and at its own version: those of the current ARCH and
# BOARD, or all there are
./scripts/build_toolchain --rebuild
./scripts/build_toolchain --rebuild -a ALL

# Print the files of the repository that decide what the check answers
# (CMake runs again when one of them changes)
./scripts/build_toolchain --list-inputs

# Print where installed packages live, as KEY=value (CMake runs this too)
./scripts/build_toolchain --print-layout

# Run the package manager's own test suite
./scripts/build_toolchain -t

# Run with code coverage
./scripts/build_toolchain -t --coverage

# System tests: install all packages + build for every arch and board
./scripts/build_toolchain -t --system-tests -a ALL -b ALL

# Dry-run: see what would happen without executing
./scripts/build_toolchain -t -d --system-tests --all-build-types -a ALL
```

**A question writes nothing.** With `-d`, and in the modes that only
answer (`-l`, `-L`, `-D`, `-j`, `--list-installable`,
`--check-for-updates`, `--list-inputs`, `--print-layout`), no file and no
directory of the toolchain is added, removed or changed, and a toolchain
that is not there is not made by asking about it. A directory is made by
what writes in it.
The one exception is the bootstrap's: on a machine with no Ruby new enough,
the script has to fetch one before it can ask anything.

## Architecture

### Toolchain layout

Every installation lives at three coordinates, always in the same
order, each with a fixed meaning:

```
toolchain5/<machine>/<env>/<stack>/{ sysroot/, pkgs/<pkg>/<ver>/ }
```

| coordinate | answers | example values |
|------------|---------|----------------|
| `<machine>` | where does it RUN? | `linux-x86_64`, `tilck-i386`, `noarch` |
| `<env>` | which environment does it belong to? | `any`, `ubuntu-22.04`, `pc`, `qemu-virt` |
| `<stack>` | which build environment made it? | `any`, `gcc-14.4.0`, `gcc-13.3.0` |

`<env>` is *what the machine must already provide*; `any` means the
artifact is self-contained. For a Tilck target it names the board
instead — the same question asked of a system we configure rather than
one we find. `pc` is the board for i386 and x86_64.

`<stack>` is deliberately not called "the compiler". It is the identity
of a build environment, which today is always a compiler but must be
free to become `gcc-14.4.0-lto` without a schema change. Its grammar is
`<family>-<version>[-<variant>]` and lives in one place, `StackId`
(`scripts/pkgmgr/stack_id.rb`): a directory is a stack when that
parses it, `gcc-14.4.0-lto` and `clang-18.1.0` included, and the
compiler version inside is read through the family and the variant.
Such a stack is scanned, listed by `-L` and identified by its
coordinates like any other; what an invocation can *build into*
(`-H`, `Scope#stack`) is still the plain `gcc-<version>` stack, and
naming another kind is refused as that rather than as unknown. `any`
means no particular build environment matters: a static binary, or a
blob.

A package name can appear only under `pkgs/`, so it can never be
mistaken for structure. `sysroot/` exists exactly when we built the
environment — when `<env>` is `any` and `<stack>` is ours.

```
toolchain5/
  cache/                                # Tarballs (kept across cleans)
    partial/                            # Incomplete downloads (for resume)
  staging/                              # In-progress builds (atomic install)

  linux-x86_64/any/any/                 # Static: needs nothing from the host
    pkgs/ gcc-i386-musl/<ver>/          #   the musl cross-compilers
          gcc-x86_64-musl/<ver>/
          gcc-riscv64-musl/<ver>/
          sophgo_tools/<ver>/           #   a prebuilt board tool

  linux-x86_64/any/gcc-14.4.0/          # Our stack: our glibc and loader
    sysroot/                            #   a view of the stack, not an install
    pkgs/ glibc/<ver>/  glib2/<ver>/  gtk3/<ver>/  qemu/<ver>/ ...

  linux-x86_64/ubuntu-22.04/any/        # Needs this distro's libc
    pkgs/ binutils/<ver>/  mtools/<ver>/  ninja/<ver>/  meson/<ver>/
          mconf/<ver>/  ncurses/<ver>/
          gcc/<ver>/                    #   our host gcc: system cc built it
          ruby/<ver>/                   #   bootstrap Ruby (not a package)

  linux-x86_64/ubuntu-22.04/gcc-11.4.0/ # + needs that host C++ ABI
    pkgs/ gtest/<ver>/

  noarch/any/any/
    pkgs/ acpica/<ver>/  gnuefi/<ver>/  lcov/<ver>/  libmusl/<ver>/

  tilck-i386/pc/gcc-13.3.0/             # Target packages, per arch AND board
    pkgs/ busybox/<ver>/  zlib/<ver>/  vim/<ver>/ ...

  tilck-riscv64/qemu-virt/gcc-13.3.0/
    pkgs/ busybox/<ver>/  dtc/<ver>/  uboot/<ver>/ ...

  tilck-riscv64/licheerv-nano/gcc-13.3.0/
    pkgs/ busybox/<ver>/  licheerv_nano_boot/<ver>/ ...
```

Two boards of one architecture are two separate trees. They were not,
until an install for one silently answered for the other: `-s ALL` with
`BOARD=licheerv-nano` planned nineteen packages, installed two, and
left the board without a C library — every package reporting as already
installed on the strength of the qemu-virt build in a different
directory.

The board is named the way the arch is: `BOARD=` in the environment, or
`-b <board>` beside `-a <arch>`. `-b` is a scope for the modes that
build (`-s`, the default install) and a filter for `-u` and the marks,
and `-b ALL` means every board of the arch — `-s zlib -a riscv64 -b ALL`
builds zlib for qemu-virt and for licheerv-nano, `-u zlib -b ALL` takes
both. For `--check-for-updates`, `--rebuild` and `--upgrade` the two say
[which installs](#which-installs-a-question-is-about) they look at. A
board belongs to one arch, so a name is refused for an arch
that does not have it, and refused beside `-a ALL` (use `-b ALL`).

**New axes become values, never levels.** A fourth coordinate would put
the schema back where toolchain4 ended up, with a directory name whose
meaning depends on its depth. Anything else that needs distinguishing
becomes a new *value* of one of the three — a new board, a new stack
name — or, if it truly cannot, `<stack>` collapses to an opaque id with
a manifest beside it.

**One installation, one stack.** An artifact has one ABI, so it belongs
to exactly one build environment: `Scope#stack` is a single value and a
recipe sees a single `$STACK_SYSROOT`. A package that needs two stacks
at once — a Canadian cross, whose *build* machine is neither where it
runs nor what it produces code for — is not a reason for a second stack
coordinate. Placement is by where the result runs and by what built it;
the machine the build happened on is not a coordinate, and never was.

### Host tool tiers

A host package's directory answers exactly one question: **where can this
run?** Another machine sharing the toolchain reads the answer off the path
and knows whether to consume the package or rebuild it.

| `host_tier` | `<env>` / `<stack>` | Runs on |
|-------------|---------------------|---------|
| `:portable` | `any` / `any` | any host of this OS + arch — statically linked (cross-compilers) |
| `:stack` | `any` / `gcc-<ver>` | the same, carrying our own glibc and loader (glibc, glib2, GTK, QEMU) |
| `:distro` | `<distro>` / `any` | this distro only — links its libc (mtools, our gcc and binutils) |
| `:compiler` | `<distro>` / `<host-cc>` | + this host C++ ABI (gtest) |

`:stack` and `:portable` share an `<env>` of `any`, because both run
anywhere: our compiler is a *variant key*, not a restriction on where the
result runs. It is in the path for the same reason `:compiler` carries the
host compiler — a GCC bump can change the C++ ABI, so the whole set is
rebuilt beside the old one rather than in place, and several stacks
coexist as siblings without a new level.

`<distro>` is `ID-VERSION_ID` from `/etc/os-release` on a fixed-release
distro (`ubuntu-22.04`, `fedora-41`), where the release names a library set
its maintainers tested together. On a rolling distro it is the `ID` alone
(`arch`, `omarchy`): Arch says `BUILD_ID=rolling` and carries no
`VERSION_ID` (its container image puts the image's build date there), and
a derivative's `VERSION_ID` versions its desktop layer while glibc moves on
Arch's schedule — a slug that moved on every point release stranded every
distro-tier install for nothing. The rule is `InitOnly.rolling_distro?`
(`BUILD_ID=rolling`, `ID=arch`, `ID_LIKE` naming arch, or no `VERSION_ID`),
spelled the same way in the bash bootstrap and in CMake, which read the
file before Ruby is available and after it.

What a `:distro` or `:compiler` install was built against is then recorded
per install, not per release: `.build_inputs` carries one `syslib:` line
per host library its binaries resolve to (`SystemLibs.of_install`, asked of
`ldd`, symlinks followed, ~36 files for the whole tier), each with the
file's digest at build time. An install whose recorded libraries have moved
or vanished reads as `changed`, exactly as one whose patches changed:
`--check-for-updates` lists it under `NEEDS_REBUILD`, `-l` names the
libraries under "Changed under them", and `--rebuild` builds it again
against what is there now. The digests are exact — a compatible update
rebuilds too — which is the honest reading of a distro that ships no
tested set; the research behind the choice is in
`docs/plans/library-abi-stability-report.md`.

So a library of the host's in one of these installs costs a rebuild at each
update of it. An optional one costs more: a configure takes it where there is
one and goes without where there is none, and what the tool can do then
depends on the machine. So the recipe answers. A library that the tool has a
use for is a package of ours, static and named by the recipe: gmp, mpfr, mpc
and isl for the GCCs, and `host_zstd` for them and for binutils (the sections
of an object made with `-flto`, and compressed debug sections). One that
nothing of ours uses is refused: libdebuginfod, with curl and all that curl
links, and msgpack by binutils, gpm by the host's ncurses, and `libcc1` by the
GCCs, a library for gdb and the one part of a compiler that had to be linked
to the host's C++ runtime. The programs of a compiler have that runtime inside,
`-static-libstdc++ -static-libgcc`, which is said too: GCC's configure does it
where it can, and where the host has no static libstdc++ it links the shared
one and says nothing. So the static one is a [system
dependency](#system-dependencies) of `host_gcc`. What the compiler and the
linker of the stacks still have of the host is the C library.

The packages that are linked into the compiler publish no [build
interface](#build-interfaces). What a package publishes reaches all that
depends on it, however far, and every package of a stack depends on the
compiler: a pkg-config directory of `host_zstd` would be offered to QEMU,
which looks for one, and a portable package would link code compiled against
the distro's libc. So GCC and binutils name what they use by its token,
`$host_zstd/install`.

A stack says what it is made of in a manifest at its own root,
`<machine>/<env>/<stack>/stack.conf` (`scripts/pkgmgr/stack_manifest.rb`),
one format for host stacks and Tilck stacks alike:

```
format      1
kind        host | target
compiler    <package> <version>
compiler_at <machine>/<env>/<stack>     host stacks only
libc        <package> <version>
host        <machine> <distro> <cc>     host stacks only
```

A stack's compiler does not live in the stack it defines -- `host_gcc` is
a `:distro` package under the distro's env, a cross compiler a `:portable`
one under the host's -- and the association used to be a naming
coincidence, the stack `gcc-14.4.0` being `host_gcc 14.4.0`'s because
both spell 14.4.0. The manifest records it instead, written by the executor
when a compiler is installed (`Package#stacks_defined`) and backfilled for
stacks from before the record the first time anything is written to the
tree. A host stack is one machine's, so its compiler's coordinates are
recorded as written, and the listing and the sysroot composition find the
compiler there even after the distro env has moved underneath it. A
target stack is every host's -- a Linux and a Darwin host both build into
`tilck-i386/pc/gcc-13.3.0/` with their own prebuilt cross compiler -- so
its manifest names the compiler by identity and each host locates its own
copy through the registry. Unknown keys are ignored, so a later format can
add fields.

The tier is **declared** per package and never inferred from a build's
outcome: `--prefix` and RPATH are baked in at configure time, so the
directory has to be known before anything is built. The portability audit
(`scripts/pkgmgr/portability.rb`) **enforces** the declaration — a package
declared portable whose binaries reference anything outside the toolchain
fails its install. A `:distro` package makes no such promise and is not
asked to keep it.

One install can have both kinds of file. The programs of `host_gcc` are the
distro's, and the C++ runtime it has for what it compiles is its stack's:
loaded by our loader, with our C library. The package says which directories
of an install are the stack's (`Package#stack_parts`: all of a `:stack` one,
none of most others), the audit looks at those, and the record of the host's
libraries is made of the rest. The host's loader was once asked about all of
it, and an update of the distro's `libgcc_s` made six compilers stale that do
not load it.

A composed sysroot sits beside `pkgs/`, not inside it: a sysroot is a
*view* over installed packages rather than an installation, and putting
packages one level down means no scanner has to be taught to skip it. It
is the stack's merged prefix, programs included: `sysroot/usr/bin` holds
the QEMU built in that stack, the gcc that names it and the binutils it
builds through, so one PATH entry is the whole stack.

**A sysroot is never seen in part.** It is composed under `staging/` and
renamed into place, and only when it is unlike the one that is there: removing
a package of one stack does not touch the sysroot of another. A run that is
interrupted meanwhile leaves the old one. A run that is killed between the
renames leaves none, and the next one that writes composes it.

#### The host world runs on x86_64 Linux only

`host_gcc` and `host_qemu` are the roots of the *host world*: our own
GCC with its glibc sysroot, the QEMU matrix built by it, and the fifty
packages nothing else needs -- the GTK closure, meson, ninja, python,
the maths libraries GCC wants. That world is a Linux userland by
construction (kernel headers, a glibc, a compiler targeting them), and
it has been built and exercised on x86_64 only.

The two roots declare it -- `host_os_list: ["linux"]`,
`host_arch_list: ["x86_64"]` -- and `Package#host_supported?` derives
the rest: a package in `host_world_names` (reachable from a root and
from nothing else) is supported only where every root is. Fifty
packages hidden by two declarations and one rule, not by fifty flags.
On any other host they are not listed, `-s` refuses them at the door
(`host_qemu requires a linux x86_64 host`), and `-L` says there are no
stacks. Other host arches join once every package of the world has
been built and exercised there.

#### `ALL` stops at the edge of the host world

`-s ALL` is Tilck's packages and the host tools they need -- the cross
compilers as dependencies, mtools, ncurses, gtest, lcov -- and nothing of
the host world; `-u ALL` and `--mark-* ALL` select the same set. The
world is reached by name (`-s host_qemu`, `-s host_qemu:ALL`) or by
`--with-host-packages`, which lets `ALL` reach into it: `-s ALL
--with-host-packages` adds the world's roots at their default versions,
so resolution brings one QEMU, the one stack it is built by and one of
everything underneath -- never every version of every stack; `-u ALL
--with-host-packages` removes every install of the world as well.
`--clean` spares nothing either way. The flag given with a name is
refused: it widens `ALL` and means nothing else. The CI images are built
with a plain `-s ALL`, which is why they carry the Tilck packages and not
the stacks.

### Package lifecycle

Each Ruby package is a class inheriting from `Package` (in `package.rb`). It
registers itself with `pkgmgr.register(MyPackage.new())` at file load time.

Key methods:
  * `initialize` — declares name, URL, arch_list, dep_list, host_tier, default, etc.
  * `build_steps(ver)` — the recipe: the steps that build the package
    (configure + make + make install), as data, all of them. What is around
    them, from the download to the move into place, is the base class's; a
    package with a flow of its own would build in a way that its digest does
    not have (see [Build identity](#build-identity)), and a test refuses it.
    A package that is its sources says `nothing_to_build?` instead
  * `expected_files(ver)` — files/dirs that must exist after a successful build.
  * `postconditions(ver)` — the behavioural half of that: checks run once,
    after the atomic move, against the install where it lives (e.g.
    `Runs(argv: ["install/bin/meson", "--version"])`). Never on a scan,
    never in the recipe digest; one that fails [refuses the
    install](#an-install-can-be-refused-when-it-is-in-place).
    Most packages ignore `ver`; it is there so a package whose install layout
    changed between versions can return a different list
  * `config_impl` — interactive reconfiguration (optional, e.g. make menuconfig)
  * `build_env(ver)` — what this package offers to packages that depend on it:
    include dirs, lib dirs, pkg-config dirs, extra environment. The base class
    offers nothing; a package others link against overrides it
  * `dep_list_for(ver)` — the dependency list at a given version, for a package
    whose non-default versions need different dependency versions

### Version files

There are two, and they are unrelated:

| File | Keys | Holds |
|------|------|-------|
| `other/pkg_versions` | `VER_<PKG>` | versions that end up in Tilck (target side) |
| `other/host_pkg_versions` | `HOST_VER_<PKG>` | versions of build-host tools |

A package that exists on both sides — ncurses is both a Tilck library and a
host kconfig dependency — has one entry in each, and they may differ freely.
`pkgmgr.get_config_ver(name, host:)` takes the side explicitly rather than
guessing it from the name.

The keys carry different prefixes because all three readers (the Ruby package
manager, CMake, and the bash scripts that `source` them) hold both files in
one namespace.

At startup every registered package must resolve to a version in its file;
a missing entry is reported by name, not left as a silent nil.

**`HOST_VER_GCC` must be the compiler the default QEMU is built by.**
Each QEMU series pins its GCC (`HostQemuPackage::GCC_FOR`), so
`-s host_qemu` builds the right stack whatever the configuration says;
but everything asked for on its own -- `-s host_gtk3`, `-H`'s default,
the `CURRENT` of `-l` -- goes into the configured stack, and a
configuration naming another would put a second stack beside QEMU's,
hours of building for nothing. The package manager refuses to start
when `HOST_VER_GCC` and `HOST_VER_QEMU` disagree, naming both.

### Build interfaces

A package that others build against publishes `build_env(ver)` and consumers
call `deps_build_env`, which merges what the whole dependency closure
publishes, nearest dependency first. No consumer names a dependency and the
base class knows no package: adding a library to `dep_list` is all it takes
for its flags to appear.

`BuildEnv` holds neutral data — include dirs, lib dirs, pkg-config dirs — and
renders it once at the end (`cflags`, `ldflags`, `env`, `kconfig_make_vars`).
That is what makes several providers combinable: two providers each handing
over a ready-made `HOSTCFLAGS=...` string would land as two assignments on the
same `make` command line, where GNU make keeps only the last.

### The environment of a build

**Every build starts from the same environment, whatever the shell that
started it has in its own.** A `CFLAGS`, a `MAKEFLAGS`, a `PKG_CONFIG_PATH`
or an `ARCH` exported in the shell reaches no build: it would change what is
built, and the record of the install, which is made of the recipe, would not
say it. What a build starts from is a list of what is let in
(`scripts/pkgmgr/base_env.rb`):

| variable | value | why |
|----------|-------|-----|
| `LANG`, `LC_ALL` | `C.UTF-8` | messages, order and numbers in no user's language |
| `TERM` | `dumb` | a step writes to a log |
| `GIT_CEILING_DIRECTORIES` | the toolchain | a build that asks git about its own tree must not be told about Tilck's |
| `GIT_TERMINAL_PROMPT` | `0` | a git that a build runs never asks for a password: nobody would see the question |
| `PYTHONNOUSERSITE` | `1` | the Python packages a user installed under `HOME` are no part of a build |
| `PIP_CONFIG_FILE` | `/dev/null` | nor is pip's configuration, the user's or the machine's |
| `PYTHONDONTWRITEBYTECODE` | `1` | a build that runs our Python or our meson leaves no bytecode in their installs |
| `PATH` | the shell's | where the host's tools are: Homebrew's and the ports' are in no default place |
| `HOME` | the shell's | where rustup and cargo are by default; `brew` does not run without it |
| `TMPDIR` | the shell's, if set | where there is room to write (macOS: one per user) |
| `DEVELOPER_DIR` | the shell's, if set | macOS: the Xcode whose compiler builds has to be the one that was asked its version |

Two kinds of work have a few more. A build with cargo, which fetches crates
while it builds, each checked against `Cargo.lock`, has `CARGO_HOME`,
`RUSTUP_HOME`, the proxy variables and `SSL_CERT_FILE`/`SSL_CERT_DIR`. `-C`
draws on the user's terminal, so it has the shell's `TERM`, `TERMINFO` and
`TERMINFO_DIRS`.

Whatever else a build needs is said by the package manager: by a step of the
recipe (`Within(env: ...)`), by a dependency (`build_env`), or by what
builds a kind of package, which puts its compiler in the environment
(`with_cc` for a target package, `with_stack_toolchain` for one of a stack,
`with_cargo_env`). The fetch of a source is no part of the build: it runs in
the shell's environment, for its proxy and its keys, and the pin says whether
what came is right.

**And there is nothing on its standard input.** A program of a build that
reads it finds the end of the file at once, wherever the package manager was
started from: a terminal, a script, CI. What is built does not depend on it
(the configure of ncurses makes one check more when there is no terminal), and
a program with a question to ask, which nobody would see in the log, does not
wait for ever. The menu of `-C` has the user's terminal; the build that follows
it is one like any other, with nothing of the terminal's. The fetch of a source
has the shell's standard input, as it has its environment.

A build step that reads the environment by itself, or the standard input,
fails the suite (`tests/test_lint_ambient.rb`, R5 and R6). Which compiler of
the host a recipe calls is not inherited either: `$HOST_CC` stands for it.

### The system's compiler, and the CPU it builds for

Most of what runs on the host is built by the compiler that the machine came
with: our GCCs and what is in them, binutils, the build tools, the glibc of
each stack. A distro chooses for which CPUs its compiler makes code when
nobody says, and what is under `linux-x86_64/` has to run on every x86-64. So
**no such build is left to that default, and no recipe names a compiler by
itself**: it asks `Package#system_compiler` (`scripts/pkgmgr/system_compiler.rb`)
and gets a command with the CPU in it, in one of the forms a build can be
told of a compiler:

```ruby
Within(env: system_compiler.env, steps: [...])  # a configure, a cmake
Run(argv: ["make", *system_compiler.vars])      # a make with a CC of its own
Run(argv: ["make", *system_compiler.kbuild_vars])   # Kbuild: HOSTCC
host_compiler_gnu17                             # ...and the C it reads
```

The flags are in `other/toolchain_conf`, by machine, since the bootstrap
reads them too: `-mtune=generic -march=x86-64` on Linux and FreeBSD x86_64,
`-march=armv8-a` on Linux aarch64, none on macOS, whose compiler has one
maker. They are in the command and not in `CFLAGS`, which a package takes in
place of its own flags: **the level of optimization is the package's own
choice, and no recipe says a `-O`.** What a stack's compiler builds needs no
telling: our GCCs make code for every CPU by default.

`tests/test_system_compiler.rb` walks the steps of every recipe, as each kind
of host reads them, and fails on a command that is not told its compiler, on
a compiler that a recipe names, and on a `-march`, a `-O`, a `-flto` or a
`CFLAGS` of ours. Five packages that every host builds (mtools, ncurses,
mconf, elfhack, gtest) are named there as not yet held to it: the CI images
hold installs of them, and they change with the next rebuild of the images.

## Dependency resolution

Packages declare dependencies via `dep_list`:

```ruby
dep_list: [Dep('ncurses', false)]                    # the default version
dep_list: [Dep('host_ncurses', true, ver: Ver('6.4'))]  # pinned exactly
```

Leaving `ver` out — the normal case — means "the default version", so the
version files stay readable as one coherent set instead of every edge
restating the version it would have got anyway. A package built at a
non-default version pins only the dependencies whose version has to differ,
not its whole closure.

Only host packages can be pinned; a pin on a target dependency is rejected,
because Tilck itself is built from exactly one version of each package.

Version selection (`version_solver.rb`) follows two rules:

  * an explicit pin beats an implicit default, and says so at info level —
    a default silently not being used is worth seeing;
  * two explicit pins that disagree are an error naming both paths, since
    nothing can satisfy both.

Within one resolution a package name therefore has exactly one version.

### Where a version comes from

Exactly two places, and the order matters:

  * **a pin**, if something in this resolution named one — a `ver:` on a
    dependency edge, or `PKG:VER` on the command line;
  * **the default** from the version file, otherwise.

So the default in `other/host_pkg_versions` is what a package gets when
*nobody said otherwise*: when the user types `-s host_glib2` with no
version, and when a dependency edge points at it without one. It is not a
global that overrides anything; it is the answer to a question nobody
asked.

### A package's own version can decide its dependencies'

`dep_list` is the graph — who depends on whom — and it is version-less by
design, because the graph does not change with the version. What may change
is which versions those edges carry, and a package says so by overriding
`dep_list_for(ver)`:

```ruby
# host_qemu: each QEMU is built by a compiler from its own time.
def dep_list_for(ver = nil)
  gcc = GCC_FOR[(ver || default_ver).series]
  return dep_list if gcc.nil?

  # Replace rather than append: the same package named twice, once bare
  # and once pinned, leaves the winner to the solver's walk order.
  base = dep_list.reject { |d| d.name == "host_gcc" }
  return base + [Dep('host_gcc', true, ver: gcc)]
end
```

Two packages do this today, for the same reason — a build is a pairing, not
a package:

| Package | Carries | Because |
|---------|---------|---------|
| `host_gcc` | gmp, mpfr, mpc, isl | GCC 11 wants gmp 6.1.0 where GCC 16 wants 6.3.0; its own sources were tested against those |
| `host_qemu` | the compiler | building a 2021 QEMU with a 2026 GCC tests neither of them |

The effect is that asking for one package can bring a whole world with it.
With `HOST_VER_GCC` naming 14.4.0:

```
$ ./scripts/build_toolchain -s host_qemu:7.2.0
INFO: host_gcc:  using 12.5.0, not the default 14.4.0
      (pinned via host_qemu -> host_gcc)
INFO: host_gmp:  using 6.1.0, not the default 6.2.1
      (pinned via host_qemu -> host_gcc -> host_gmp)
INFO: Building into the gcc-12.5.0 stack
```

The pins compose: QEMU names its compiler, that compiler names its maths
libraries, and the default reaches none of them. `-s host_glib2` on its own
still gets the default, because nothing pinned it.

That last line is the other half. A `:stack` package lives under the
compiler that built it, so the host_gcc version a request resolves to also
decides which stack the install goes into — `-s host_qemu:7.2.0` builds
into `gcc-12.5.0` however `HOST_VER_GCC` is set, and `-H` (see `--help`)
moves the default for a run that has no pin to follow.

When installing a package, the dependency resolver:

  1. Drops what is asked for and is installed already
  2. Collects the transitive closure of the rest (BFS), through the packages
     that are installed: a build reads what its whole closure publishes, so what
     is missing behind an installed dependency is built too, and before it
  3. Topological-sorts the result (Kahn's algorithm, alphabetical tie-breaking)
     and filters out the already-installed packages
  4. Installs in dependency order (deps before dependents)

So `-s A` does nothing for an A that is installed and lacks a dependency:
`--check-for-updates` says that one is, and `-s` of it installs it.

Target packages also get an implicit dependency on the cross-compiler for the
current `ARCH` (injected by `build_dep_graph`).

The dependency graph is validated at startup for cycles and missing references.
If a cycle is detected, `build_toolchain` fails with a clear error before any
install attempt.

## System dependencies

Some packages need things the package manager does **not** build: a Rust
toolchain, a `-dev` library, a code generator. A package declares those by
overriding `system_deps`, and the install path checks the union of the
declarations across the whole resolved closure **before building anything** —
so a missing toolchain stops the run in the first second, instead of forty
minutes in when a `configure` script finally goes looking for it.

The generic half lives in `scripts/pkgmgr/system_pkgs.rb`: one `Backend` per
host package manager (apt, dnf, pacman, FreeBSD `pkg`, Homebrew), each knowing
how to query what is installed and how to install more. It has no dependency on
`Package` or `PackageManager`, so anything else that needs to check for a host
tool can use it as-is. `scripts/pkgmgr/system_deps.rb` builds the declarations
and the check flow on top.

This is the Ruby counterpart of `scripts/bash_includes/install_pkgs`, which
still does the bootstrap — it runs before Ruby exists, so it cannot be replaced
outright. But that list is installed **unconditionally on every machine**,
whether or not a given package is ever built, which is why it must stay small.
Anything needed by only some builds belongs here instead, and over time
requirements can move out of `install_pkgs` and into the packages that actually
want them.

### Two shapes of requirement

A **package** — `libssl-dev` — is named per backend and only the host package
manager can answer for it:

```ruby
SysDep.new(key: :ssl, what: "OpenSSL headers",
           pkgs: { apt: "libssl-dev", dnf: "openssl-devel" })
```

A **command** — `rustc` — is checked by *running* it, and may carry a minimum
version:

```ruby
SysDep.new(key: :rustc, what: "the Rust compiler", command: "rustc",
           min_ver: Ver("1.85"), installer: SystemDeps::RUSTUP)
```

The distinction is not cosmetic. A command can arrive from somewhere the
package manager has never heard of — rustup, Homebrew, a hand-built tree on
`PATH`. On the machine this was written on, `dpkg-query` reports `rustc` as not
installed while a perfectly good rustup toolchain sits in `~/.cargo/bin`;
asking the package manager would send you installing a *worse* rustc than the
one already there. So commands are looked for on `PATH` plus the prefixes those
installers use, and their `--version` is parsed and compared — the same thing
`version_check.rb` does to the Ruby it is running under.

A version floor requires `command`: it is not portably expressible across five
package managers, and a constraint that cannot be checked would read as
satisfied everywhere.

### Outcomes

| State | Meaning |
|---|---|
| `ok` | present, and new enough if a floor was declared |
| `missing` | not found at all |
| `too_old` | found, but below `min_ver` |
| `broken` | on disk, but would not run or report a version |
| `unknown` | no backend for this distro, or no package name for it there |

`unknown` is reported rather than guessed at: on an unsupported distro,
claiming a dependency is satisfied would be a lie, and claiming it is missing
would send people installing something already present under another name. It
warns and lets the build proceed.

`too_old` is deliberately **not** routed to the host package manager —
reinstalling what is already there fixes nothing.

### Installing

Missing packages are batched into a single command, shown, and installed after
a prompt. After any install, every requirement is checked **again from
scratch**: an install command exiting 0 is not evidence the requirement is met
— a package manager will happily install a `rustc` that is still too old.

Some dependencies are better served by their own installer than by the distro.
Rust is the case in point: Ubuntu 22.04 ships 1.66 and cannot be updated to
what modern crates need, so `SystemDeps::RUSTUP` offers rustup instead.

Both routes follow the **same** policy, decided by two predicates in
`system_pkgs.rb`: `interactive?` is `STDIN.tty? && STDOUT.tty?` (both, because
a prompt written to a redirected stdout is invisible), and `in_ci?` is a
non-empty `RUNNING_IN_CI` or `CI`.

| | host package manager | rustup |
|---|---|---|
| a terminal | prompt, default **yes** | prompt, default **yes** |
| no tty, `CI=1` | install with `-y` | install |
| no tty, no `CI` | refuse, print the command | refuse, say what to install |

Setting `CI=1` by hand is therefore the way to get an unattended auto-yes run.
`-y` is passed to the package manager only in that case; the command *shown* to
a human never carries it, because somebody typing it wants to see what their
package manager proposes first.

When rustup runs interactively it also asks whether to add `~/.cargo/bin` to
`PATH` permanently. This build does not need that — the directory is prepended
to the pkgmgr process's own `PATH` either way — but somebody installing Rust
usually wants it for other things too, so it is asked rather than decided. An
unattended run passes `--no-modify-path`: nobody was there to consent to a
shell profile being edited.

## Tilck stacks, default packages and upgrades

Every target has a **Tilck stack**: a meta-package named
`tilck-<arch>-<board>` -- `tilck-i386-pc`, `tilck-x86_64-pc`,
`tilck-riscv64-qemu-virt`, `tilck-riscv64-licheerv-nano` -- that builds
nothing and installs an empty directory carrying the records every install
has, and exists for its dependencies: the cross compiler(s) the target is
built with and every package declared default for that arch and board.
Running `build_toolchain` without arguments installs the stack of the
current `ARCH` and `BOARD`, so the **default package set** comes in as what
it is -- dependencies, held by the stack:

  * **Always**: cross-compilers (x86 gets both i386 + x86_64), acpica,
    gnuefi_src, host_mtools, host_elfhack, host_ncurses, zlib, busybox
  * **x86 only**: gnuefi
  * **riscv64 only**: dtc, uboot (qemu-virt) or licheerv_nano_boot (licheerv-nano)

Each package's `default?` method says whether it is a member, gated by
`arch_supported?`, `host_supported?` and `board_supported?`; the stack's
`dep_list` is that answer under its own coordinates. Members show dark green
in `-l`, `--autoremove` leaves them alone while the stack is installed, and
`-u tilck-i386-pc` sets them free. A stack's version is its own (`1`): what
it is made of is a matter of dependencies, not of versions, so adding a
default package is a dependency the next no-mode run installs. `-l` opens
with the stacks, built or not, and how many packages each holds.

**Upgrades**: when a version is bumped in either version file, running
`build_toolchain --upgrade` (or just `build_toolchain` with no arguments)
installs the new version alongside the old one. The old version is NOT deleted.

It is the package that needs the upgrade, and not each of its installs:
`--check-for-updates` says `NEEDS_UPGRADE` for as long as the new default
version is not there, whole, and not after that, whoever installed it. An
upgrade that fails or is stopped has changed nothing, and the check says the
same as before it. The old install can go on being used, and stays until you
remove it (`-u <pkg>:<ver>`). (For a cross compiler, which offers several
versions at once, all of this is about an install of one that it no longer
offers.)

It looks at the installs of one target, or of those that `-a` and `-b` name
(see [Which installs a question is
about](#which-installs-a-question-is-about)).
Only installs that used the *default* version are upgraded. A version someone
asked for by name is deliberate and is left alone however old it is. The two
are indistinguishable from the directory tree alone — both are just
`<pkg>/<ver>/` — so each install records which it was as `origin:` in its
`.install` record (below). Installs predating the record read as default,
which is what they were: naming a version at install time is newer than they
are.

### Removing what others were built against

`-u` does not take a package away from the installs that were built against it
without a word. If one that stays names it in its record (`against:`), and there
is no other install that would do, `-u` removes nothing yet: it lists these
installs, each with the target or the stack that it is in, and those that were
built against them in turn, and asks:

  * **b**, build again: those that name it are built against the version that a
    new install would get, which is installed first if it is not there, and
    only then the old one is removed. If a build fails, nothing is removed.
    This is not on offer where it would need what goes: when that is today's
    version, when a recipe pins it, or when one of these installs is itself at
    a version that this source tree does not build;
  * **r**, remove: all of the list goes too, the dependents first;
  * **n**, nothing, and exit code 1, as when there is no terminal to ask at.

`-u <pkg>:<ver>` takes any version that is installed, whether the package still
offers it or not, and so do the marks; one that is neither installed nor offered
is refused, with a list of both. All the names of a line are looked at before
anything is done, so a line with a wrong one removes nothing. What is named in
one command line, or by `ALL`, goes together, and nobody asks about it.

`-d` shows the list and the choices. `-f` removes it in any case, with a warning
that has the same list, and `--check-for-updates` says then what can be built
again or put back (see [Build identity](#build-identity)). A Tilck stack is
never in the list: it is only a list of packages itself, so there is nothing to
build again, and the next run without a mode installs what is missing from it.

## Manual and automatic installs

The same file records a second thing, as apt does: whether the install was
asked for by name (`manual`) or came in as somebody's dependency (`auto`).
`-s host_qemu` marks qemu manual and the forty packages it pulls in auto;
`-s host_glib2` afterwards marks glib2 manual without building anything,
because a package asked for by name is the user's from then on. `--upgrade`
and `--rebuild` give the new install the mark of the one it replaces; a
one-word record predates the mark and reads as manual, which every install
was until there was a way to say otherwise.

`--autoremove` removes every auto install that nothing kept needs — kept
being the manual installs and, transitively, what they need, each
dependency at the version it was built against (the `against:` lines of
`.install`, else the one version present, else the default; every version
present when there are
two and no record says which). Dependents go before their dependencies, and
`-d` lists without removing. So `-u host_qemu:8.2.0` followed by
`--autoremove` takes the QEMU and then whatever only that QEMU needed,
leaving what another QEMU or the user still wants.

`--mark-manual PKG[:VER]` and `--mark-auto PKG[:VER]` move an install from
one side to the other. They select exactly what `-u` would with the same
arguments — the same `-a`, `-b`, `-c`, version and `ALL` rules, the cross
compilers left out of `ALL` unless `-f` — and `-d` shows the selection
without writing it.

CMake detects stale packages at configure time via `--check-for-updates` and
fails the build with a clear message that says what to run. It asks with
`--needed-by-tilck`: a build stops for what it uses, and not for a GCC that is
there to build QEMU (see [What a build of Tilck uses of the host's
packages](#what-a-build-of-tilck-uses-of-the-hosts-packages)).

That answer is good until something it was read from changes, and then
`make` runs CMake again. What it was read from is the package manager's to
know, so CMake asks: `--list-inputs` prints the files and directories, one
per line, and they become `CMAKE_CONFIGURE_DEPENDS`. They are:

  * the sources of the package manager, all of `scripts/pkgmgr/*.rb`: a
    recipe is code, and any of it can be in a digest;
  * the tables under `other/`: the versions, the pins, the versions of the
    cross compilers (whoever reads one names it through `ConfTables`, which
    is what puts it in the list);
  * for each install the check looks at (`-a`, `-b` and `--needed-by-tilck`
    say which, as for the check), the patches applied to it, the files its
    recipe reads from the repository, and the directories where a patch of it
    could appear.

A change that turns out to concern no install costs one run of CMake. What
is not a file of the repository is not in the list: after an install is
removed, or the host's libraries move, the next configure says it, not the
next `make`.

## Build identity

A version number is not enough to say an install is current. Add a patch
to a package, change a configure flag, edit the build steps — the version
is the same and what is installed no longer matches the sources it claims
to come from.

So each install records what it was built FROM, in a hidden
`.build_inputs` beside what was built: a digest of the *recipe* -- the
build steps, which are data (`scripts/pkgmgr/recipe.rb`), so that what
is hashed is exactly what runs -- plus a digest of every *file* of the
repository it takes in, and the *sources* it was built from: each cache
file by name with what `other/pkg_hashes` pinned it to (see [Pinned
sources](#pinned-sources)). The Ruby around a recipe may change freely;
only a step it emits can move the digest.

```
format: 7
recipe: sha256:967e5ceb5671de5407942fc913c13bf4
source: mtools-4.0.49.tar.gz sha256:2a9c8e...
syslib: /usr/lib/ld-linux-x86-64.so.2 sha256:d011113b7054c641c8ca064f58bcc238
syslib: /usr/lib/libc.so.6 sha256:e221b10fee9ee4776d8f0f1701253bc0
```

The files are the patches that were applied, and every file of the
repository that a step reads.

The patches of a package are in `scripts/patches/<package>/<version>/`,
and the ones that only one architecture needs in a directory of its name
under that. An install is built from the first and from its own of the
second, and its record names those: a change to a patch of tcc for riscv64
makes the two installs of riscv64 stale, and not i386's.

The files that a step reads are `other/busybox.config`, which busybox's
recipe copies in as `$SRC/other/busybox.config`, and u-boot's config in its
board's directory. Nobody declares them. They are found in the steps
(`Recipe.repository_files`: whatever a step names under `$SRC` and does
not write), so a recipe that starts reading a file cannot forget to say
so; a directory or a pattern is refused, since it is no one file's
content. A package can say that the content of one is of no consequence
(`incidental_files`): host_mconf copies busybox's config only because
kconfig wants one to be there.

A record from before sources were written is judged on what it says,
not called stale for a line it could not have; the first run that writes
to the tree gives it the line where the cache can still vouch for the
file (the file is there, and it is what its pin names).

Beside it, `.install` says what the install *is*:

```
format: 1
name: host_qemu
version: 9.2.0
coords: linux-x86_64/any/gcc-14.4.0
origin: pinned
mark: manual
host: linux-x86_64 omarchy-4.0.4 gcc-16.2.1
stack: gcc-14.4.0
against: host_gcc 14.4.0
against: host_glib2 2.88.3
```

The identity as written — name, version, coordinates, the host that wrote it
— so that a reader can hold the path to the record, and a move of the schema
can re-judge an install from the record rather than from a path read with
yesterday's rule. Then the two facts a path cannot say (`origin:` and
`mark:`, above), the stack the install belongs to, and which version of each
dependency it was built against. That last is knowable only while the
request that pulled it in is being resolved — mpfr asked alone answers gmp's
default, while the GCC that asked for it pinned another — and a rebuild of
the install on its own, later, builds against the same one.

The two files are kept apart on purpose: `.build_inputs` is compared to decide
whether an install is stale, and nothing in `.install` is a change to what
the install was built from. Every record the package manager writes —
these two and each stack's `stack.conf` — is one shape
(`scripts/pkgmgr/record.rb`): `key: value` lines, `format:` first, a key
repeated once per value, a key the reader does not ask for ignored, a line
with no separator a broken file. A tree from before the records is brought
forward the first time anything is written to it: `.install` is derived
from the path and the older pair it replaces (the host left unsaid, since
nobody wrote it down), and a `.build_inputs` of the older spelling is
rewritten with its digests as they are.

`--check-for-updates` compares each record against the sources present
now, and tells four states apart:

| state | meaning | remedy |
|-------|---------|--------|
| `ok` | built from the sources we have | — |
| `changed` | built from something else | `--rebuild` (or `-s <pkg>:<ver> -f`) |
| `broken` | not whole: see below | `--rebuild` (or `-s <pkg>`) |
| `unknown` | at a version that this source tree does not build | none is needed |

**Only a version that this source tree builds is judged**, and each of them by
itself: the default one, those that the package offers (the GCCs, the QEMUs),
and those at which another package pins it (`PackageManager#known_versions`; the
same versions have their pins in `other/pkg_hashes`). The tree keeps no recipe,
no patches and no pins of a version that it has moved on from, and has none of
one that a newer checkout has installed. So nobody could say whether such an
install is up to date, nor build it again: the check, `--rebuild` and CMake
ignore it, whole or not, and what only it was built against does not have to be
there. It can go on being used until you remove it, and `-l` shows it as
`unknown`. In an older checkout it is the other way round: there the older
version is the one that is judged.

So it is with a whole host stack whose compiler is at such a version. Nothing
can be built into it any more, so nothing in it is judged, whatever its own
version is (`PackageManager#builds?`), and nobody asks for the compiler if it is
gone. `-L` lists the stack for as long as something is in it.

**An install is whole, or it is not installed.** It is whole when it has its
expected files and its `.build_inputs`. That is the last file a build writes, all
of it at once, when nothing can refuse the install any more: a run that is killed
at any instant before leaves an install without it (`scripts/pkgmgr/whole.rb`).
Such an install is `broken`: no build uses it, and `--check-for-updates` lists it
under `NEEDS_REBUILD`, so CMake does not build. `--rebuild`, or `-s` of it or of
what needs it, repairs it: it is removed, and built from the sources again. Why it
was there is kept: a version that was pinned stays pinned, and a package that you
asked for by name is still yours when it is built again for another one.

`-C` changes an install where it is, with no old one to put back: from the start
of its `make` to the end the install is not whole, and it stays so if that fails
or is stopped, until the next `-s` builds it from the sources. No other package
manager can build it meanwhile. One can while the menu is open: if the install
is another one then, or none, `-C` says so and builds nothing.

**A rebuild of a dependency does not make what was built against it stale**,
not even a rebuild from another recipe. Of the packages an install was built
against (`against:` in its `.install`), only one that is no longer there is
reported, and what has to be done depends on its version:

  * this source tree still builds that version: `NEEDS_INSTALL`, and `-s` puts
    it back. Nothing that was built against it has to be built again;
  * it does not, so nobody can put it back: `NEEDS_REBUILD`, for the installs
    whose own record names it. `--rebuild` builds each against the version
    that a new install would get, and installs that one first if it is not
    there. What was built against *those* installs is not touched.

This is read from the tree each time, so it is the same whether the removal was
forced, was killed, or was done by hand. A Tilck stack was not built against
anything, whatever its record says: it is a list of packages, and it is content
with whichever version of each is there.

**A recipe is only a recipe at some coordinates.** A build step may name
the archiver as `#{default_arch.gcc_tc}-linux-ar`, so the same version
installed for two architectures was genuinely built from two different
recipes. Each record is therefore written, and checked, against the
recipe as it reads at *that install's* coordinates. A digest quoted
without the coordinates it was computed for means nothing.

The digest must also be **reproducible**: it may depend on the sources
and on nothing else. A flag naming an absolute path built from the
current working directory once made the same tree report as stale from a
build directory and fresh from the repository root — an instrument that
invents work is one people learn to ignore.

So a recipe never says a value of the machine it is read on, or of the
shell that reads it: it names it by a **token**, which a build expands
when it runs (`Package#build_tokens`). `$SRC` and `$PYTHON` are two, and
`$HOST_CC` and `$HOST_CXX` are the host's own compiler: the command that
`$CC` and `$CXX` name, or gcc's, at its full path and by the name it was
given. A link there is not followed, since what a compiler does depends on
the name it is called by: `clang++` is a link to the C driver, and the `gcc`
in ccache's directory one to `ccache`. Which compiler
that is does not make an install stale: a package that depends on it
declares the `:compiler` tier, and has it in its coordinates. Two tests
hold every recipe to this: one reads the sources for a value of the
machine (`tests/test_lint_ambient.rb`, R4), and one renders every recipe
as another machine and another shell would, and compares the digests
(`tests/test_recipe_stability.rb`).

Until format 5 of the record, a recipe said the command of the host's
compiler, `/usr/bin/gcc`, so its digest cannot equal one computed today.
Such a record is **judged in its own terms**: the digest is computed once
more from today's steps, with the command in place of the token, for
each command the compiler that built the install answers to here
(`.install` names it, `host:`) and for the one in effect. If one of those
digests is the recorded one, every other word of the steps is the same,
and the install is current; if none is, some step has changed, and it is
stale. Nor does such a record say what was in the files the recipe read
other than the patches, and there the copy that the install keeps speaks
for it (`Package#kept_copy`): busybox's `.config`, and the one u-boot's
kconfig set aside. And until format 6 a record named the patches of every
architecture: a line about another's, as the path in it says, is passed
over, whatever has become of that patch since. The record is read this
way each time and never rewritten, so a checkout from before reads the same
tree as it always did.

One package, freedoom, was built around a recipe that was empty, by code of
its own, and the records of the time have the digest of that. It is a
recipe now, and says what the empty one stood for: the steps that ran, as
they were then (`Package#former_recipes`). An install made then is read as
built by those, so it is current for as long as they are the steps of today,
and stale with the first one that changes.

### Which installs a question is about

`--check-for-updates`, `--rebuild` and `--upgrade` are about **one target**
unless told otherwise, and look at the installs of that target and no other
(`Planner.targets_of`, `Planner.of_target?`):

| command line | targets |
|--------------|---------|
| nothing | `ARCH` and `BOARD` of the environment, or their defaults |
| `-a <arch>`, `-b <board>` | that arch, that board |
| `-b ALL` | every board of the arch |
| `-a ALL` | every arch, at every board |

The installs of a target are those of the packages that build for it:

  * of a **target package**, the installs where one made now for this target
    would go: its arch, its board, and the version of the cross compiler in
    effect (`GCC_TC_VER`). The x86_64 gnuefi is i386's as well, since an
    install for i386 makes both;
  * of a **host tool** or a **source-only** package, every install, in
    whichever stack it is: every target is built with those. A host tool
    for one board belongs to that board.

`-H <stack>` leaves out the installs that belong to another host stack, so
`--rebuild -H 16.2.0` builds again what is stale in that stack, its GCC
included, and nothing of the others (`Planner.of_stack?`). What belongs to no
stack, a target package or a tool built by the distro's compiler, is looked at
with it as without it. `--upgrade` is about one stack in any case: the one that
`-H` names, or else the default one.

So an i386 configure does not stop for a busybox of riscv64, nor for a
u-boot, which only riscv64 has; and `-a ALL` sees all of them. An install
made by another version of the cross compiler is no target's, with `-a ALL`
too: a run is in one `GCC_TC_VER`, and could not rebuild it where it is.
Each install is judged at its own coordinates, and the answer about several
targets is what the answer about each comes to, together.

CMake asks about what it is configuring, whatever the environment
says (`PKGMGR_ENV` in `CMakeLists.txt`: the tree, the arch, the board,
the cross compiler's version and the host's compiler), and prints the
same words beside the remedy, which has to be run for the same target.

### What a build of Tilck uses of the host's packages

Most of the host's packages are there for one thing, to build several versions
of QEMU, each with the GCC, the C library and the GTK of a host stack. No build
of Tilck links or runs any of them. An update of the distro's glibc makes every
GCC of ours stale, and that is no reason for a build of Tilck to stop.

So each host package says whether a build of Tilck uses it, with one flag in
its own file, `needed_by_tilck: true` (`Package#needed_by_tilck?`). The default
is that it does not. These do:

| package | what uses it |
|---------|--------------|
| `gcc-<arch>-musl` | the kernel, the bootloaders and all that runs on Tilck |
| `host_elfhack` | the kernel file, the legacy bootloader, the unit tests |
| `host_mtools` | the disk images |
| `host_ncurses` | `coverage-viewer`, which each `make` builds and links to it |
| `host_gtest` | the unit tests |
| `host_mconf` | the menus of `run_config` |

"Uses" means that the build system has the path of an install of it, in a CMake
file or in a template of `scripts/templates`, for whichever target: CMake
cannot know which one will be made, so an optional one counts as the others.
QEMU is not among them, though the `run_*qemu` launchers can start one of a
host stack (`-q`): they ask where it is when they run, and nothing of a build
is made with it. **The GCC of a host stack gets the flag on the day that the
unit tests are built with it**, and with it whatever that build links or runs of
its stack.

The flag is a question for the host's packages only. The target packages are
what Tilck is made of, and the source-only ones are few (lcov, which makes the
coverage report, is one): a build is always asked about those.

`--needed-by-tilck` narrows four modes to that, and is refused in the others:
`--check-for-updates`, `--list-inputs`, `--rebuild` and `--upgrade`. What they
say, and do, is what they say and do without it, less what is about a host
package with no flag. CMake asks the first two with it, and names the last two
with it as the remedy, so that one stale tool costs one small build and not six
GCCs. For a person who looks at the whole toolchain nothing changes: without
it, and in `-l`, every package is looked at.

A host package that a build begins to use, and that does not have the flag,
would be used when it is stale without a word. So a test reads the CMake files
and the templates, finds the host packages that they name, and wants the flag
on each of them, and on no other (`tests/test_cmake_asks.rb`).

## How the build system finds the toolchain

CMake does not construct install paths. It asks:

```
$ ./scripts/build_toolchain -q --print-layout
ARCH=i386
BOARD=pc
HOST_DISTRO=ubuntu-22.04
HOST_CC=gcc-11.4.0
TCROOT=/home/user/tilck/toolchain5
PKGS_HOST_PORTABLE=.../linux-x86_64/any/any/pkgs
PKGS_HOST_DISTRO=.../linux-x86_64/ubuntu-22.04/any/pkgs
PKGS_HOST_CC=.../linux-x86_64/ubuntu-22.04/gcc-11.4.0/pkgs
PKGS_NOARCH=.../noarch/any/any/pkgs
PKGS_TARGET=.../tilck-i386/pc/gcc-13.3.0/pkgs
PKGS_TARGET_<arch>=...              # one per arch, at its own default board
```

The alternative is the schema written down twice, and the copies drift:
CMake went on describing toolchain4's layout after every install had
moved, so a build looked for directories nothing creates. `Coords`
(`scripts/pkgmgr/coords.rb`) stays the only thing that knows what a path
looks like.

The answer also carries `ARCH`, `BOARD`, `HOST_DISTRO` and `HOST_CC`,
which CMake derives independently. They are compared, and a
disagreement stops configure rather than surfacing much later as a
missing file in a subtree nobody thought to look at.

Which directory the toolchain itself lives in is named once, in
`other/toolchain_conf`, and read by the bash bootstrap, the package
manager, CMake, the root `Makefile` and the CI test wrapper. A
generation bump moves every path, so a consumer left behind looks for a
directory that is not built any more.

## Atomic installs and signal safety

All package installs go through a **staging directory** (`toolchain5/staging/`).
The flow:

  1. Download to `cache/` (or use cached tarball)
  2. Remove `staging/<pkg>/<ver>/`, if a build that failed or was stopped left it
  3. Extract there
  4. Apply patches + configure + build in staging
  5. Verify `expected_files` in staging
  6. **Atomic `mv`** from staging to the final location

**A build always starts from its sources, never from the tree of another one**:
that tree may be patched already, or be for another architecture, which its
path does not say, and reusing it saved no more than an extraction.

The final install directory is **never** in a partial state. Either it doesn't
exist (package not installed) or it was atomically moved after full verification.

A removal is as whole: it renames the install to `staging/removed/` and deletes
it there. What a removal that was killed had still to delete is no install any
more, and the next run that writes deletes it; a question or a dry run does not.
Only where the rename is refused is the install deleted in its place: in a
container, for one that came with the image.

### An install can be refused when it is in place

Some checks have to look at an install where it lives. A program has its final
paths baked in, and finds its loader and its libraries in the stack's sysroot,
which is composed with the install in it. So after the move come, in this order:

  1. the package's `postconditions`;
  2. the composition of the sysroot, which refuses a file that two packages have;
  3. what the package can check only with that sysroot (`post_sysroot_check`:
     that g++ makes portable programs);
  4. the portability audit, for a `:stack` package.

An install that can still be refused is not installed yet: it has its `.install`,
and no `.build_inputs`. Until that is written, **a build that is refused, that
fails in any other way or that is interrupted leaves what is installed as it
was**:

  * a package that was not there is not there: no directory, no record, nothing
    in the sysroot, and no stack if it was the first install of one;
  * with `--rebuild`, the old install is back where it was, the same files with
    the same records, and so is the sysroot;
  * what was installed before it in the same run stays.

An install and what it changes of its stack are accepted in one instant: a stop
before it leaves all of the old, one after it all of the new. And the old is put
back whole: a second Ctrl-C that comes meanwhile is heard when that is done
(`scripts/pkgmgr/stops.rb`).

The run ends there, says why, and exits with 1.

This is the work of the executor (`Executor.build`), the one that sees all of
what a build changes: the installs, the manifest of the stack and its sysroot.
Whatever a build is about to write over is moved to `staging/replaced/` first,
at the path that it has in the toolchain; it is moved back, or removed once the
new install is accepted. The place of an install is held meanwhile by a directory
with its `.install` alone.

A run that is killed (`SIGKILL`) can move nothing back: the old install is then
still under `staging/replaced/`, and what is in its place, that directory or a new
install that was not accepted yet, is not whole and reads as one to rebuild. **The
next build of the same package and version puts the old one back first**, unless
the new one is whole, and then goes on as any other: so the old install is lost
only for a new one that is accepted, however many builds are killed or fail in
between. Under `staging/` there is at most one tree of a build and one old install
for each package and version. A removal takes the old install that is there too.
A sysroot that a killed run left out, or left with links into an install that is
gone, is composed by the next run that writes. Nor does a killed run end what it
had started: that runs on, and the next build waits for it (see "One package
manager at a time").

`-s <pkg> -f` and `--rebuild` do the same with what they build: each new install
takes the place of the old one when it is accepted, and not before. They differ
in what that is. `--rebuild` is about every install that is stale or broken, each
at its version and against what it was built against. `-s -f` is about the
packages named, stale or not, built as if they were asked for for the first time.
So `--rebuild -f` would say nothing more than `--rebuild`, and is refused, as is
`-f` in any other mode than `-s`, `-u` and the marks.
A file that has moved from one package to another is the one thing that this does
not go through, as the old install of the first still has it: remove both, and
install them.

**A stop (`SIGINT`, `SIGTERM`, `SIGHUP`, `SIGQUIT`) ends the run in one way,
wherever it comes**: what the run had started is ended, what it had set aside is
put back, the locks are let go, and then one line, `*** Interrupted ***`, is
printed and the exit status is 1. It is an exit and not a failure: nothing is
said to have failed, and nothing after it is begun. That is so from the loading
of the program to its last check, in the modes that only answer too
(`scripts/pkgmgr/stops.rb`); a signal that is ignored, as by `nohup`, stays so.
The staging directory stays as it is, as after a build that failed, for its logs,
until the next build of the same package and version removes it.

**A stop leaves nothing half done; only a `SIGKILL` ends the run at once.** In a
removal it waits until the install is gone and the sysroots are composed without
it, and the removals that are left are not begun. That can take a few seconds:
the largest install, a GCC of 2 GB, is deleted in less than a tenth of one, and
the sysroots of six stacks are looked at in 2.3 seconds, with half a second for
each that changes. It is longer when another package manager is installing into
one of the stacks: its sysroot is waited for.

**What a build started ends before the package manager does**, whoever got the
signal: a Ctrl-C in a terminal, a `kill` of the package manager alone, a terminal
that is closed. The `make`, and all that is under it, is asked to end, and killed
if it has not after five seconds; a second Ctrl-C does not wait for that. Only
when nothing of it is left is the old install put back and the lock of the build
free, so nothing writes any more where the next build begins. It is so for all
that runs during a build, from the clone of a source to the last check
(`scripts/pkgmgr/program.rb`).

A program that writes to a log is in a process group of its own, which is how all
of it can be told at once: a Ctrl-C reaches the package manager alone, and that
one passes it on. So it does with a Ctrl-Z: the build stops, and goes on after
`fg`. A program that has the terminal, as the menu of `-C` or a `git` that asks
for a passphrase, stays in the group in the foreground, since any other is
stopped when it reads the terminal.

## Pinned sources

A source is declared as a URL and a name, and until the pins that was
the whole of it: whatever answered at the URL was the source, and
whatever was in the cache under the name was trusted. `other/pkg_hashes`
pins each cache file to one thing, by the name the cache knows it under,
and the package manager refuses a file that is anything else:

```
aarch64-musl-1.2.5-gcc-13.3.0-x86_64.tar.bz2: sha256:<64 hex>
acpica-R2024_12_12.tgz: git:<40 hex>
binutils-2.43.tar.xz: sha256:<64 hex>
distlib-0.3.9-py2.py3-none-any.whl: sha256:<64 hex>
zlib-v1.2.11.tgz: git:<40 hex>
```

Two kinds of pin, because two kinds of file reach the cache. A file
downloaded as it is -- a release tarball, a forge's tag archive, a wheel,
the prebuilt compilers -- is pinned by the sha256 of its bytes, in full,
so that a line can be compared by eye with the upstream's published
sums. A source we clone and pack ourselves is pinned by the *commit* the
clone must resolve to: the archive is ours and its bytes depend on how
we pack it, while the commit is what upstream published and survives a
change of compression. Which kind a source needs is the source's to say
(`SourceRef#fetch_via_git?`), never the file's extension, and a lint
(`tests/test_lint_sources.rb`) holds the table to the registry: every
file the registry can fetch on this host has a line of its kind, and
every line names a file some host's registry produces.

A cache name is looked up exactly as written and never parsed. Upstream
files keep the upstream's name; a packed clone is `<name>-<ver>` with the
packer's extension (`Cache::Pack`); where the bytes depend on the host,
the host is in the name. The registry checks at every start that no two
sources spell one name, compared case-insensitively.

The check runs at every use of a file. A download is what its pin names
or it is not kept: a wrong one is set aside under `cache/rejected/` with
its digest shown against the pin's; an unpinned one is left in place,
unrecorded, and the tool prints the line to add. A clone is checked at
`rev-parse HEAD` before it is packed -- a tag upstream moved fails
there -- and the pack says its commit in `.ref` at the top of its tree,
so that a cached pack can be checked without cloning. A pack carries no
`.git`. Every archive is checked again right before it is extracted.

Beside the pins the cache keeps its own record, `cache/.hashes`: what the
bytes under each name were when the package manager placed them, checked
and found right. A file whose digest is not the recorded one has been
damaged since -- a disk, a copy, a partial protocol that is not ours --
and is set aside and fetched again. A file that is gone -- deleted by
hand -- is not damaged: its record goes with it, and the file is fetched
again by the usual rules and recorded afresh. The bootstrap Ruby, fetched
by bash before there is a package manager, is held to the same table and
the same record (`scripts/bash_includes/script_utils`).

Nothing reaches a build from the network. What an upstream keeps as git
submodules, and its build would fetch at build time from a `.git` the
pack does not carry, is declared instead: a package's `subsources(ver)`
name a `SourceRef` each, the version to fetch it at and where in the
tree it goes, and they are fetched, pinned and recorded like the
package's own source and placed in the extracted tree before the recipe
runs. micropython is the case: `micropython-lib-v1.26.0.tgz` and
`mbedtls-v1.26.0.tgz`, each at the commit micropython v1.26.0 pins for
it, in place of `make submodules`. host_qemu is the other: from 9.2 on, its
tarball has no dtc, but a file that names the commit for meson to clone. That
commit is the version of the subsource, so the QEMUs that name the same one
share `qemu-dtc-<commit>.tgz`. The Python packages that a QEMU's configure
would get from PyPI are wheels that host_python installs from the cache. And
where a configure can be told to fetch nothing, it is, QEMU's with
`--disable-download` and every package that meson configures with
`--wrap-mode=nodownload`: a fetch that a new version brings stops the build.
That does not stop meson from building a library that it does not find from a
source that is in the tarball already, so what `subprojects/` holds in a new
version is worth a look. Builds also run with git's repository discovery
stopped at the toolchain root, so an upstream that asks `git describe` for its
version banner is not answered by this checkout.

A new package, or a new version of one, fails the lint until its line is
added. The line comes from the upstream's published sum where there is
one, or from the tool: the first fetch prints it.

## One package manager at a time

Two package managers on one tree -- two shells, a tree shared over
`TCROOT_PARENT`, two CI jobs -- used to corrupt each other in every
place they both wrote. Each of those places is one thing, and one thing
is held by one process at a time (`scripts/pkgmgr/lock.rb`): an advisory
`flock` on a small file named for it under `cache/.locks/`, taken for the
duration, released with the process whatever happens to it. The same
call on Linux, FreeBSD and macOS, and on NFS v4.

- **A cache file** is one process's while it is fetched, checked, recorded
  or set aside, and every reader's while it is read: the lock is exclusive
  for a download or a clone, shared for an extraction, so readers do not
  wait on each other and a writer waits for all of them. The download's
  partial file lives under the same lock.
- **The cache's record** (`cache/.hashes`) is read, changed and written
  back under its own lock, so two processes recording at once keep both
  entries.
- **A build** holds its staging directory from the fetch through the
  extraction, the build, the move into place and the checks of what is in
  place. A second package manager asked for the same build waits, prints
  who it is waiting for, and then finds the install accepted and nothing
  to do; or refused, and builds it. Two packages that build
  the same sources (ncurses and host_ncurses) share the directory and
  therefore the lock.
- **The sysroot of a stack** is held from its composition until the install
  that it was composed for is accepted, or is taken back out. Who gets it next
  reads the tree again, so what two package managers install into one stack at
  once is all in it.
- **A lock is also held by what its holder started.** `flock` belongs to the
  open file, and every program of a build inherits it. So after a `SIGKILL`,
  which nobody hears, the next build waits for what is left of the killed one,
  and does not begin while a `make` still writes in its directory. It says
  which file it waits for, and `lsof <file>` names who holds it. That can also
  be a server that a program of the killed build started and that stays for
  longer, as a compiler cache has: ending it ends the wait. After any other end
  the package manager unlocks, whatever its programs left behind.
- **The temporary directory** under the cache is one per process,
  `cache/tmp.<pid>`; one left by a process that died is swept by the next
  to look, one whose owner runs is kept.

Nothing is ever deleted from the lock directory: a lock file is a name,
and removing one under a holder would let a second holder in through a
new inode. The lock directory is under the cache, which `--clean` keeps.
The bash bootstrap, which fetches Ruby before there is a package manager,
uses a `mkdir` lock for the same files, `flock(1)` being Linux's alone.

`tests/test_parallel.rb` runs several package managers as real processes
against a throwaway tree, half of them building one package and half
their own, with real tarballs served by the test, and checks the tree they
leave. It is written to run on FreeBSD and macOS as well.

## Resumable downloads

HTTP downloads are resumable. If a download is interrupted or cut off, the
partial file is preserved in `cache/partial/` and the next attempt (a retry, or
the next run) resumes from where it left off using the HTTP `Range` header. If
the server doesn't support resume (returns 200 instead of 206), the partial
file is deleted and the download restarts. If there is nothing after what is
there already (416, with that length), the file is whole, and is checked like any
other. If the range is invalid (any other 416), the partial is also deleted.

A stop (Ctrl-C) in a download is no failure of it. One line names the file and
says how much of it is kept for the next run, and the run ends as for any stop.

## Retried downloads and mirrors

A failed HTTP download is attempted again, like a clone: three times, two and
then eight seconds apart. Nothing is asked again after a stop (Ctrl-C).

A source can also name mirrors: other places that publish the same release
files (`mirrors:` on its `SourceRef`). Each attempt asks the upstream URL first
and then every mirror in order, so a host that has gone away costs one timeout,
not the build. A mirror is trusted for nothing: what it serves has to match the
file's pin in `other/pkg_hashes`, exactly as the upstream's does.

busybox falls back to Buildroot's source mirror, `sources.buildroot.net`, which
keeps every release file a Buildroot release has fetched, checked against
Buildroot's own hashes: busybox.net comes and goes. u-boot needs no mirror: it
is cloned from the GitHub mirror the U-Boot project keeps, since ftp.denx.de,
where its release tarballs were, stopped answering in November 2026.

## Retried clones

A `git clone` has nothing to resume, so a failed one is simply attempted
again: three times, two and then eight seconds apart. An upstream git server
can be slow rather than broken — `git.musl-libc.org` answers a 5 KB request in
anywhere between half a second and forty — and one failed attempt is not an
answer about the repository. Each retry starts by removing the destination
directory, since an attempt that died half-way leaves it behind and git
refuses to clone into a non-empty one. A stop in a clone, or in the packing of
one, leaves nothing of it in the cache, and the next run clones again.

The one exception is the `--branch <sha>` shot taken for a package pinned to a
commit (tcc): git rejects the same SHA every time, so that one gets a single
attempt and it is the full clone following it that gets retried.

## Package reconfiguration

Packages that support interactive configuration (busybox, u-boot) can be
reconfigured with `-C`:

```bash
./scripts/build_toolchain -C busybox
```

This runs `make menuconfig` in the installed package's source tree, then offers
to update the base config file (e.g. `other/busybox.config`) and rebuild. The
install's record is made to say which config it is built from now: with the base
file updated the install is current, without it the install needs a rebuild,
since what is installed is not what the sources say.

## Test infrastructure

The package manager has a comprehensive test suite with 1000+ tests. All tests
are run via `./scripts/build_toolchain -t`.

The tests run in a random order, a new one each time, and the first line says
which: `SEED=<n>`. A failure that depends on what ran before it is seen again in
the same order: `SEED=<n> ./scripts/build_toolchain -t`. (`--seed` is another
one, of the sampled lane: see [Correctness guarantees](#correctness-guarantees).)

### Unit tests

Unit tests use minitest (Ruby stdlib) with a custom pretty reporter. They
exercise the package manager's logic using `FakePackage` instances and stubbed
externals (no real downloads, builds, or network access):

  * **test_version.rb** — version string parsing and comparison
  * **test_dep_resolver.rb** — dependency graph algorithms
  * **test_package.rb** — Package base class (default?, installed?, needs_upgrade?)
  * **test_package_manager.rb** — PackageManager (install, uninstall, resolve, upgrade)
  * **test_install_flow.rb** — install flow for target/host/noarch packages
  * **test_uninstall.rb** — uninstall with all parameter combinations
  * **test_show_status.rb** — package listing output
  * **test_main.rb** — CLI option parsing + integration tests via Main.main()
  * **test_cache.rb** — HTTP download + tar extraction (uses in-process test server)
  * **test_resume.rb** — resumable download scenarios
  * **test_git_clone.rb** — git clone with mock git layer
  * **test_progress.rb** — progress bar rendering and update throttling
  * **test_package_coverage.rb** — edge cases for 100% coverage on package.rb
  * **test_pkgmgr_coverage.rb** — edge cases for package_manager.rb
  * **test_build_env.rb** — BuildEnv: merging, de-duplication, rendering
  * **test_deps_build_env.rb** — what a package publishes and what a consumer
    collects, including which version each dependency resolves to
  * **test_version_solver.rb** — version selection: defaults, pins, pins that
    displace a default, and pins that conflict

Key testing patterns:
  * `with_fake_tc` — creates a temp toolchain directory, pins ARCH to i386 and
    the host to x86_64 Linux, where the host stacks run: a test gives the same
    answer on every machine
  * `with_stubbed_externals` — replaces Cache/run_command/with_cc with test doubles
  * `with_mock_git` — replaces git commands with configurable mock
  * `TestHTTPServer` — in-process HTTP server for download tests (supports Range, redirects, errors)

**The suite has a budget** (`tests/budget.rb`): for all of the tests, for one
of them, for the start of the run that judges a mutant, and for the number of
the exhaustive lane's cases. It runs on every change and in part for each of
1250 mutants, so a second here is many minutes there. `-t` says at its end what
it took, in seconds of the machine where the limits were written down: a small
job that runs between the tests says how fast this one is meanwhile. A run of
the whole suite that is over a limit fails, and names the slowest tests. (On CI,
and on systems other than Linux, it only says so.) Before a limit is raised,
look at where the time goes: a test that waits should wait for what it waits
for, and not for a number of seconds.

### System tests

System tests install real packages, build Tilck, and optionally run Tilck's
own test suites:

```bash
# Install all packages + build for all architectures, at their default board
./scripts/build_toolchain -t --system-tests -a ALL

# ...for every board of every arch (i386/pc, x86_64/pc, riscv64/qemu-virt,
# riscv64/licheerv-nano)
./scripts/build_toolchain -t --system-tests -a ALL -b ALL

# Also run all 11 build generator configurations
./scripts/build_toolchain -t --system-tests --all-build-types -a ALL

# Also run Tilck's gtests + system tests (i386 and riscv64 only)
./scripts/build_toolchain -t --system-tests --run-also-tilck-tests

# Filter optional packages (faster iteration)
./scripts/build_toolchain -t --system-tests --test-packages-filter "vim|tcc"

# Dry-run: see the full execution plan without running anything
./scripts/build_toolchain -t -d --system-tests --all-build-types -a ALL
```

System tests wipe the toolchain once (keeping the cache, Ruby and the host
world), then, for each target -- an arch at a board -- install every default
and optional package from the cached archives and build Tilck with the
`EXTRA_*` flags of the optional packages installed. Tilck's own tests run
only at an arch's default board, which is the one QEMU boots.


### Correctness guarantees

The package manager's *logic* -- placement, identity, scoping,
dependency and version resolution, staleness, listing -- is held to a
stronger standard than "well tested". Four instruments, each answering
a question the others cannot:

**The lint** (`tests/test_lint_ambient.rb`) parses every source file
(with Ripper, via `tests/ruby_tree.rb`, so that the suite runs on any
Ruby the package manager does) and fails the suite if anything reads
`ARCH` or `BOARD` outside their definitions, the CLI boundary and
`Scope.env`, or compares an installation by part of a coordinate
(`.arch ==`, `.compiler ==`) outside `InstallSelector`. There used to
be a third rule, on scope variables written outside the methods that
opened and closed them; a scope is a value now (`scope.rb`), handed
to whoever asks a scoped question, and a package asked one unbound
raises (`Package::Unbound`) -- there is no block to open and nothing
to leave open. Every logic bug the package manager has had was one
of those shapes, and this is what makes the class unwritable rather
than merely caught. It also fails the suite if anything but the owners
reads a value of the machine, the command of the host's compiler first
(R4): a recipe names one by a token. And only `Program`
(`scripts/pkgmgr/program.rb`) starts what a build runs, or sends a
signal (R7): the few that are started elsewhere run when nothing is
built, or answer a question and are gone. And only `Stops`
(`scripts/pkgmgr/stops.rb`) handles a signal, or rescues what ends the
run (R8). The
allowlist lives in the test, each entry with a reason, and an entry
that no longer names a real method fails the test.

**The model** (`tests/model/model.rb`) is the contract as a program:
a world is a set of installations `(name, version, coordinates,
record, origin)`, and every command line is a pure function from
(registry, world, invocation) to (exit code, world', output). No I/O,
no packages, small enough to audit. It is validated before it judges
anything: every historical bug is a case in `test_model.rb` with the
answer written by hand, and the model's own laws (`select` is total,
dry-run changes nothing, determinism) hold.

**The laws** (`tests/laws.rb`) run around every command line the
suite drives, inside `TestHelper#run_cli`: the world after equals what
the model computes (L1, asked three ways: the tree against the model,
the planner's own answer -- `Planner.step` on the world before, its
plans applied with `Plan#apply` -- against the model, and the tree
against the planner's answer, so that a disagreement names its
layer); `-d`, or a mode that only answers, changed nothing, to the
last empty directory (L2); every installation sits where its
package says, judged at its own coordinates (L3); everything
installed carries a record that reads ok (L4); what the package
manager holds about the tree is what the tree says (L5 -- the world
is scanned once per announced change, and a change nobody announced
is a world that lies). A test about `-l`'s output is thereby also a
test that `-l` changed nothing. The runner prints how many lines were
judged and how many fell outside the model's grammar.

**The exhaustive lane** (`tests/exhaustive/`) is the theorem. For
twenty registry shapes -- one feature each -- it enumerates every
world of at most three installations, every invocation context, and
every command line in the grammar, and asks the planner and the model
the same question: the world is built in memory (`World.of` the
installs the case names), the command line is parsed by main's own
parser into a `Request`, and `Planner.step` and `Model.step` each say
what world it leaves and with what exit code, and what
`--check-for-updates` says. Nothing is written and
nothing is scanned: a case is a value, and costs a fraction of a
millisecond. One law is about the way there and not the end: each build
finds all that its package needs in the world that the actions before it
have left. About 6.7 million cases; `-t --exhaustive` runs them
all -- each shape cut into parts of some forty thousand cases, all those of
the worlds of a part, the parts spread over every core, what the cases of a
shape share built once -- in half a minute on a desktop and some ten minutes
on a CI runner, in every toolchain workflow and in the package manager's own
workflow (`ci-pkgmgr.yml`, which also runs the mutation job), and every `-t`
runs a fixed-seed sample of five thousand in less than a second. It self-tests
first (a world built in memory equals the scan of the same world built on
disk, install for install and record for record; the planner and the
model each answer twice alike; an empty plan applied is the identity;
a planted disagreement is seen) and refuses to run otherwise. A
failure prints its id, the world, the argv and both worlds; `--case
ID` replays it. What the executor makes of a plan is judged on disk,
once per kind of action, in `tests/test_executor.rb`: the tree it
leaves must equal the world the plan says it leaves. No build fails in
the model, nor in the lane: what a run leaves that ends at a build that
failed is what the actions before it leave, and that is judged there too,
once per thing that can refuse an install. What a run that is killed leaves,
at every instant at which the tree can change, and what the next run makes
of it, is in `tests/test_killed_runs.rb`. The worlds of the
lane carry the verdicts of their records, `:ok` or `:changed`, and at most
one install of a world is `:broken`; that a
verdict is right is asked first, over every way a record can have come
to be -- what the install was built from, what there is now, the host's
compiler then and now, the format that says it
(`tests/exhaustive/records.rb`), against `Model.judge` -- and all of
those run in every `-t`.

**The full lane runs with Ruby's JIT, and nothing else does.** `-t
--exhaustive` starts the lane's process with `RUBY_YJIT_ENABLE=1`, which every
Ruby from 3.2.0 on understands if it was built with YJIT, and ignores without a
word if it was not. (At the end of 2026 those of Debian 13 and Ubuntu 24.04 were
not, and those of Arch and Fedora 45 were.) The lane runs the same few hundred
methods for minutes, and takes a third less time with it. **Do not set the
variable for a shell or for a whole CI job:** everything else ends before the
compiling has paid for itself, and is slower. On one machine, with four CPUs and
Ruby 3.4.13:

| | without | with YJIT |
|---|---|---|
| the full lane | 216 s | 144 s |
| the suite (`-t`) | 23.6 s | 25.5 s |
| the mutation run | 242 s | 315 s |
| `--check-for-updates` | 0.36 s | 0.45 s |
| `--print-layout` | 0.13 s | 0.16 s |
| `-s zlib -d` | 0.13 s | 0.19 s |

`tests/test_jit.rb` holds who has it and who has not.

**Mutation** (`-t --mutation`, or `scripts/dev/claude/pmmutate` to
run a subset) is the certificate that the above is enough. Each of ~1250
sites in the logic core is rewritten one way it could be wrong -- a
comparison flipped, a conjunct dropped, a guard deleted, `nil` for `"ALL"`, a
scope not opened or not restored, the ways this tree has actually been wrong --
and the suite must fail. A survivor is a test that does not exist,
named to the line; a mutant that hangs is a walk without a bound,
which is a defect in the code. The score to defend is zero of either.
The unmutated suite must pass first, or nothing is judged. A mutant
is dead at its first failure, so what it costs is what runs before that one.
The unmutated run finds out which tests enter which method, and what each test
costs. A mutant then meets the tests that enter its method first, the cheapest
before the others, and after them **all the rest**: the order saves the time,
and nothing is left out for it (`tests/mutation/reach.rb`, `judge.rb`). The
sample of the lane is in that order too, a part per shape. Only the tests that
audit the sources rather than the behaviour (`SourceAudit`) do not run. At the
median a mutant dies in its third test, in a fifth of a second. A kill says
something only if the same tests pass in the same order without the mutant, so
at the end each of these orders runs once on the code as it is, up to the last
test that killed: that is the control, and no kill of an order that fails there
counts.
The suite sends real signals, and runs on somebody's desktop: a line whose
mutants must never run there is marked `# mutation: excluded -- <reason>`. A
test that sends nothing holds it, and every run names it with its reason. There
is one, in `program.rb`.

What this proves, mechanically, on every commit: for the catalogue of
shapes and worlds of up to three, the planner's answer equals the
model's, and what the executor makes of a plan is what the plan says,
for every kind of action and around every command line the suite
drives; the implementation reads its inputs only through their
owners; and every line of the logic core is defended by a test that
fails if it is wrong. What it does not prove: worlds of four or more
(the bound rises when a bug appears there -- none has), shapes
outside the catalogue (add one when a package with a new feature
appears), and anything about the real recipes or the network.

When a logic bug is found, the fix touches all four: the model says
the right answer (or is corrected first), a shape or a line is added
so the lane fails before the fix and passes after, and the mutant
that reproduces the bug is expressible and killed. See CLAUDE.md.

### Code coverage

Coverage is collected using Ruby's built-in `Coverage` module (no external gems).
When `--coverage` is combined with `--system-tests`, coverage from subprocess
`build_toolchain` invocations is merged into the final report — so the actual
package build logic (configure, make, install) contributes to coverage alongside
the unit test logic.

```bash
./scripts/build_toolchain -t --coverage                  # Unit tests only
./scripts/build_toolchain -t --system-tests --coverage   # Unit + system tests
```

The HTML report is generated at `coverage_html/index.html`.

## Adding a new package

1. Create `scripts/pkgmgr/mypackage.rb`:

```ruby
class MyPackage < Package
  include FileShortcuts
  include FileUtilsShortcuts

  def initialize
    super(
      name: 'mypackage',
      url: 'https://example.com/releases',
      on_host: false,
      is_compiler: false,
      arch_list: ALL_ARCHS,       # or a subset
      dep_list: [],               # e.g. [Dep('zlib', false)]
      default: false,             # true if part of the default install
    )
  end

  def expected_files(ver = nil) = [
    ["mybin", false],             # file that must exist after build
  ]

  def build_steps(ver = default_ver) = [
    Run(log: "configure.log", argv: ["./configure", "--prefix=$INSTALL"]),
    Run(log: "build.log", argv: ["make", "-j$PAR"]),
  ]
end

pkgmgr.register(MyPackage.new())
```

2. Add `require_relative 'mypackage'` to `scripts/pkgmgr/main.rb`.

3. Add the version: `VER_MYPACKAGE=1.0.0` in `other/pkg_versions` for a
   target package, or `HOST_VER_MYPACKAGE=1.0.0` in
   `other/host_pkg_versions` for a host one.

4. If it is a host package, and a CMake file or a script of the build uses it:
   `needed_by_tilck: true`, or a build will not stop when it is stale. A test
   says so if you forget (see [What a build of Tilck uses of the host's
   packages](#what-a-build-of-tilck-uses-of-the-hosts-packages)).

5. Run: `./scripts/build_toolchain -s mypackage`


[building]: building.md
