# SPDX-License-Identifier: BSD-2-Clause
#
# The real stack package definitions: tiers, dependencies, gating
# and the build-order invariants that keep the bootstrap possible.
#

require_relative 'test_helper'
require_relative '../zstd'
require_relative '../binutils'
require_relative '../linux_headers'
require_relative '../glibc'

class TestPortablePackageDefs < Minitest::Test
  include TestHelper

  # Register fresh instances rather than relying on the ones created at
  # file load: another test class's reset_pkgmgr! may have cleared the
  # registry before this one runs.
  def setup
    reset_pkgmgr!
    pkgmgr.register(HostZstdPackage.new)
    pkgmgr.register(HostBinutilsPackage.new)
    pkgmgr.register(HostLinuxHeadersPackage.new)
    pkgmgr.register(HostGlibcPackage.new)
  end

  def pkg(name) = pkgmgr.get(name)

  def test_all_three_are_registered
    for n in ["host_binutils", "host_linux_headers", "host_glibc"]
      refute_nil pkg(n), "#{n} is not registered"
    end
  end

  # The tier describes what a package's OWN binaries depend on.
  # binutils is built by the system compiler against the system libc,
  # so it is an ordinary distro package; the headers and libc it helps
  # produce are what belong to the composed sysroot.
  def test_binutils_is_a_distro_package
    assert_equal :distro, pkg("host_binutils").host_tier
  end

  def test_sysroot_contents_are_portable
    assert_equal :stack, pkg("host_linux_headers").host_tier
    assert_equal :stack, pkg("host_glibc").host_tier
  end

  # Building a libc is not something to stumble into, so none of it is
  # in the default set.
  def test_none_of_it_is_in_the_default_set
    for n in ["host_binutils", "host_linux_headers", "host_glibc"]
      refute pkg(n).default?, "#{n} must not be a default package"
    end
  end

  # Not in the default set is one thing; unreachable is another. The
  # stack used to be hidden behind TILCK_HOST_STACK, so `-s host_qemu`
  # answered "not enabled in this configuration" until you knew the
  # word -- for packages that are ordinary, buildable and asked for by
  # name. Staying out of the default set already says "do not stumble
  # into this"; the switch only said "you may not ask".
  def test_the_stack_is_not_gated_behind_a_switch
    for n in ["host_binutils", "host_linux_headers", "host_glibc"] do
      assert pkg(n).enabled?, "#{n} must be installable without a switch"
    end
  end

  # glibc compiles against the kernel headers, so the headers must be
  # installed first. Nothing else in the bootstrap has a dependency:
  # that is the whole point of building for the host's own triple.
  def test_glibc_depends_on_the_kernel_headers
    deps = pkg("host_glibc").dep_list.map(&:name)
    assert_includes deps, "host_linux_headers"
  end

  def test_the_headers_depend_on_nothing
    assert_empty pkg("host_linux_headers").dep_list
  end

  # ...which depends on nothing itself: the bootstrap starts there.
  def test_binutils_depends_on_our_zstd_alone
    assert_equal ["host_zstd"], pkg("host_binutils").dep_list.map(&:name)
    assert_empty pkg("host_zstd").dep_list
  end

  def test_the_bootstrap_graph_has_no_cycle
    DepResolver.validate_no_cycles(pkgmgr.build_dep_graph)
  end

  # Every one of them must resolve to a version, or the install would
  # go to a truncated path.
  def test_all_have_versions
    for n in ["host_binutils", "host_linux_headers", "host_glibc"]
      refute_nil pkg(n).default_ver, "#{n} has no version"
    end
  end

  # The floor that forced glibc 2.41 rather than 2.42: the first glibc
  # has to be buildable by the oldest supported host compiler, because
  # there is no compiler of ours yet. See the comment in glibc.rb.
  def test_glibc_is_within_the_bootstrappable_range
    assert pkg("host_glibc").default_ver <= Ver("2.41"),
           "glibc > 2.41 requires GCC 12.1+, which the oldest supported " \
           "build host (Ubuntu 22.04, GCC 11.4) does not have"
  end

  # What its configure looks for on the host and would link when it is
  # there, each answered with a no. With libgd in the host and no answer,
  # six stacks once got a program that ran against the system's.
  def test_glibc_takes_no_library_of_the_host
    argv = Recipe.all_argv(bound(pkg("host_glibc")).build_steps)
    for no in ["--disable-nscd", "--without-selinux", "--without-gd"] do
      assert_includes argv, no
    end
  end

  # The one package of a stack that the system's compiler builds, and only
  # its GCC can: said by name, since $HOST_CC is what $CC names.
  def test_glibc_is_built_by_the_systems_gcc
    argv = Recipe.all_argv(bound(pkg("host_glibc")).build_steps)
    assert_equal scope.host.system_compiler(cc: "gcc", cxx: "g++").vars,
                 argv.grep(/\AC(C|XX)=/)
  end

  def test_glibc_minimum_kernel_is_declared
    assert_equal "4.19", GLIBC_MIN_KERNEL
  end
end

