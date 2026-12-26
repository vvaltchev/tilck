# SPDX-License-Identifier: BSD-2-Clause
#
# A patch directory belongs to exactly one package.
#
# It used to be keyed on pkg_dirname, which names a SOURCE DIRECTORY
# and is shared on purpose: host_ncurses and ncurses build the same
# sources for different machines, host_zlib and zlib likewise, and
# gnuefi_src hands out the very headers gnuefi compiles. Their install
# directories stay distinct because the coordinates disambiguate them.
# A patch path has no coordinates in it, so those three pairs shared
# one directory -- and a patch dropped in it was applied to both
# packages and recorded among both packages' build inputs, silently.
#
# Two of them collided at the same version, so it was not theoretical:
# it is what stopped gnuefi and ncurses from being converted to
# patches at all.
#

require_relative 'test_helper'
require_relative '../main'      # registers every package

class TestPatchDirectoriesAreNotShared < Minitest::Test

  include TestHelper

  # Snapshotted at LOAD time, deliberately. This asks about the real
  # package set, and reset_pkgmgr! empties the registry for whichever
  # test needs a clean one -- with a randomised order, reading the
  # registry from inside a test is reading whatever the previous test
  # left. Package objects keep answering after a reset; the registry
  # does not.
  PACKAGES = pkgmgr.all_packages.dup.freeze

  def all_pkgs = PACKAGES
  def pkg(name) = PACKAGES.find { |p| p.name == name }

  def test_no_two_packages_share_a_patch_directory
    by_dir = Hash.new { |h, k| h[k] = [] }
    all_pkgs.each { |p| by_dir[p.patch_dirname] << p.name }

    shared = by_dir.select { |_, names| names.length > 1 }
    assert_empty shared,
                 "these packages would receive each other's patches: " +
                 shared.map { |d, n| "#{d} <- #{n.join(', ')}" }.join("; ")
  end

  # The pairs that made this necessary, named so that a regression
  # says which relationship broke rather than just "two things clash".
  def test_the_pairs_that_share_a_source_directory_stay_apart
    pairs = [
      ["ncurses", "host_ncurses"],
      ["zlib", "host_zlib"],
      ["gnuefi", "gnuefi_src"],
    ]

    for a, b in pairs do
      pa, pb = pkg(a), pkg(b)
      refute_nil pa, "package #{a} is gone"
      refute_nil pb, "package #{b} is gone"
      assert_equal pa.pkg_dirname, pb.pkg_dirname,
                   "#{a}/#{b} no longer share a source directory: " \
                   "this test is guarding something that moved"
      refute_equal pa.patch_dirname, pb.patch_dirname,
                   "#{a} and #{b} would share a patch directory"
    end
  end

  # The prefixes, stated directly: a reader looking at
  # scripts/patches/ should be able to tell what a directory is for.
  def test_the_prefix_says_which_machine_the_package_is_for
    for p in all_pkgs do
      d = p.patch_dirname
      if p.on_host
        assert d.start_with?("host_"), "#{p.name}: host package as #{d}"
      elsif p.arch_list.nil?
        refute d.start_with?("host_", "target_"), "#{p.name}: noarch as #{d}"
      else
        assert d.start_with?("target_"), "#{p.name}: target package as #{d}"
      end
    end
  end

  # Every checked-in patch directory belongs to a package. A leftover
  # one is not harmless: it is applied to whatever package later takes
  # that name.
  def test_every_patch_directory_has_an_owner
    root = MAIN_DIR / "scripts" / "patches"
    return if !root.directory?

    owned = all_pkgs.map(&:patch_dirname).to_set
    found = Dir.children(root).select { |d| (root / d).directory? }.sort

    assert_empty found - owned.to_a,
                 "patch directories owned by no package"
  end

  # ...and every patch in one is applied by a build for some target: one
  # in a directory that is no arch's would be read by nobody.
  def test_every_patch_is_applied_somewhere
    applied = all_pkgs.flat_map { |p|
      root = p.patch_root / p.patch_dirname
      next [] if !root.directory?
      Dir.children(root).product(ALL_ARCHS.values).flat_map { |v, a|
        p.at(scope.with(arch: a)).patch_files(Ver(v))
      }
    }
    there = Pathname.glob(MAIN_DIR / "scripts" / "patches" / "**" / "*.diff")
    refute_empty there
    assert_equal there.sort, applied.uniq.sort
  end
