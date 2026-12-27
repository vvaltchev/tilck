# SPDX-License-Identifier: BSD-2-Clause

require_relative 'early_logic'
require_relative 'arch'
require_relative 'version'
require_relative 'package'
require_relative 'cache'
require_relative 'package_manager'
require_relative 'system_deps'

LIBFFI_SOURCE = SourceRef.new(
  name: 'libffi',
  url:  GITHUB + '/libffi/libffi',
)

#
# host_libffi: glib's foreign-function interface, and the first
# autotools package of the host stack.
#
class HostLibffiPackage < Package

  include FileShortcuts
  include FileUtilsShortcuts

  def initialize
    super(
      name: 'host_libffi',
      source: LIBFFI_SOURCE,
      on_host: true,
      is_compiler: false,
      host_tier: :stack,
      arch_list: ALL_HOST_ARCHS.values,
      dep_list: [Dep('host_gcc', true)],
      default: false,
    )
  end

  def expected_files(ver = nil) = [
    ["install/usr/lib/libffi.so", false],
    ["install/usr/include/ffi.h", false],
    ["install/usr/lib/pkgconfig/libffi.pc", false],
  ]

  def build_env(ver)

    prefix = install_token / "install" / "usr"

    return BuildEnv.new(
      include_dirs:    [prefix / "include"],
      lib_dirs:        [prefix / "lib"],
      pkg_config_dirs: [prefix / "lib" / "pkgconfig"],
    )
  end

  def build_flags(ver = nil) = [
      "--disable-static",       # the sysroot ships shared libraries
      "--libdir=$SYSROOT/usr/lib",
      "--disable-multi-os-directory",  # keeps it out of lib64
      # The git tree carries no prebuilt info page, so make would run
      # makeinfo for one: not worth texinfo on the host for a page
      # nobody reads here.
      "--disable-docs",

      # For any CPU of the architecture, as all of a stack: what our
      # compiler does when nobody says a -march. Not told, configure asks
      # the CPU of the machine that builds and takes the -march for that
      # one, haswell or amdfam10 or, where it does not know the CPU,
      # core2. No --enable-portable-binary in its place: it asks too, and
      # makes a -mtune of the answer.
      "--with-gcc-arch=no",
  ]

  # autogen runs OUTSIDE the stack's toolchain, as it did: it builds a
  # configure script with the host's autotools, which are its to name.
  def system_deps(ver = nil)
    return [SystemDeps::AUTOCONF, SystemDeps::AUTOMAKE, SystemDeps::LIBTOOL]
  end

  def build_steps(ver = default_ver) = [
    # The git tarball has no configure script; autogen builds one.
    Run(log: "autogen.log", argv: ["./autogen.sh"]),
    *autotools_stack_steps(build_flags(ver)),
  ]
end

pkgmgr.register(HostLibffiPackage.new())
