# SPDX-License-Identifier: BSD-2-Clause

require_relative 'early_logic'
require_relative 'arch'
require_relative 'version'
require_relative 'package'
require_relative 'cache'
require_relative 'package_manager'

ZSTD_SOURCE = SourceRef.new(
  name: 'zstd',
  url:  GITHUB + '/meta/zstd/releases/download',
  tarname: ->(ver) { "zstd-#{ver}.tar.gz" },

  # The release directory is the tag, v1.6.0.
  remote_tarname: ->(ver) { "v#{ver}/zstd-#{ver}.tar.gz" },
  fetch_via_git: false,
)

#
# host_zstd: the compression library in our binutils and our GCCs.
#
# binutils compresses debug sections with it, GCC the sections of an object
# made with -flto. Both take the host's library when the host has one, and
# do without, silently, when it has none: what our tools could do depended
# on the machine that built them, and each update of the host's zstd made
# binutils and six GCCs stale. This is the one they are built with, on every
# host.
#
# A :distro package, for the reasons of GCC's maths libraries
# (gcc_prereqs.rb): built by the system compiler, static, and linked into
# programs that run on this host. One version for binutils and every GCC:
# none asks for a particular one.
#
# IT PUBLISHES NOTHING (no build_env), and that is on purpose. What a
# package publishes reaches all that depends on it, however far, and the
# whole host stack depends on the compiler: every package of it would find
# this library through pkg-config. QEMU looks for one, and would link code
# that was compiled against the distro's libc into a binary that carries its
# own. So binutils and GCC name it by its token, as GCC does gmp.
#
class HostZstdPackage < Package

  include FileShortcuts
  include FileUtilsShortcuts

  def initialize
    super(
      name: 'host_zstd',
      source: ZSTD_SOURCE,
      on_host: true,
      is_compiler: false,
      host_tier: :distro,
      arch_list: ALL_HOST_ARCHS.values,
      dep_list: [],
      default: false,
    )
  end

  def expected_files(ver = nil) = [
    ["install/lib/libzstd.a", false],
    ["install/include/zstd.h", false],
  ]

  # What the library is compiled with, beside upstream's -O3.
  FLAGS = [

    # Said and not left to the compiler's default: binutils' tools are
    # position-independent wherever the distro's gcc makes such programs
    # by default, and that gcc need not be $HOST_CC.
    "-fPIC",

    # No symbol of it is to leave the program it is linked into. A
    # program can also load the host's libzstd.so, with a library or a
    # plugin that wants it, and what the program exports is taken before
    # what the library has: two versions of zstd would run as one. cc1
    # exports all it is linked with, for its plugins, and a readelf with
    # libdebuginfod in it exported a hundred of these. The three macros
    # are upstream's own way to say so for the functions of the API,
    # which are otherwise visible whatever the option.
    "-fvisibility=hidden",
    "-DZSTDLIB_VISIBLE=", "-DZSTDERRORLIB_VISIBLE=", "-DZDICTLIB_VISIBLE=",
  ].freeze

  # The Makefile of the library alone: the programs are what would want
  # the host's zlib, lzma and lz4. No shared library, so that a consumer
  # that is told where this one is cannot be left needing it at run time;
  # and no .pc file, since nobody is to find it by searching.
  def build_steps(ver = default_ver) = [
    Run(log: "build.log", argv: [
      "make", "-C", "lib", "-j$PAR", "libzstd.a-release",
      *system_compiler.vars, "MOREFLAGS=#{FLAGS.join(" ")}",
    ]),
    Run(log: "install.log", argv: [
      "make", "-C", "lib", "install-static", "install-includes",
      "PREFIX=$INSTALL/install",
    ]),
    Prune(),
  ]
end

pkgmgr.register(HostZstdPackage.new())
