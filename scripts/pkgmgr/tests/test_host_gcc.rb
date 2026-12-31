# SPDX-License-Identifier: BSD-2-Clause
#
# host_gcc's version-dependent decisions.
#
# Each of these was wrong once, in the same way: it asked about
# default_ver instead of the version being installed. With
# HOST_VER_GCC=14.4.0 that meant --disable-libsanitizer was never
# applied to anything, and the three compilers it was added for failed
# on crypt.h exactly as before — the flag had never once been used.
#
# They were only reachable by building a compiler, which is why the
# mistake survived. They are functions of an explicit version now, so
# these tests can ask them directly.
#

require_relative 'test_helper'
require_relative '../host_gcc'

class TestHostGccVersionDecisions < Minitest::Test
  include TestHelper
  include OnTheFakeHost

  def setup
    reset_pkgmgr!
    @pkg = HostGccPackage.new
    pkgmgr.register(@pkg)
  end

  # The bug, stated as a test: the answer must follow the version
  # passed in, and must NOT follow the default.
  def test_libsanitizer_is_disabled_for_versions_that_need_it
    for v in ["11.5.0", "12.5.0", "13.4.0"]
      assert_includes @pkg.version_conf_args(Ver(v)),
                      "--disable-libsanitizer",
                      "gcc #{v} needs it: glibc >= 2.39 has no crypt.h"
    end
  end

  def test_libsanitizer_is_kept_for_versions_that_build_with_it
    for v in ["14.0.0", "14.4.0", "15.3.0", "16.2.0"]
      refute_includes @pkg.version_conf_args(Ver(v)),
                      "--disable-libsanitizer", "gcc #{v}"
    end
  end

  # The regression itself: whichever version the configuration makes
  # the default, asking about the other must answer about the other
  # -- 11.5.0 needs the flag and 16.2.0 must not get it, and one of
  # the two is not the default.
  def test_the_answer_does_not_follow_the_default
    default = bound(@pkg).default_ver
    assert_includes [Ver("11.5.0"), Ver("16.2.0")], default,
                    "this test assumes the default is one of the two"

    assert_includes @pkg.version_conf_args(Ver("11.5.0")),
                    "--disable-libsanitizer"
    refute_includes @pkg.version_conf_args(Ver("16.2.0")),
                    "--disable-libsanitizer"
  end

  # The step that copies headers is off in each of the six, by the option
  # where configure has one and by a patch where it does not: a version
  # with neither would keep copies, and one with both says it twice.
  def test_every_version_copies_no_header_of_its_stack
    said = ->(v) {
      @pkg.version_conf_args(v).include?("--disable-fixincludes")
    }
    patched = ->(v) { bound(@pkg).patch_files(v).any? }
    by_option, by_patch =
      HostGccPackage::SUPPORTED.partition { |v| said.call(v) }

    assert_equal %w[11.5.0 12.5.0], by_patch.map(&:to_s)
    assert by_patch.all?(&patched)
    refute by_option.any?(&patched)
  end

  def test_supported_versions_are_recognised
    for v in ["11.5.0", "12.5.0", "13.4.0", "14.4.0", "15.3.0", "16.2.0"]
      assert @pkg.supported_version?(Ver(v)), v
    end
  end

  # What a gcc has for the programs that it compiles, and that alone, is
  # the stack's: it is what its sysroot has in usr/lib.
  def test_the_runtime_is_the_stacks_and_the_programs_are_the_hosts
    with_fake_tc do
      Dir.mktmpdir do |d|
        dir = Pathname(d)
        FileUtils.mkdir_p(dir / "install/lib64")
        b = bound(@pkg)
        b.define_singleton_method(:stack_compiler_dir) { |_| dir }
        assert_equal ["install/lib64"], b.stack_parts
        assert_equal [[dir / "install/bin", "usr/bin"],
                      [dir / b.stack_parts.first, "usr/lib"]],
                     b.sysroot_fragments(Ver("11.5.0"))
        refute b.portability_hostile_check?
      end
    end
  end

  # The same shape of bug: this check validated default_ver, so a
  # supported default would have waved through an unsupported request.
  def test_unsupported_versions_are_rejected
    for v in ["9.9.9", "13.0.0", "99.0.0"]
      refute @pkg.supported_version?(Ver(v)), v
    end
  end

  # stack_loader exists because the expression it replaces was copied
  # to three sites, and one copy referenced a local belonging to
  # another method — raising NameError rather than returning false,
  # which aborted five unrelated builds.
  def test_the_loader_belongs_to_the_stack_it_is_asked_about
    with_fake_tc do
      a = bound(@pkg).stack_loader(Ver("11.5.0"))
      b = bound(@pkg).stack_loader(Ver("14.4.0"))

      refute_equal a, b
      assert a.include?("/any/gcc-11.5.0/sysroot/")
      assert b.include?("/any/gcc-14.4.0/sysroot/")
      assert a.end_with?("/usr/lib/ld-linux-x86-64.so.2")
    end
  end

  def test_the_loader_does_not_follow_the_default_either
    with_fake_tc do
      with_host_stack(Ver("16.2.0")) do
        assert bound(@pkg).stack_loader(Ver("11.5.0"))
                   .include?("gcc-11.5.0"),
               "stack_loader must answer about its argument"
      end
    end
  end

  # A compiler belongs to its own stack, whatever the default says.
  def test_stack_is_the_version_being_installed
    with_fake_tc do
      assert_equal Ver("11.5.0"), @pkg.stack_gcc_ver(Ver("11.5.0"))
      assert_equal Ver("16.2.0"), @pkg.stack_gcc_ver(Ver("16.2.0"))
    end
  end

  # installing_ver is how the install path learns which version it is
  # building, since install_impl_internal is handed only a directory.
  def test_the_installing_version_comes_from_the_staging_path
    with_fake_tc do
      other = HostGccPackage::SUPPORTED.find { |v| v != bound(@pkg).default_ver }
      assert_equal other, @pkg.installing_ver(@pkg.staging_dir(other))
      refute_equal bound(@pkg).default_ver,
                   @pkg.installing_ver(@pkg.staging_dir(other))
    end
  end

  # Every supported version must produce a coherent set of answers:
  # its own stack, its own loader, and flags chosen for it.
  def test_every_supported_version_is_self_consistent
    with_fake_tc do
      for v in HostGccPackage::SUPPORTED
        assert_equal v, @pkg.stack_gcc_ver(v)
        assert bound(@pkg).stack_loader(v).include?("gcc-#{v}")
        assert @pkg.supported_version?(v)
        assert_equal (v < Ver("14.0.0")),
                     @pkg.version_conf_args(v).include?("--disable-libsanitizer")
      end
    end
  end
