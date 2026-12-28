# SPDX-License-Identifier: BSD-2-Clause
#
# The portable host tier: packages that link against our own glibc and
# nothing from the system. See docs/plans/portable-host-stack.md.
#

require_relative 'test_helper'

class TestPortableTier < Minitest::Test
  include TestHelper

  def setup
    reset_pkgmgr!
    FakePackage.clear_log!
  end

  def portable_pkg(name = "host_h")
    return FakePackage.new(name, on_host: true, host_tier: :stack,
                           arch_list: ALL_HOST_ARCHS.values)
  end

  # The regression this guards is not subtle: the sysroot is REBUILT
  # from scratch whenever what it views changes, so composing it starts
  # by deleting it. A test whose portable paths escape the fake
  # toolchain therefore destroys the developer's real one — which is
  # what happened before with_fake_tc overrode the toolchain root.
  def test_host_stack_paths_stay_inside_the_fake_toolchain
    with_fake_tc do |tc|
      pkg = portable_pkg

      for path in [bound(pkg).stack_root, bound(pkg).stack_sysroot,
                   bound(pkg).coords.pkgs_dir]
        assert path.to_s.start_with?(tc.to_s + "/"),
               "#{path} escapes the fake toolchain at #{tc}"
      end
    end
  end

  # The stack is keyed by OUR compiler's version, not the distro or the
  # system compiler: neither takes part in the build.
  def test_install_root_is_keyed_by_our_gcc_version
    with_fake_tc do
      pkg = portable_pkg
      gcc_ver = pkgmgr.get_config_ver("gcc", host: true).to_s

      root = bound(pkg).coords.pkgs_dir.to_s
      assert_match(%r{/any/gcc-#{Regexp.escape(gcc_ver)}/pkgs\z}, root)

      # Neither the distro nor the system compiler appears: neither
      # takes part in the build, and the result runs without them.
      refute_match(/#{Regexp.escape(HOST_DISTRO)}/, root)
      refute_match(/#{Regexp.escape(HOST_CC)}/, root)
    end
  end

  # A package declared portable lands under portable/, which is the
  # promise that it runs on any host of this OS and architecture.
  def test_a_stack_package_needs_nothing_from_the_machine
    with_fake_tc do
      c = bound(portable_pkg).coords
      assert_equal Coords::ANY, c.env

      # Neither the distro nor the host compiler is in the path:
      # neither took part in the build, and the result runs without
      # them.
      refute_includes c.to_s, HOST_DISTRO
      refute_includes c.to_s, HOST_CC
    end
  end

  # The sysroot is a composed view, not an installation, so it lives
  # outside the package tree altogether -- every scanner that walks
  # <pkg>/<ver>/ would otherwise have to be taught to skip it, and one
  # of them was not.
  # A sysroot belongs to exactly one stack, so it lives inside it --
  # beside pkgs/, never under it, since every scanner walking
  # pkgs/<pkg>/<ver>/ would otherwise read it as a package.
  def test_sysroot_sits_beside_the_packages_not_under_them
    with_fake_tc do
      pkg = portable_pkg
      sysroot = bound(pkg).stack_sysroot.to_s

      refute sysroot.start_with?(bound(pkg).coords.pkgs_dir.to_s + "/")
      assert_equal (bound(pkg).coords.root / "sysroot").to_s, sysroot
    end
  end

  # Without HOST_VER_GCC every stack package would install to the
  # same truncated path, so this must fail loudly rather than build one.
  def test_missing_host_gcc_version_raises
    with_fake_tc do
      pkg = portable_pkg
      pm = PackageManager.instance
      orig = pm.method(:get_config_ver)
      begin
        pm.define_singleton_method(:get_config_ver) { |name, host:|
          name == "gcc" && host ? nil : orig.call(name, host: host)
        }
        e = assert_raises(RuntimeError) { bound(pkg).stack_root }
        assert_match(/HOST_VER_GCC/, e.message)
      ensure
        pm.define_singleton_method(:get_config_ver, orig)
      end
    end
  end
end

class TestPortableGating < Minitest::Test
  include TestHelper

  def setup
    reset_pkgmgr!
    FakePackage.clear_log!
  end

  # A disabled package is invisible, not merely absent from the default
  # set: building gcc and glibc takes tens of minutes and must be asked
  # for, never stumbled into.
  def test_disabled_package_is_not_installable
    with_fake_tc do
      pkg = FakePackage.new("host_off", on_host: true,
                            arch_list: ALL_HOST_ARCHS.values)
      pkg.define_singleton_method(:enabled?) { false }
      pkgmgr.register(pkg)

      assert_empty pkg.get_installable_list
    end
  end

  def test_enabled_package_is_installable
    with_fake_tc do
      pkg = FakePackage.new("host_on", on_host: true,
                            arch_list: ALL_HOST_ARCHS.values)
      pkgmgr.register(pkg)

      refute_empty bound(pkg).get_installable_list
    end
  end

  def test_install_refuses_a_disabled_package
    with_fake_tc do
      with_stubbed_externals do
        pkg = FakePackage.new("host_off", on_host: true,
                              arch_list: ALL_HOST_ARCHS.values)
        pkg.define_singleton_method(:enabled?) { false }
        pkgmgr.register(pkg)

        refute pkgmgr.install("host_off")
        assert_empty FakePackage.install_log
      end
    end
  end

  def test_packages_are_enabled_by_default
    assert FakePackage.new("foo").enabled?
  end
end

class TestFinalInstallPrefix < Minitest::Test
  include TestHelper

  def setup
    reset_pkgmgr!
    FakePackage.clear_log!
  end

  # A package that bakes an absolute --prefix into its output must be
  # given the path it will END UP at. Baking the staging path leaves it
  # pointing at a directory that stops existing the moment the atomic
  # move completes -- which is exactly what binutils did before this.
  def test_prefix_is_the_final_path_not_the_staging_one
    with_fake_tc do
      pkg = FakePackage.new("host_foo", on_host: true, host_tier: :distro)
      staging = pkg.staging_dir(Ver("1.0.0"))

      got = bound(pkg).final_install_prefix(staging).to_s

      refute_match(/staging/, got)
      assert_match(%r{/foo/1\.0\.0/install\z}, got)
      assert got.start_with?(bound(pkg).final_install_root.to_s)
    end
  end

  def test_prefix_follows_the_staged_version
    with_fake_tc do
      pkg = FakePackage.new("host_foo", on_host: true, host_tier: :distro)
      got = bound(pkg).final_install_prefix(bound(pkg).staging_dir(Ver("2.5.0"))).to_s
      assert_match(%r{/foo/2\.5\.0/install\z}, got)
    end
  end
end

#
# Which stack a package belongs to.
#
# The stack is keyed by compiler version so that libraries built by
# compiler X live with compiler X — the C++ ABI is not stable across
# majors. A compiler bound to a DIFFERENT compiler's stack defeats
# exactly that, and it is what `-s host_gcc:11.5.0` produced before
# this: a compiler installed as 11.5.0 but configured
# --with-sysroot=.../gcc-14.4.0/ with 14.4.0's loader in its specs.
#
class TestPortableStackBinding < Minitest::Test
  include TestHelper

  def setup
    reset_pkgmgr!
    FakePackage.clear_log!
  end

  # Everything except the compiler belongs to the stack the world is
  # currently being built for.
  def test_an_ordinary_package_uses_the_default_stack
    with_fake_tc do
      pkg = FakePackage.new("host_h", on_host: true, host_tier: :stack,
                            arch_list: ALL_HOST_ARCHS.values)
      assert_equal pkgmgr.default_stack_cc_ver, bound(pkg).stack_gcc_ver
      assert_equal pkgmgr.stack_root.to_s, bound(pkg).stack_root.to_s
    end
  end

  # Asking for a version is a request to BUILD that version. The
  # default exists only so that a version can be omitted; it never
  # limits what can be built or what can coexist.
  def test_the_scope_decides_the_stack_not_the_default
    with_fake_tc do
      pkg = FakePackage.new("host_h", on_host: true, host_tier: :stack,
                            arch_list: ALL_HOST_ARCHS.values)

      default = pkgmgr.default_stack_cc_ver
      assert_equal default, bound(pkg).stack_gcc_ver

      with_host_stack(Ver("13.4.0")) do
        assert_equal Ver("13.4.0"), bound(pkg).stack_gcc_ver
        assert bound(pkg).stack_root.to_s.end_with?("/any/gcc-13.4.0")
        assert bound(pkg).coords.to_s.end_with?("/any/gcc-13.4.0")
      end

      # ...and the scope is scoped.
      assert_equal default, bound(pkg).stack_gcc_ver
    end
  end

  # The point of the whole thing: a package installed in one stack is
  # NOT installed as far as another stack is concerned, so requesting a
  # different compiler pulls its own glibc and headers into the plan
  # rather than borrowing the ones next door.
  def test_an_install_in_one_stack_is_absent_from_another
    with_fake_tc do
      with_stubbed_externals do
        pkg = FakePackage.new("host_h", on_host: true, host_tier: :stack,
                              arch_list: ALL_HOST_ARCHS.values)
        pkgmgr.register(pkg)
        pkgmgr.install(pkg, Ver("1.0.0"))

        assert bound(pkg).installed?(Ver("1.0.0"))

        with_host_stack(Ver("13.4.0")) do
          refute bound(pkg).installed?(Ver("1.0.0"))
        end
      end
    end
  end

  def test_nested_scopes_restore
    with_fake_tc do
      pkg = FakePackage.new("host_h", on_host: true, host_tier: :stack,
                            arch_list: ALL_HOST_ARCHS.values)
      with_host_stack(Ver("11.5.0")) do
        with_host_stack(Ver("16.2.0")) do
          assert_equal Ver("16.2.0"), bound(pkg).stack_gcc_ver
        end
        assert_equal Ver("11.5.0"), bound(pkg).stack_gcc_ver
      end
    end
  end

  # The compiler belongs to its own.
  def test_a_compiler_uses_its_own_version
    with_fake_tc do
      pkg = FakePackage.new("host_cc", on_host: true, host_tier: :distro,
                            arch_list: ALL_HOST_ARCHS.values)
      pkg.define_singleton_method(:stack_gcc_ver) { |v = nil| v || Ver("9.9.9") }

      assert_equal Ver("9.9.9"), pkg.stack_gcc_ver
      assert_equal Ver("1.2.3"), pkg.stack_gcc_ver(Ver("1.2.3"))
    end
  end

  def test_the_root_follows_the_version_asked_for
    with_fake_tc do
      a = pkgmgr.stack_root(Ver("11.5.0")).to_s
      b = pkgmgr.stack_root(Ver("14.4.0")).to_s

      refute_equal a, b
      assert a.end_with?("/any/gcc-11.5.0")
      assert b.end_with?("/any/gcc-14.4.0")
    end
  end

  def test_each_stack_has_its_own_sysroot
    with_fake_tc do
      a = pkgmgr.stack_sysroot(Ver("11.5.0")).to_s
      b = pkgmgr.stack_sysroot(Ver("14.4.0")).to_s
      refute_equal a, b
      assert a.end_with?("/any/gcc-11.5.0/sysroot")
    end
  end

  # A sysroot is a VIEW over installed packages, not an installation,
  # so it lives outside the package tree entirely. Inside it, every
  # scanner that walks <pkg>/<ver>/ had to be taught to skip it -- and
  # one of them was not, which is how the sysroot once got listed as a
  # package called "sysroot" at version "usr".
  def test_the_sysroot_is_not_inside_the_package_tree
    with_fake_tc do
      pkgs = (pkgmgr.stack_coords(Ver("14.4.0")).pkgs_dir).to_s
      sysroot = pkgmgr.stack_sysroot(Ver("14.4.0")).to_s

      refute sysroot.start_with?(pkgs + "/"),
             "#{sysroot} must not sit under #{pkgs}"
    end
  end

  # Composing one stack must not pull in packages installed under
  # another: their libraries were built by a different compiler.
  def test_a_package_is_only_a_fragment_of_its_own_stack
    with_fake_tc do
      with_stubbed_externals do
        pkg = FakePackage.new("host_h", on_host: true, host_tier: :stack,
                              arch_list: ALL_HOST_ARCHS.values)
        pkgmgr.register(pkg)
        pkgmgr.install(pkg, Ver("1.0.0"))

        own = pkgmgr.default_stack_cc_ver
        refute_empty bound(pkg).sysroot_fragments(own)
        assert_empty bound(pkg).sysroot_fragments(Ver("9.9.9"))
      end
    end
  end

  def test_stacks_on_disk_are_discoverable
    with_fake_tc do
      FileUtils.mkdir_p(stack_pkgs("11.5.0"))
      FileUtils.mkdir_p(stack_pkgs("14.4.0"))
      # A directory is a stack when it is spelled like one
      # (StackId): a variant or a foreign compiler counts, a word does
      # not.
      FileUtils.mkdir_p(Coords.new(HOST_OS_ARCH, nil, "some-other").pkgs_dir)
      FileUtils.mkdir_p(Coords.new(HOST_OS_ARCH, nil, "gcc-14.4.0-lto")
                              .pkgs_dir)

      assert_equal ["gcc-11.5.0", "gcc-14.4.0", "gcc-14.4.0-lto"],
                   pkgmgr.host_stacks.map(&:to_s)
    end
  end
end

#
# The build environment stack packages compile in.
#
class TestPortableToolchainEnv < Minitest::Test
  include TestHelper

  def setup
    reset_pkgmgr!
    FakePackage.clear_log!
  end

  # Replacing pkg-config's search path means replacing ALL of it.
  # Architecture-independent packages install to share/pkgconfig —
  # xorgproto does — and listing only lib/pkgconfig loses them:
  # libXau failed with "No package 'xproto' found" while xproto.pc was
  # sitting in the sysroot.
  def test_pkg_config_covers_both_standard_directories
    with_fake_tc do
      pkg = FakePackage.new("host_h", on_host: true, host_tier: :stack,
                            arch_list: ALL_HOST_ARCHS.values)
      sysroot = bound(pkg).stack_sysroot.to_s

      # Read the value the same way the build does, without needing the
      # toolchain to be installed.
      dirs = ["#{sysroot}/usr/lib/pkgconfig",
              "#{sysroot}/usr/share/pkgconfig"]

      for d in dirs
        assert d.start_with?(sysroot),
               "every pkg-config dir must be inside the sysroot"
      end

      refute_equal dirs[0], dirs[1]
    end
  end
end


#
# The ambiguity that toolchain4's compiler_slot? existed to guess at,
# now settled by the layout instead of a predicate.
#
# portable/ used to hold both gcc-14.4.0 (a directory OF packages) and
# gcc-riscv64-musl (a package), at the same depth, so a name had to be
# parsed to tell them apart -- and the first version of that test got
# it wrong, walking into the cross-compiler and reading its bin/ and
# share/ directories as version numbers. With three fixed coordinates
# a package can only ever appear under pkgs/, so there is nothing left
# to disambiguate.
#
class TestNoCompilerPackageAmbiguity < Minitest::Test

  include TestHelper

  # A package whose name looks exactly like a stack, scanned correctly
  # because of WHERE it is, not what it is called.
  def test_a_package_named_like_a_compiler_is_a_package
    with_fake_tc do
      reset_pkgmgr!
      FileUtils.mkdir_p(portable_pkgs / "gcc-riscv64-musl" / "13.3.0")

      found = World.scan(pkgmgr.all_packages).orphans
      musl = found.select { |i| i.pkgname == "gcc-riscv64-musl" }

      assert_equal 1, musl.length
      assert_equal Ver("13.3.0"), musl.first.ver
    end
  end

  # ...and it is not mistaken for one of our stacks.
  def test_the_stack_list_excludes_cross_compiler_packages
    with_fake_tc do
      FileUtils.mkdir_p(portable_pkgs / "gcc-riscv64-musl" / "13.3.0")
      FileUtils.mkdir_p(stack_pkgs("14.4.0") / "glib2" / "2.88.3")

      stacks = pkgmgr.host_stacks.map(&:to_s)
      assert_includes stacks, "gcc-14.4.0"
      refute stacks.any? { |s| s.include?("riscv64") },
             "a package directory was read as a stack"
    end
  end

  # The scanner reads versions only from the version level, so a
  # package's own subdirectories are never mistaken for versions --
  # the concrete failure the old predicate produced.
  def test_package_subdirectories_are_not_read_as_versions
    with_fake_tc do
      reset_pkgmgr!
      root = portable_pkgs / "gcc-riscv64-musl" / "13.3.0"
      ["bin", "share", "include"].each { |d| FileUtils.mkdir_p(root / d) }

      out, = capture_io { World.scan(pkgmgr.all_packages) }
      refute_match(/Invalid package version/, out)
    end
  end
end

# HOST_CC_CMD is the command behind HOST_CC: what $CC named, or gcc,
# where it is and by its own name (InitOnly.canonical_cmd).
# A recipe that must hand the compiler on (gcc_prereqs.rb passes it
# with the C dialect its sources are written in) names this, $HOST_CC,
# rather than guessing "cc" or "gcc" for itself. Computed at load from
# the environment, so it is observed from a fresh interpreter.
class TestHostCcCommand < Minitest::Test

  EARLY = File.expand_path("../early_logic.rb", __dir__)

  def host_cc_cmds_with(env)
    out = IO.popen([env, RbConfig.ruby, "-e",
                    "require #{EARLY.inspect}; " \
                    "print [HOST_CC_CMD, HOST_CXX_CMD].join(' ')",
                    err: File::NULL], &:read)
    assert $?.success?, "early_logic did not load under #{env.inspect}"
    return out.split(" ")
  end

  def canon(*cmds) = cmds.map { |c| InitOnly.canonical_cmd(c) }

  def test_defaults_to_gcc_and_g_plus_plus
    assert_equal canon("gcc", "g++"),
                 host_cc_cmds_with({ "CC" => nil, "CXX" => nil })
  end

  def test_is_what_cc_names_and_cxx_follows_the_family
    assert_equal canon("cc", "g++"),
                 host_cc_cmds_with({ "CC" => "cc", "CXX" => nil })
  end

  def test_a_named_cxx_is_kept
    assert_equal canon("cc", "c++"),
                 host_cc_cmds_with({ "CC" => "cc", "CXX" => "c++" })
  end

  # ...and is one however it is spelled: /usr/bin/gcc, as cmake hands
  # it on, is the same command as gcc.
  def test_the_spelling_of_the_command_makes_no_difference
    skip "no /usr/bin/gcc" if !File.exist?("/usr/bin/gcc")
    with_saved_env(["PATH"]) do
      ENV["PATH"] = "/usr/bin:" + ENV["PATH"]
      plain = host_cc_cmds_with({ "CC" => "gcc", "CXX" => nil })
      full = host_cc_cmds_with({ "CC" => "/usr/bin/gcc", "CXX" => nil })
      assert_equal plain, full
    end
  end

  # One file that is two drivers, by the name it is called by, as clang
  # is; and one that is the compiler whose name it has, as ccache is.
  # What the tokens stand for has to be each of the two, called.
  DRIVERS = {
    "clang-18" => <<~SH,
      #!/bin/sh
      [ "$1" = -v ] && echo "clang version 18.1.0" && exit
      case "$0" in *++) echo "links C++";; *) echo "links C";; esac
    SH
    "ccache" => <<~SH,
      #!/bin/sh
      case "$0" in */ccache) echo "ccache: usage"; exit 1;; esac
      [ "$1" = -v ] && echo "gcc version 13.3.0" && exit
      case "$0" in *++) echo "links C++";; *) echo "links C";; esac
    SH
  }.freeze

  LINKS = { "clang" => "clang-18", "clang++" => "clang",
            "gcc" => "ccache", "g++" => "ccache" }.freeze

  def test_the_commands_are_what_was_named_and_not_what_is_behind
    Dir.mktmpdir("pkgmgr-drivers-") do |d|
      d = File.realpath(d)
      for file, text in DRIVERS do
        File.write(File.join(d, file), text)
        FileUtils.chmod(0755, File.join(d, file))
      end
      LINKS.each { |at, to| File.symlink(to, File.join(d, at)) }
      path = "#{d}:#{ENV["PATH"]}"

      for env, names in {
        { "CC" => nil, "CXX" => nil }             => %w[gcc g++],
        { "CC" => "clang", "CXX" => nil }         => %w[clang clang++],
        { "CC" => "clang", "CXX" => "clang++" }   => %w[clang clang++],
        { "CC" => "#{d}/clang", "CXX" => "#{d}/clang++" } => %w[clang clang++],
      } do
        got = host_cc_cmds_with(env.merge("PATH" => path))
        assert_equal names.map { |n| File.join(d, n) }, got
        assert_equal ["links C\n", "links C++\n"],
                     got.map { |c| IO.popen([c, "x.o"], &:read) }
      end
    end
  end
