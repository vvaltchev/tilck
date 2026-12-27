# SPDX-License-Identifier: BSD-2-Clause
#
# Each QEMU is built by a compiler from its own time.
#
# The pairing is a declared table, so it is a second copy of a fact
# about the world -- and the failure mode of getting it wrong is not a
# build error but a build that succeeds against a compiler five years
# newer than the sources, which is a test of neither.
#
# What can be checked here is that the table is COHERENT: every series
# covered, every compiler one we can actually build, and the pin
# reaching the solver rather than sitting in a constant nobody reads.
#

require_relative 'test_helper'
require_relative '../main'
require 'open3'

class TestQemuStack < Minitest::Test

  include TestHelper

  # Snapshotted at LOAD time: reset_pkgmgr! empties the registry for
  # whichever test wants a clean one, and the order is randomised.
  PACKAGES = pkgmgr.all_packages.dup.freeze

  def pkg(name) = PACKAGES.find { |p| p.name == name }
  def qemu = pkg("host_qemu")

  # The solver reads the REGISTRY, not a snapshot, and another test
  # class's reset_pkgmgr! may have emptied it before this one runs.
  def setup
    reset_pkgmgr!
    PACKAGES.each { |p| pkgmgr.register(p) }
  end

  def test_every_supported_version_has_a_compiler
    missing = HostQemuPackage::SUPPORTED.reject { |v|
      HostQemuPackage::GCC_FOR.key?(v.series)
    }
    assert_empty missing.map(&:to_s), "QEMU versions with no compiler"
  end

  # A pin naming a compiler we cannot build is a stack that can never
  # exist, and the run would only find out after resolving.
  def test_every_pinned_compiler_can_be_built
    gcc = pkg("host_gcc")

    for series, ver in HostQemuPackage::GCC_FOR do
      assert_includes gcc.installable_versions, ver,
                      "QEMU #{series}.x asks for GCC #{ver}, " \
                      "which host_gcc cannot build"
    end
  end

  # One compiler per series and no sharing: two QEMUs in one stack
  # would defeat the point of pinning at all.
  def test_each_series_gets_its_own_compiler
    vers = HostQemuPackage::GCC_FOR.values
    assert_equal vers.length, vers.uniq.length,
                 "two QEMU series share a compiler"
  end

  # Newer QEMU, newer compiler. A table written by hand can invert a
  # pair without looking wrong.
  def test_the_table_runs_the_same_way_as_time
    pairs = HostQemuPackage::GCC_FOR.sort_by { |series, _| series }
    assert_equal pairs.map { |_, v| v }, pairs.map { |_, v| v }.sort,
                 "a newer QEMU is pinned to an older compiler"
  end

  def test_the_pin_reaches_the_dependency_list
    for v in HostQemuPackage::SUPPORTED do
      dep = qemu.dep_list_for(v).find { |d| d.name == "host_gcc" }
      refute_nil dep, "host_gcc left out of the deps for #{v}"
      assert_equal HostQemuPackage::GCC_FOR[v.series], dep.ver
    end
  end

  # Replaced, not appended: the same package named twice, once bare
  # and once pinned, leaves the winner to the solver's walk order.
  def test_host_gcc_appears_once
    deps = qemu.dep_list_for(Ver("9.2.0")).select { |d|
      d.name == "host_gcc"
    }
    assert_equal 1, deps.length
  end

  # The point of the pin: HOST_VER_GCC sets the default for packages
  # that do not care which compiler builds them. QEMU cares, so the
  # default must not reach it -- whatever HOST_VER_GCC names, asking
  # for a QEMU of another series builds that series' world.
  def test_the_pin_beats_the_default_stack
    default = pkgmgr.default_stack_cc_ver
    others = HostQemuPackage::SUPPORTED.reject { |v|
      HostQemuPackage::GCC_FOR[v.series] == default
    }
    assert_operator others.length, :>=, 2, "the table pairs one GCC per QEMU"

    for v in others do
      want = HostQemuPackage::GCC_FOR[v.series]
      stack = pkgmgr.resolved_versions_for([["host_qemu", v]])["host_gcc"]

      assert_equal want, stack, "QEMU #{v} resolved to the wrong compiler"
      refute_equal default, stack,
                   "the default reached a package that pins its own"
    end
  end

  # ...and the stack the install lands in follows that, since it is
  # the resolved host_gcc version the install scope is opened with.
  def test_the_install_goes_into_the_pinned_stack
    stack = pkgmgr.resolved_versions_for(
      [["host_qemu", Ver("7.2.0")]]
    )["host_gcc"]

    coords = with_host_stack(stack) { bound(qemu).coords }
    assert_equal "gcc-12.5.0", coords.stack
  end

  # --- which python builds it ---------------------------------------

  # QEMU's configure finds a python by searching PATH, and on a
  # developer machine that is whatever happens to be first -- a brew
  # 3.14 without distlib, or a distro 3.10 without tomllib. The
  # interpreter is a build input like the compiler, so it comes from
  # a package and reaches the build the way every other tool does:
  # deps_build_env puts a dependency's bin dir at the front of PATH.
  def test_qemu_depends_on_our_python
    deps = qemu.dep_list.map(&:name)
    assert_includes deps, "host_python",
                    "the build is left to find a python on PATH"
  end

  # host_python installed in a world this test builds, never the one
  # on the machine running it.
  #
  # Both tests below used to read the real toolchain, so they passed
  # wherever host_python happened to be installed and errored on every
  # CI runner -- "host_python is not installed", from six workflows at
  # once. A test that consults the developer's tree is not testing the
  # code; it is reporting what that developer last built.
  def with_fake_python

    with_fake_tc do
      py = pkg("host_python")
      refute_nil py, "host_python is not registered"

      yield py, fake_install(py) / "bin"
    end
  end

  # Published as its own token, not as a path: the dependent's build
  # resolves it, which is what lets the interface exist before the
  # install does.
  def test_our_python_publishes_its_bin_dir
    with_fake_python do |py, bin|
      dirs = py.build_env(py.default_ver).bin_dirs
      refute_empty dirs, "nothing published, so nothing reaches PATH"
      assert_equal "$host_python/bin", dirs.first.to_s,
                   "published #{dirs.first}, which is not its bin dir"
    end
  end

  # 3.11 is not an arbitrary choice: it straddles the QEMU range this
  # tree builds. tomllib is stdlib from 3.11, so the tomli backport is
  # never needed, and distutils still exists (it went in 3.12) for the
  # older QEMU build scripts that reach for it.
  def test_the_python_version_straddles_the_qemu_range
    v = pkg("host_python").default_ver
    assert_equal 3, v.comps[0]
    assert_equal 11, v.comps[1],
                 "3.11 is what has tomllib AND still has distutils"
  end

  # What a QEMU's configure expects of that Python and would get from
  # PyPI: installed with it, each a file of the cache with a pin, and
  # no step of the recipe can reach an index.
  def test_our_python_has_what_configure_would_fetch
    py = pkg("host_python")
    files = py.source.extra_files.map { |e| e[:file] }
    assert_equal ["distlib", "wheel"], files.map { |f| f[/\A[a-z]+/] }
    assert_empty files.reject { |f| pkgmgr.pins.key?(f) }, "with no pin"

    pip = py.build_steps.grep(Recipe::Run).map(&:argv)
    assert_equal files.map { |f| "$CACHE/#{f}" }, pip.map(&:last)
    assert pip.all? { |argv| (["--no-index", "--no-deps"] - argv).empty? }
  end

  # Everything that runs Python runs OURS, not just QEMU. meson is
  # the one that matters most: it is a Python program, twenty-odd
  # packages configure through it, and its wrapper used to exec a
  # bare "python3" -- resolved against whatever PATH the caller had.
  def test_everything_that_needs_python_declares_it
    for name in ["host_qemu", "host_meson", "host_ninja",
                 "host_xcb_proto", "host_libxcb"] do
      deps = pkg(name).dep_list.map(&:name)
      assert_includes deps, "host_python",
                      "#{name} runs python without declaring which"
    end
  end

  # The token, not an absolute path, in a recorded build step: a
  # recipe digest stores what the step says, so baking the
  # interpreter's path into it would move every fingerprint the day
  # the Python version changes.
  def test_ninja_bootstraps_through_the_token
    argv = Recipe.all_argv(bound(pkg("host_ninja")).build_steps)

    assert_includes argv, "$PYTHON",
                    "ninja bootstraps with whatever python3 PATH offers"
    refute argv.any? { |a| a.to_s.include?("/pkgs/python/") },
           "an interpreter path was baked into a recorded step"
  end

  # A build that was not told where its interpreter is must stop,
  # not quietly use the machine's. The shim is the guard that the
  # host_python work is complete rather than mostly complete.
  def test_the_python_shim_refuses_and_explains
    shim = Pathname.new(Package::SHIMS_DIR) / "python3"

    assert shim.executable?, "the shim is missing or not executable"

    out, status = Open3.capture2e(shim.to_s, "-c", "print(1)")

    refute status.success?, "the system python3 shim ran something"
    assert_match(/was invoked during a toolchain build/, out)
    assert_match(/host_python/, out, "it does not say what to use instead")
    assert_match(/\$PYTHON/, out, "it does not name the token")
  end

  # `python` too: a configure script written in the 2000s asks for
  # that one.
  def test_the_shim_covers_plain_python
    shim = Pathname.new(Package::SHIMS_DIR) / "python"
    assert shim.exist?, "only python3 is guarded"
  end

  # Behind what the dependencies publish, never in front: a package
  # that declares host_python must still find the real interpreter.
  def test_the_shim_does_not_shadow_the_real_interpreter
    with_fake_python do
      path = [bound(pkgmgr.python_pkg).python_interpreter.dirname.to_s,
              Package::SHIMS_DIR].join(":")

      first = path.split(":")
                .map { |d| File.join(d, "python3") }
                .find { |p| File.executable?(p) }

      refute_equal File.join(Package::SHIMS_DIR, "python3"), first,
                   "the shim shadows the interpreter it exists to protect"
    end
  end

  # --- configure options that upstream removed ---------------------

  # QEMU stops on an option it does not know, so an option removed
  # upstream must stop being passed. glusterfs is a feature in 11.0
  # and gone in 11.1, which is why the boundary is a version rather
  # than a series.
  def test_glusterfs_is_passed_only_while_it_exists
    for v in ["6.2.0", "9.2.0", "10.2.0", "11.0.0"] do
      assert_includes qemu.configure_flags(Ver(v)), "--disable-glusterfs",
                      "QEMU #{v} still has the option"
    end

    refute_includes qemu.configure_flags(Ver("11.1.0")),
                    "--disable-glusterfs",
                    "11.1 removed it: passing it stops configure"
  end

  # --- a build fetches nothing --------------------------------------

  # The two go together. Told only not to download, a QEMU looks for
  # libfdt in its stack, and stops, or finds another QEMU's.
  def test_a_configure_that_can_be_told_to_fetch_nothing_is
    told = HostQemuPackage::SUPPORTED.select { |v|
      flags = qemu.configure_flags(v)
      no_net = flags.include?("--disable-download")
      assert_equal no_net, flags.include?("--enable-fdt=internal"), v.to_s
      no_net
    }
    assert_equal ["8.2.0", "9.2.0", "10.2.0", "11.1.0"], told.map(&:to_s),
                 "6.2 and 7.2 stop at an option they do not know"
  end

  # What the wrap file would have meson clone is a source like any
  # other: fetched before the build, pinned, in the record.
  def test_the_dtc_a_tarball_lacks_is_a_source
    commit = "b6910bec11614980a21e46fbccc35934b671bd81"
    pack = "qemu-dtc-#{commit}.tgz"

    for v in HostQemuPackage::SUPPORTED do
      subs = qemu.subsources(v)
      if v < Ver("9.2.0")
        assert_empty subs, "QEMU #{v} carries its own"
      else
        assert_equal ["subprojects/dtc"], subs.map(&:into)
        assert_equal commit, subs[0].source.git_tag(subs[0].ver)
        assert_equal SourcePins.commit(commit), qemu.build_sources(v)[pack]
      end
    end
  end

  # The rest are options in every version this tree builds, and
  # dropping one silently would let a system library in.
  def test_the_other_options_are_passed_everywhere
    always = [
      "--enable-gtk", "--enable-vnc", "--disable-sdl", "--disable-curses",
      "--disable-libssh", "--disable-seccomp", "--disable-capstone",
      "--disable-docs", "--disable-xkbcommon",
    ]

    for v in HostQemuPackage::SUPPORTED do
      flags = qemu.configure_flags(v)
      for f in always do
        assert_includes flags, f, "#{f} missing for QEMU #{v}"
      end
    end
  end

  # Keyed by series, so a point release nobody listed still gets the
  # right compiler rather than falling back to HOST_VER_GCC.
  def test_an_unlisted_point_release_still_maps
    dep = qemu.dep_list_for(Ver("9.0.0")).find { |d|
      d.name == "host_gcc"
    }
    assert_equal HostQemuPackage::GCC_FOR[9], dep.ver
  end