end


#
# The recipe itself, now that it is data: which version gets which
# flags, what the prerequisites are named by, and the specs rewrite
# exercised on a real -dumpspecs shape without a compiler to hand.
#
class TestHostGccRecipe < Minitest::Test

  include TestHelper
  include OnTheFakeHost
  include Recipe::DSL

  def setup
    reset_pkgmgr!
    @pkg = HostGccPackage.new
    pkgmgr.register(@pkg)
  end

  def configure_argv(ver)
    Recipe.walk(bound(@pkg).build_steps(ver)) { |s|
      return s.argv if s.is_a?(Recipe::Run) && s.log == "configure.log"
    }
  end

  def test_the_recipe_follows_the_version_not_the_default
    with_fake_tc do
      assert_includes configure_argv(Ver("11.5.0")), "--disable-libsanitizer"
      refute_includes configure_argv(Ver("14.4.0")), "--disable-libsanitizer"
    end
  end

  def test_the_prerequisites_and_binutils_are_named_by_token
    with_fake_tc do
      argv = configure_argv(Ver("14.4.0"))
      assert_includes argv, "--with-gmp=$host_gmp/install"
      assert_includes argv, "--with-isl=$host_isl/install"
      assert_includes argv, "--with-as=$host_binutils/install/bin/as"
      assert_includes argv, "--with-sysroot=$STACK_SYSROOT"
      refute argv.any? { |a| a.include?(TC.to_s) }, "a path leaked in"
    end
  end

  # Not said, each would take the host's zstd or go without.
  def test_every_version_is_told_which_zstd_is_its_own
    with_fake_tc do
      for v in HostGccPackage::SUPPORTED do
        assert_includes configure_argv(v), "--with-zstd=$host_zstd/install"
        assert_includes @pkg.dep_list_for(v).map(&:name), "host_zstd"
      end
    end
  end

  # Not said, configure links the host's shared one where there is no
  # static one, and says nothing. libcc1 is a shared library: nothing
  # makes it do without.
  def test_every_version_is_told_to_have_the_cxx_runtime_inside
    static = "--with-stage1-ldflags=-static-libstdc++ -static-libgcc"
    with_fake_tc do
      for v in HostGccPackage::SUPPORTED do
        assert_includes configure_argv(v), static
        assert_includes configure_argv(v), "--disable-libcc1"
      end
    end
  end

  # A compiler is configured against the stack it DEFINES, which is
  # not the sysroot at its own :distro coordinates. The same token,
  # asked through a staging directory for 11.5.0 and for 14.4.0,
  # names two different sysroots -- and $SYSROOT names neither.
  def test_the_stack_sysroot_is_the_stack_the_compiler_defines
    with_fake_tc do
      a = Package::BuildCtx.new(bound(@pkg), @pkg.staging_dir(Ver("11.5.0")))
      b = Package::BuildCtx.new(bound(@pkg), @pkg.staging_dir(Ver("14.4.0")))
      assert_includes a.expand("$STACK_SYSROOT"), "gcc-11.5.0"
      assert_includes b.expand("$STACK_SYSROOT"), "gcc-14.4.0"
      refute_includes a.expand("$SYSROOT"), "gcc-11.5.0"
    end
  end

  # ...while for an ordinary stack package the two are one directory.
  def test_a_stack_packages_two_sysroots_are_the_same_one
    with_fake_tc do
      p = FakePackage.new("host_lib", on_host: true, host_tier: :stack)
      pkgmgr.register(p)
      ctx = Package::BuildCtx.new(bound(p), p.staging_dir(Ver("1.0.0")))
      assert_equal bound(p).stack_sysroot.to_s, ctx.expand("$SYSROOT")
      assert_equal ctx.expand("$SYSROOT"), ctx.expand("$STACK_SYSROOT")
    end
  end

  # The specs rewrite, on the shape gcc -dumpspecs actually prints:
  # the interpreter replaced, the rpath appended to the *link: line,
  # everything else untouched.
  SPECS = <<~SPECS
    *asm:
    %{m32:--32}

    *link:
    %{!static:--eh-frame-hdr} -m elf_x86_64 %{!shared: %{!static: -dynamic-linker /lib64/ld-linux-x86-64.so.2}}

    *lib:
    %{pthread:-lpthread} -lc
  SPECS

  def rewrite_steps
    all = []
    Recipe.walk(bound(@pkg).build_steps(Ver("14.4.0"))) { |s| all << s }
    return all.select { |s|
      (s.is_a?(Recipe::Extract) && s.bind == "link_line") ||
      (s.is_a?(Recipe::Transform) && s.bind == "specs")
    }
  end

  def test_the_specs_rewrite_replaces_the_loader_and_adds_the_rpath
    Dir.mktmpdir do |root|
      c = Recipe::Ctx.new(root: root,
                          tokens: { "STACK_SYSROOT" => "/tc/sys" })
      Recipe.run([Set(bind: "specs", value: SPECS), *rewrite_steps], c)
      out = c.bound("specs")

      refute_includes out, "/lib64/ld-linux-x86-64.so.2"
      assert_includes out,
                      "-dynamic-linker /tc/sys/usr/lib/ld-linux-x86-64.so.2"
      rpath = "%{!static:-rpath /tc/sys/usr/lib --disable-new-dtags}"
      assert_match(/^\*link:\n.*-m elf_x86_64.* #{Regexp.escape(rpath)}$/,
                   out)
      assert_includes out, "*asm:\n%{m32:--32}", "the other sections untouched"
      assert_includes out, "*lib:\n%{pthread:-lpthread} -lc"
    end
  end

  # ...and each rewrite must match, or the install stops.
  def test_a_spec_without_the_system_loader_stops_the_install
    Dir.mktmpdir do |root|
      c = Recipe::Ctx.new(root: root,
                          tokens: { "STACK_SYSROOT" => "/tc/sys" })
      moved = SPECS.sub("/lib64/ld-linux-x86-64.so.2", "/elsewhere/ld.so")
      err = assert_raises(Recipe::Error) {
        Recipe.run([Set(bind: "specs", value: moved), *rewrite_steps], c)
      }
      assert_match(/ld-linux-x86-64.so.2.*matches nothing/m, err.message)
    end
  end