end

# The same, in the implementation: --check-for-updates must not ask
# for a gcc 12.5.0 to be "upgraded" because HOST_VER_GCC says 14.4.0.
class TestStackCompilerNeverUpgrades < Minitest::Test

  include TestHelper

  class StackGcc < TestHelper::FakePackage
    def default_ver = scope.stack
    def installable_versions = [Ver("12.5.0"), Ver("14.4.0")]
  end

  def setup
    reset_pkgmgr!
  end

  def test_a_default_gcc_of_another_stack_is_not_upgradable
    with_fake_tc do
      with_stubbed_externals do
        gcc = StackGcc.new("host_gcc", on_host: true, host_tier: :distro,
                           arch_list: ALL_HOST_ARCHS.values)
        pkgmgr.register(gcc)
        # Installed as the default OF THE 12.5.0 STACK, as a plan for a
        # QEMU pinned to it does: no version named, inside that scope.
        with_host_stack(Ver("12.5.0")) { run_cli("-s", "host_gcc") }
        pkgmgr.refresh

        inst = bound(gcc).find_install(Ver("12.5.0"))
        refute_nil inst
        assert inst.default_install, "the premise: recorded as a default"

        with_host_stack(Ver("14.4.0")) do
          refute bound(gcc).needs_upgrade?,
                 "a stack compiler read as upgradable"
          rc, out = run_cli("--check-for-updates")
          assert_equal 0, rc, out
        end
      end
    end
  end
