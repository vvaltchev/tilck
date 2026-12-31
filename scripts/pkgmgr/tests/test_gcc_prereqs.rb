# SPDX-License-Identifier: BSD-2-Clause
#
# HostGccPackage::PREREQS must say what GCC says.
#
# The table exists because dependency resolution happens before any
# source is fetched: nothing can read the versions out of a tarball at
# the moment they are needed. That makes it a second copy of a fact
# upstream already states, in contrib/download_prerequisites, and a
# second copy is a thing that goes quietly wrong -- a point release
# bumps mpfr, the table does not, and a compiler gets built against a
# library its own sources were never tested with. It would build.
#
# So check it. Every GCC tarball we have cached is opened and its own
# script read; a version we have not cached is reported as unchecked
# rather than passed over in silence.
#

require_relative 'test_helper'
require_relative '../main'

class TestGccPrereqsMatchUpstream < Minitest::Test

  include TestHelper
  include SourceAudit

  PKG = HostGccPackage

  # Snapshotted at LOAD time. reset_pkgmgr! empties the registry for
  # whichever test wants a clean one, and with a randomised order,
  # reading it from inside a test is reading whatever ran before.
  # Package objects keep answering after a reset; the registry does
  # not. (Same reason as test_patch_dirs.rb.)
  PACKAGES = pkgmgr.all_packages.dup.freeze

  def pkg(name) = PACKAGES.find { |p| p.name == name }

  def tarball_for(ver)
    f = TC_CACHE / "gcc-#{ver}.tar.xz"
    return f.file? ? f : nil
  end

  # The four names and the base URL, out of the script inside the
  # tarball -- the same file the build used to run.
  def upstream_prereqs(tar)
    out = `tar -xOf #{tar} --wildcards '*/contrib/download_prerequisites' 2>/dev/null`
    return nil if out.empty?

    names = out.scan(/^\s*(gmp|mpfr|mpc|isl)=['"]([^'"]+)['"]/)
    return nil if names.length < 4

    return names.to_h { |k, file|
      [k.to_sym, file[/#{k}-([0-9.]+)\.tar/, 1]]
    }
  end

  def test_every_supported_version_has_a_prereq_entry
    missing = PKG::SUPPORTED.reject { |v| PKG::PREREQS.key?(v) }
    assert_empty missing.map(&:to_s),
                 "supported GCC versions with no prerequisites declared"
  end

  def test_the_table_matches_what_each_gcc_asks_for
    cached = PKG::SUPPORTED.select { |v| tarball_for(v) }

    # Nothing to compare against. A CI container starts with an empty
    # cache and never downloads a host GCC at all -- the unit tests
    # are the first step, and the toolchain it goes on to build uses
    # the prebuilt cross compilers. Saying "skipped" is true there;
    # failing would assert the table is wrong, which is a different
    # claim and not one this test has evidence for. Which versions
    # went unchecked is named by the test below.
    skip "no cached GCC tarball to check the table against" if cached.empty?

    for ver in cached do
      tar = tarball_for(ver)
      up = upstream_prereqs(tar)
      refute_nil up, "cannot read download_prerequisites from #{tar}"

      ours = PKG::PREREQS[ver]
      for k in [:gmp, :mpfr, :mpc, :isl] do
        assert_equal up[k], ours[k],
                     "gcc #{ver}: #{k} is #{ours[k]} in PREREQS but " \
                     "#{up[k]} in contrib/download_prerequisites"
      end
    end
  end

  # Says what it could not check, rather than passing quietly.
  def test_report_versions_that_could_not_be_checked
    unchecked = PKG::SUPPORTED.reject { |v| tarball_for(v) }
    return if unchecked.empty?

    skip "not cached, so unchecked against upstream: " +
         unchecked.map(&:to_s).join(", ")
  end

  # The packages the table names have to exist, or the pins point at
  # nothing.
  def test_every_pinned_package_is_registered
    for n in PKG::PREREQ_NAMES do
      refute_nil pkg(n), "#{n} is pinned but not registered"
    end
  end

  # Each GCC's dep list carries its own versions.
  def test_each_gcc_pins_its_own_versions
    g = pkg("host_gcc")

    v11 = g.dep_list_for(Ver("11.5.0")).to_h { |d| [d.name, d.ver.to_s] }
    v16 = g.dep_list_for(Ver("16.2.0")).to_h { |d| [d.name, d.ver.to_s] }

    assert_equal "6.1.0", v11["host_gmp"]
    assert_equal "6.3.0", v16["host_gmp"]
    refute_equal v11["host_mpfr"], v16["host_mpfr"]
  end
end

#
# The C the four are compiled as. GCC 15 made C23 the default, under
# which `void g()` takes no arguments, and gmp 6.1.0's own configure
# probe -- "long long reliability test 1" -- is written exactly that
# way; it failed, and configure reported no working compiler at all.
# The recipe names the dialect on CC, and this is what says so.
#
class TestGccPrereqsAreCompiledAsGnu17 < Minitest::Test

  include TestHelper
  include OnTheFakeHost

  def setup
    reset_pkgmgr!
  end

  # What is said of an x86_64 in gmp's configure, 6.1.0 to 6.3.0, and of the
  # CPU after it.
  GMP_CONFIGURE = <<~SH
          athlon64 | k8 | x86_64)
    \tgcc_cflags_cpu="-mtune=k8 -mcpu=athlon"
    \tgcc_cflags_arch="-march=k8 -march=athlon"
    \tpath_64="x86_64/k8 x86_64"
    \t;;
          k10)
    \tgcc_cflags_cpu="-mtune=amdfam10 -mtune=k8"
    \tgcc_cflags_arch="-march=amdfam10 -march=k8"
  SH

  # Drive the real recipe up to its configure line, and stop there.
  def configure_argv_of(pkg)
    seen = []
    pkg.define_singleton_method(:run_command) { |log, argv|
      seen << [log, argv]
      false   # the first step fails, so nothing is moved or pruned
    }

    with_fake_tc do |tc|
      # The build context asks the registry for the package's
      # dependency closure -- the tokens its recipe may name.
      pkgmgr.register(pkg)
      Dir.mktmpdir do |d|
        staging = Pathname.new(d) / pkg.pkg_dirname / "6.1.0"
        FileUtils.mkdir_p(staging)
        File.write(staging / "configure", GMP_CONFIGURE)
        FileUtils.cd(staging) { bound(pkg).install_impl_internal(staging) }
        @configure = File.read(staging / "configure")
      end
    end

    assert_equal 1, seen.length, "stopped at the first step"
    assert_equal "configure.log", seen[0][0]
    return seen[0][1]
  end

  def test_gmp_is_configured_with_the_host_compiler_in_gnu17
    argv = configure_argv_of(HostGmpPackage.new)
    assert_equal "../configure", argv[0]
    any = SystemCompiler.any_cpu_flags(Host.env.machine)
    assert_includes argv, [HOST_CC_CMD, *any, "-std=gnu17"]
                            .join(" ").prepend("CC=")
    assert_includes argv, [HOST_CXX_CMD, *any, "-std=gnu++17"]
                            .join(" ").prepend("CXX=")
    assert_empty argv.grep(/\ACFLAGS=/),
                 "a CFLAGS would replace gmp's own ABI-tuned flags"
  end

  # The -march that gmp has for a plain x86_64 is that of a CPU with 3DNow!,
  # and would come after ours: it goes, and nothing else does.
  def test_gmp_adds_no_cpu_to_the_one_its_compiler_is_told
    configure_argv_of(HostGmpPackage.new)
    assert_equal GMP_CONFIGURE.lines.values_at(0, 3..7).join, @configure
  end

  # Not said, gmp names the CPU of the machine that builds it, and takes
  # the assembly and the -march of that one.
  def test_gmp_is_told_the_machine_and_no_cpu
    pkg = HostGmpPackage.new
    pkgmgr.register(pkg)
    for name, triple in { "x86_64"  => "x86_64-pc-linux-gnu",
                          "aarch64" => "aarch64-pc-linux-gnu" } do
      host = scope.host.with(arch: ALL_HOST_ARCHS[name])
      at = pkg.at(Scope.new(**scope.to_h.merge(host: host)))
      for v in HostGccPackage::PREREQS.values.map { |p| Ver(p[:gmp]) }.uniq do
        assert_equal ["--build=#{triple}"],
                     Recipe.all_argv(at.build_steps(v)).grep(/\A--build/)
      end
    end
  end

  # Nor is isl to ask the CPU: it would look for a -march by the answer,
  # and finds one on an AMD.
  def test_isl_is_told_not_to_ask_for_the_cpu
    pkg = HostIslPackage.new
    pkgmgr.register(pkg)
    for v in HostGccPackage::PREREQS.values.map { |p| Ver(p[:isl]) }.uniq do
      assert_includes Recipe.all_argv(bound(pkg).build_steps(v)),
                      "--with-gcc-arch=no"
    end
  end

  def test_all_four_share_that_configure_line
    # mpfr, mpc and isl add --with-gmp and friends on top of the same
    # install_impl_internal; the dialect comes from the shared base.
    [HostMpfrPackage, HostMpcPackage, HostIslPackage].each { |k|
      assert_equal GccPrereqPackage.instance_method(:install_impl_internal),
                   k.instance_method(:install_impl_internal),
                   "#{k} builds through GccPrereqPackage"
    }
  end
end
