# SPDX-License-Identifier: BSD-2-Clause

require_relative 'early_logic'
require_relative 'arch'
require_relative 'version'
require_relative 'package'
require_relative 'cache'
require_relative 'package_manager'

#
# GCC's four maths libraries: gmp, mpfr, mpc and isl.
#
# GCC can fetch and build these itself -- contrib/download_prerequisites
# downloads them from gcc.gnu.org and drops them in its own source tree
# for an in-tree build. That is one fewer thing to package, and it cost
# us a compiler build the first time gcc.gnu.org failed to resolve:
#
#   wget: unable to resolve host address 'gcc.gnu.org'
#   error: Cannot download gmp-6.2.1.tar.bz2
#
# Nothing else the package manager builds behaves that way. Every other
# source is fetched once into the cache, resumably, and every later
# build is offline. So these are packages like any other, and GCC is
# pointed at them with --with-gmp and friends -- the configuration
# upstream documents for exactly this.
#
# All four are :distro. They are built by the system compiler and get
# linked into cc1, which is a build tool running on this host; what
# they link against never reaches anything the compiler produces.
#
# WHICH version belongs to which GCC is not decided here. It is
# HostGccPackage::PREREQS, because it is a fact about a GCC, and
# test_gcc_prereqs.rb checks that table against what each cached GCC
# tarball's own download_prerequisites says.
#
# Fetched from GCC's infrastructure mirror rather than each project's
# own home: it carries exactly the versions GCC pins, including isl,
# which is not a GNU project and whose old releases are awkward to
# find elsewhere.
#
GCC_INFRA = 'https://gcc.gnu.org/pub/gcc/infrastructure'

GMP_SOURCE = SourceRef.new(
  name: 'gmp',
  url:  GCC_INFRA,
  tarname: ->(ver) { "gmp-#{ver}.tar.bz2" },
)

MPFR_SOURCE = SourceRef.new(
  name: 'mpfr',
  url:  GCC_INFRA,
  tarname: ->(ver) { "mpfr-#{ver}.tar.bz2" },
)

MPC_SOURCE = SourceRef.new(
  name: 'mpc',
  url:  GCC_INFRA,
  tarname: ->(ver) { "mpc-#{ver}.tar.gz" },
)

ISL_SOURCE = SourceRef.new(
  name: 'isl',
  url:  GCC_INFRA,
  tarname: ->(ver) { "isl-#{ver}.tar.bz2" },
)

#
# What the four have in common: a plain autotools build, installed into
# their own prefix, static only.
#
# Static because of what consumes them. GCC links these into cc1 and
# friends; a shared build would leave the compiler needing four .so
# files at run time, found through a search path we would then have to
# keep true for every stack. Nothing else uses them, so there is no
# case for the shared variant.
#
class GccPrereqPackage < Package

  include FileShortcuts
  include FileUtilsShortcuts

  # The prefix a dependent passes to --with-<name>.
  def prefix_for(ver) = install_prefix(ver) / "install"

  # Every one of them: out-of-tree configure, make, make install into
  # DESTDIR, then lift the tree into place.
  def build_steps(ver = default_ver) = [

    Mkdir(path: "build"),

    Within(dir: "build", steps: [
      Run(log: "configure.log", argv: [
        "../configure",
        "--prefix=$PREFIX",
        "--disable-shared",
        "--enable-static",
        *configure_flags(ver),

        # The oldest of these -- gmp 6.1.0, pinned by GCC 11 -- fails
        # its own configure probe under C23 ("no, long long
        # reliability test 1", then "could not find a working
        # compiler"). See Package#host_compiler_gnu17.
        *host_compiler_gnu17,
      ]),
      Run(log: "build.log", argv: ["make", "-j$PAR"]),
      Run(log: "install.log",
          argv: ["make", "install", "DESTDIR=$DESTDIR"]),
    ]),

    # Move the staged prefix into place as a whole. NOT "$DESTDIR/." --
    # that is cp's trailing-dot idiom and FileUtils.mv refuses it when
    # the destination exists.
    Move(from: "$DESTDIR$PREFIX", to: "$INSTALL/install"),
    Prune(),
  ]

  # What this one needs told about the others.
  def configure_flags(ver) = []
end