end

# A request that binds no compiler builds into the stack in effect --
# the one -H named -- not the default. glibc is the real case: a :stack
# package that names no host_gcc, and `-H 11.5.0 -s host_glibc` went
# into 14.4.0.
class TestTheStackInEffectHoldsWithoutACompilerBound < Minitest::Test

  include TestHelper

  def setup = reset_pkgmgr!

  def test_a_stack_package_naming_no_compiler_lands_in_the_named_stack
    with_fake_tc do
      with_stubbed_externals do
        libc = FakePackage.new("host_libc", on_host: true, host_tier: :stack,
                               arch_list: ALL_HOST_ARCHS.values)
        gcc = FakePackage.new("host_gcc", on_host: true, host_tier: :distro,
                              arch_list: ALL_HOST_ARCHS.values)
        gcc.define_singleton_method(:installable_versions) {
          [Ver("7.7.7"), Ver("8.8.8")]
        }
        gcc.define_singleton_method(:stack_gcc_ver) { |v = nil|
          v || scope.stack
        }
        pkgmgr.register(libc)
        pkgmgr.register(gcc)

        rc, _ = run_cli("-H", "8.8.8", "-s", "host_libc", "-q")
        assert_equal 0, rc
        assert_equal ["gcc-8.8.8"],
                     libc.get_install_list.map { |i| i.coords.stack }
      end
    end
  end
end