end

#
# What the install is asked about the headers it keeps. The files are what
# the six versions have in include-fixed/, with the copies and without.
#
class TestHostGccKeepsNoCopiedHeaders < Minitest::Test

  include TestHelper

  def setup
    reset_pkgmgr!
    @pkg = HostGccPackage.new
    pkgmgr.register(@pkg)
  end

  # The verdict on an install of `ver` with these files, and what it said.
  def judged(ver, *files)
    Dir.mktmpdir do |d|
      dir = Pathname(d) / ver
      at = dir / "install/lib/gcc/x86_64-pc-linux-gnu" / ver / "include-fixed"
      FileUtils.mkdir_p(at)
      for f in files do
        FileUtils.mkdir_p((at / f).dirname)
        FileUtils.touch(at / f)
      end
      ok = nil
      out, = capture_io {
        ok = HostGccPackage::NoCopiedHeaders.new.check(bound(@pkg), dir)
      }
      return [ok, out]
    end
  end

  def test_what_gcc_keeps_of_its_own_is_no_copy
    for v in %w[11.5.0 12.5.0] do
      assert_equal [true, ""], judged(v, "README", "limits.h", "syslimits.h")
    end
    for v in %w[13.4.0 14.4.0 15.3.0 16.2.0] do
      assert_equal [true, ""], judged(v)
    end
  end

  def test_a_copy_is_refused_and_named
    own = %w[README limits.h syslimits.h]
    ok, out = judged("11.5.0", *own, "pthread.h", "bits/statx.h")
    refute ok
    assert_match(/gcc 11.5.0 keeps copies.*: bits\/statx.h, pthread.h$/, out)

    ok, out = judged("16.2.0", "X11/Xw32defs.h")
    refute ok
    assert_match(/gcc 16.2.0 keeps copies.*: X11\/Xw32defs.h$/, out)
  end

  # From 13 on GCC's limits.h is in include/, so one in here is glibc's.
  def test_a_limits_h_is_gccs_own_only_where_gcc_puts_it_there
    ok, out = judged("13.4.0", "limits.h")
    refute ok
    assert_match(/: limits.h$/, out)
  end

  def test_an_install_is_asked
    kinds = @pkg.postconditions(Ver("11.5.0")).map(&:class)
    assert_includes kinds, HostGccPackage::NoCopiedHeaders
  end
end