class HostGmpPackage < GccPrereqPackage

  def initialize
    super(
      name: 'host_gmp',
      source: GMP_SOURCE,
      on_host: true,
      is_compiler: false,
      host_tier: :distro,
      arch_list: ALL_HOST_ARCHS.values,
      dep_list: [],
      default: false,
    )
  end

  def expected_files(ver = nil) = [
    ["install/lib/libgmp.a", false],
    ["install/include/gmp.h", false],
  ]

  # Which machine it is built for: said, and with no CPU in it.
  #
  # gmp's config.guess asks the CPU of the machine that builds, and calls
  # it by its name, nehalem-pc-linux-gnu. That name chooses the assembly
  # and is a -march for the C files, and the library is inside every cc1:
  # the same recipe made another compiler on each kind of CPU, and one
  # that could stop at an illegal instruction on an older one. The plain
  # name is the least that a CPU of the architecture has, which is what
  # gmp's manual says to give when a package is built for others.
  #
  # Not --enable-fat, the other way it has, although its bytes are the same
  # on every machine too. That library has the routines of each CPU and
  # picks a set when it runs, by the model of the CPU and not by what it
  # can do: 6.1.0 takes every Skylake for one with BMI2 and 6.3.0 every
  # Zen, and one sold without it, or a virtual machine that hides it,
  # stops at an illegal instruction. An Intel after Kaby Lake it does not
  # know, and gets the plain routines. And its C files are for the CPUs
  # that the distro's compiler is for by default, where these are told.
  def configure_flags(ver) = [
    "--build=#{scope.host.arch.gcc_tc}-pc-linux-gnu",
  ]

  # What gmp's configure adds for the C files of a plain x86_64: -mtune=k8
  # and -march=k8, the first CPU there was of it. That one has 3DNow!, which
  # no Intel ever had and no AMD of today has, and the compiler may use it.
  # It comes after the compiler's command and so has the last word, and a
  # CFLAGS of ours, in place of it, would replace the -O2 and the rest too.
  CFLAGS_OF_A_K8 = Regexp.new('(?<=athlon64 \| k8 \| x86_64\)\n)' \
                              '\tgcc_cflags_cpu=.*\n\tgcc_cflags_arch=.*\n')

  # So it adds nothing, and they are compiled for the CPU that every other
  # build of the system's compiler is (SystemCompiler). The assembly for a
  # plain x86_64 stays the choice of the name above.
  def build_steps(ver = default_ver) = [
    Substitute(path: "configure", subs: [[CFLAGS_OF_A_K8, ""]]),
    *super,
  ]
end

class HostMpfrPackage < GccPrereqPackage

  def initialize
    super(
      name: 'host_mpfr',
      source: MPFR_SOURCE,
      on_host: true,
      is_compiler: false,
      host_tier: :distro,
      arch_list: ALL_HOST_ARCHS.values,
      dep_list: [Dep('host_gmp', true)],
      default: false,
    )
  end

  def expected_files(ver = nil) = [
    ["install/lib/libmpfr.a", false],
    ["install/include/mpfr.h", false],
  ]

  def configure_flags(ver) = ["--with-gmp=$host_gmp/install"]
end

class HostMpcPackage < GccPrereqPackage

  def initialize
    super(
      name: 'host_mpc',
      source: MPC_SOURCE,
      on_host: true,
      is_compiler: false,
      host_tier: :distro,
      arch_list: ALL_HOST_ARCHS.values,
      dep_list: [Dep('host_gmp', true), Dep('host_mpfr', true)],
      default: false,
    )
  end

  def expected_files(ver = nil) = [
    ["install/lib/libmpc.a", false],
    ["install/include/mpc.h", false],
  ]

  def configure_flags(ver) = [
    "--with-gmp=$host_gmp/install",
    "--with-mpfr=$host_mpfr/install",
  ]
end

class HostIslPackage < GccPrereqPackage

  def initialize
    super(
      name: 'host_isl',
      source: ISL_SOURCE,
      on_host: true,
      is_compiler: false,
      host_tier: :distro,
      arch_list: ALL_HOST_ARCHS.values,
      dep_list: [Dep('host_gmp', true)],
      default: false,
    )
  end

  def expected_files(ver = nil) = [
    ["install/lib/libisl.a", false],
    ["install/include/isl/version.h", false],
  ]

  def configure_flags(ver) = [

    # isl spells it differently from the other three.
    "--with-gmp-prefix=$host_gmp/install",

    # For no CPU in particular, as gmp (above). Not told, isl's configure
    # asks the CPU for its number and looks for a -march by it, in an old
    # table: -march=k8, by one of its names, on every AMD of 64 bits,
    # nocona on a Pentium 4, and on the other Intels the name of a CPU of
    # 32 bits, which the compiler refuses. So a machine with an Intel
    # makes one library, and one with an AMD another.
    "--with-gcc-arch=no",
  ]
end

pkgmgr.register(HostGmpPackage.new())
pkgmgr.register(HostMpfrPackage.new())
pkgmgr.register(HostMpcPackage.new())
pkgmgr.register(HostIslPackage.new())