end

#
# QEMU_DTC must say what each QEMU says, in subprojects/dtc.wrap. meson
# takes the directory it finds and does not look at the commit in the
# wrap file, so a table that is behind builds, with another libfdt than
# the one that QEMU was released with. Every tarball in the cache is
# opened, as for GCC's libraries (test_gcc_prereqs.rb).
#
class TestQemuDtcMatchesUpstream < Minitest::Test

  include TestHelper
  include SourceAudit

  def wrap_of(ver)
    tar = TC_CACHE / "qemu-#{ver}.tar.xz"
    return nil if !tar.file?
    return `tar -xOf #{tar} qemu-#{ver}/subprojects/dtc.wrap 2>/dev/null`
  end

  # Two seconds of xz for each, so all at once.
  def test_the_table_names_the_commit_of_each_wrap_file
    wraps = QEMU_DTC.keys.map { |v| Thread.new { [v, wrap_of(v)] } }
                         .to_h(&:value).compact
    skip "no cached QEMU tarball to check the table against" if wraps.empty?

    for v, text in wraps do
      assert_equal QEMU_DTC_SOURCE.url, text[/^url *= *(\S+)/, 1], v.to_s
      assert_equal QEMU_DTC[v].to_s, text[/^revision *= *(\S+)/, 1], v.to_s
    end
  end
end