end


#
# An install is built from the patches of its own architecture, and its
# record names those. It named the ones of every architecture: tcc has
# one for i386 and one for riscv64, and a change to either made all four
# of its installs stale.
#
class TestTheRecordHasThePatchesThatWereApplied < Minitest::Test

  include TestHelper

  BI = BuildInputs
  I386 = ALL_ARCHS["i386"]
  RV = ALL_ARCHS["riscv64"]

  def setup = reset_pkgmgr!

  def write(dir, *names)
    for n in names do
      FileUtils.mkdir_p((dir / n).dirname)
      File.write(dir / n, "#{n}\n")
    end
  end

  # What apply_patches hands to patch(1), in order.
  def applied_by(pkg, sc)
    out = []
    b = pkg.at(sc)
    b.define_singleton_method(:system) { |*_, **kw| out << kw.fetch(:in) }
    assert b.apply_patches(Ver("1.0.0"))
    return out
  end

  def test_what_is_applied_is_what_is_recorded
    with_fake_tc do
      host = HOST_ARCH.name
      all = %w[b.diff a.diff i386/z.diff i386/y.diff riscv64/x.diff
               nowhere/w.diff] + ["#{host}/v.diff"]
      target = FakePackage.new("t")
      noarch = FakePackage.new("n", arch_list: nil)
      tool = FakePackage.new("host_t", on_host: true,
                             arch_list: ALL_HOST_ARCHS.values)
      cases = [
        [target, I386, %w[a.diff b.diff i386/y.diff i386/z.diff]],
        [target, RV,   %w[a.diff b.diff riscv64/x.diff]],
        [noarch, I386, %w[a.diff b.diff]],
        [tool,   RV,   ["a.diff", "b.diff", "#{host}/v.diff"]],
      ]
      for pkg, arch, want in cases do
        with_fake_patches(pkg) do |dir|
          write(dir, *all)
          sc = scope.with(arch: arch)
          want = want.map { |n| (dir / n).to_s }
          assert_equal want, applied_by(pkg, sc), pkg.name
          assert_equal want, pkg.at(sc).build_files(Ver("1.0.0")).map(&:to_s)
        end
      end
    end
  end

  # From the command line, at the three targets of a package, whichever
  # one asks: a new patch for riscv64 is nothing to i386's install. A
  # record from before, which names every patch there was, says the same
  # of the ones that were changed or removed since, and is left as it is.
  def test_a_patch_makes_the_installs_of_its_own_arch_stale
    with_fake_tc do
      with_stubbed_externals do
        pkg = FakePackage.new("t", arch_list: [I386, RV])
        pkgmgr.register(pkg)
        with_fake_patches(pkg) do |dir|
          write(dir, "a.diff", "i386/y.diff", "riscv64/x.diff")
          at = { I386 => ["pc"], RV => ["qemu-virt", "licheerv-nano"] }
                 .flat_map { |a, bs| bs.map { |b|
            Coords.target(a, b, FAKE_GCC_VER)
          } }
          files = at.map { |c| fake_install(pkg, at: c) / BI::FILE }
          stale = -> {
            _, out = run_cli("--rebuild", "-a", "ALL", "-d", "-q")
            out.scan(/^INFO:   t:1.0.0 at (\S+)$/).flatten
          }
          i386, *riscv = at.map(&:to_s)
          assert_empty stale.call

          for f in files[0, 2] do
            kv = Record.read(f)
            every = Dir.glob("#{dir}/**/*.diff").map { |p|
              "#{BI.normalize(p)} #{BI.digest_file(p)}"
            }
            assert_equal 3, every.length
            Record.write(f, [["format", 6], ["recipe", kv["recipe"]],
                             ["file", every]])
          end
          before = files.map(&:read)
          assert_empty stale.call

          write(dir, "riscv64/new.diff")
          assert_equal riscv, stale.call
          FileUtils.rm(dir / "riscv64" / "new.diff")
          File.write(dir / "riscv64" / "x.diff", "another\n")
          assert_equal riscv, stale.call
          FileUtils.rm_rf(dir / "riscv64")
          assert_equal riscv, stale.call

          write(dir, "riscv64/x.diff")
          assert_empty stale.call
          FileUtils.rm(dir / "i386" / "y.diff")
          assert_equal [i386], stale.call
          assert_equal before, files.map(&:read)
        end
      end
    end
  end
end