#
# The zstd of our binutils and GCCs is in them, and nowhere else.
#
class TestOurZstd < Minitest::Test
  include TestHelper

  # What a package publishes reaches all that depends on it, and every
  # package of a stack depends on the compiler: with a pkg-config
  # directory published here, QEMU would find this library and link code
  # built against the distro's libc.
  def test_no_package_of_a_stack_is_offered_it
    with_real_registry do
      above = REAL_PACKAGES.select { |p| p.host_tier == :stack }
                           .select { |p|
        pkgmgr.dep_closure(p.name).include?("host_zstd")
      }
      assert_includes above.map(&:name), "host_qemu"
      for p in above do
        be = p.at(scope).deps_build_env
        said = [be.cflags, be.ldflags, *be.env({}).values].join(" ")
        refute_includes said, "host_zstd", p.name
      end
    end
  end

  # make runs the configures that look for a zstd, and the one at the top
  # does not pass on a variable it is given: said anywhere but around both,
  # it would be ignored, and the host's taken.
  def test_binutils_is_told_where_it_is_when_make_configures_it
    with_real_registry do
      told = pkgmgr.get("host_binutils").at(scope).build_steps
                   .find { |s| s.is_a?(Recipe::Within) }
      assert_equal %w[CC CXX ZSTD_CFLAGS ZSTD_LIBS LEXLIB], told.env.keys
      for name in %w[ZSTD_CFLAGS ZSTD_LIBS] do
        assert_includes told.env[name], "$host_zstd/install"
      end

      # ...and that no library of lex is needed: the host's libfl was on
      # the link line of ar and ranlib, which use nothing of it.
      assert_equal "", told.env["LEXLIB"]
      assert_equal %w[configure.log build.log install.log],
                   told.steps.map(&:log)
    end
  end
end

#
# A package of a stack runs on any host of its architecture. The audit
# holds its libraries to that, and does not see the CPU that its code is
# for: a configure that asks the machine which one it has is told not to.
#
class TestAStackPackageIsForAnyCpu < Minitest::Test

  include TestHelper

  # Its configure passes the CPU's answer on as a -march, and with
  # --enable-portable-binary as a -mtune.
  def test_libffi_is_told_not_to_ask_for_the_cpu
    with_real_registry do
      argv = Recipe.all_argv(pkgmgr.get("host_libffi").at(scope).build_steps)
      assert_includes argv, "--with-gcc-arch=no"
      assert_empty argv.grep(/portable-binary/)
    end
  end
end

#
# What a build misses, meson does not go and fetch: it stops, and what is
# missing becomes a package of ours. pango once built a fontconfig of its
# own, and fontconfig a gperf, each cloned while it configured. Every recipe
# is looked at, so that one which runs meson by itself is held to it too.
#
class TestMesonDownloadsNothing < Minitest::Test

  include TestHelper

  # The host that every package runs on, whichever this one is.
  LINUX = Host.env.with(os: "linux", arch: ALL_HOST_ARCHS.fetch("x86_64"))

  # Each command that configures something with meson, as [package, argv],
  # in the recipes of `packages` for every target there is.
  def configures(packages)
    out = []
    for arch in ALL_ARCHS.values do
      for board in arch.all_boards do
        at = Scope.new(**scope.with(arch: arch, board: board).to_h
                                .merge(host: LINUX))
        for b in packages.map { |p| p.at(at) }.select(&:supported?) do
          Recipe.walk(b.build_steps) { |s|
            next if !s.is_a?(Recipe::Run) || s.argv.first(2) != %w[meson setup]
            out << [b.name, s.argv]
          }
        end
      end
    end
    return out.uniq
  end

  # The packages with one that may download: it says no mode, or another
  # one, alone or beside the right one.
  def wrong(packages)
    return configures(packages).reject { |_, argv|
      argv.grep(/wrap.mode/) == ["--wrap-mode=nodownload"]
    }.map(&:first)
  end

  def test_no_recipe_lets_it
    with_real_registry { assert_empty wrong(REAL_PACKAGES) }
  end

  # Whom it sees: a list to compare with, so that a walk which skips a
  # package shows. QEMU's configure runs meson by itself, and is told with
  # an option of its own (test_qemu_stack.rb).
  def test_the_packages_it_holds_to_it
    with_real_registry do
      assert_equal %w[host_at_spi2_core host_cairo host_dbus host_fontconfig
                      host_freetype host_fribidi host_gdk_pixbuf host_glib2
                      host_glycin_loaders host_gtk3 host_harfbuzz
                      host_libepoxy host_libglycin host_librsvg
                      host_libslirp host_libxml2 host_pango host_pixman
                      host_xkbcommon],
                   configures(REAL_PACKAGES).map(&:first).uniq.sort
    end
  end

  def test_a_planted_fault_is_seen
    reset_pkgmgr!
    right = "--wrap-mode=nodownload"
    planted = {
      "host_right"  => ["meson", "setup", "build", right, "-Dx=y"],
      "host_silent" => ["meson", "setup", "build"],
      "host_before" => ["meson", "setup", "build", "--wrap-mode=nofallback"],
      "host_twice"  => ["meson", "setup", "b", right, "-Dwrap_mode=default"],
    }
    pkgs = planted.map { |name, argv|
      pkg = FakePackage.new(name, on_host: true)
      pkg.define_singleton_method(:build_steps) { |ver = nil|
        [Within(env: {}, steps: [Run(argv: argv)])]
      }
      pkg
    }
    assert_equal %w[host_silent host_before host_twice], wrong(pkgs)
  end
end
