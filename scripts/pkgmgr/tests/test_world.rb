# SPDX-License-Identifier: BSD-2-Clause
#
# THE WORLD: what is installed, as one value.
#
# The instrument first: a scan must equal a second scan of the same
# tree, or no comparison against it means anything. Then what the
# value answers -- a package's installs, the one at some coordinates,
# what nobody claims -- and that a world built in memory from the
# same installs answers the same, which is what lets the planner be
# tested without a tree at all.
#

require_relative 'test_helper'

class TestWorld < Minitest::Test

  include TestHelper

  I386 = ALL_ARCHS["i386"]
  RV   = ALL_ARCHS["riscv64"]

  def two_installs
    reset_pkgmgr!
    pkg = FakePackage.new("t", arch_list: [I386, RV])
    pkgmgr.register(pkg)
    fake_install(pkg, at: pkg.at(scope.with(arch: I386)).coords)
    fake_install(pkg, at: pkg.at(scope.with(arch: RV)).coords)
    return pkg
  end

  # --- the instrument -----------------------------------------------------

  def test_a_scan_equals_a_second_scan_of_the_same_tree
    with_fake_tc do
      two_installs
      a = World.scan(pkgmgr.all_packages)
      b = World.scan(pkgmgr.all_packages)
      assert_equal a, b
      assert_equal 2, a.installs.length
    end
  end

  def test_two_readings_of_one_install_are_equal
    with_fake_tc do
      pkg = two_installs
      a, b = World.scan([pkg]).installs, World.scan([pkg]).installs
      assert_equal a, b
      refute_same a.first, b.first
      assert_equal a.first.hash, b.first.hash
    end
  end

  # --- what it answers -----------------------------------------------------

  def test_of_find_and_orphans
    with_fake_tc do
      pkg = two_installs
      FileUtils.mkdir_p(noarch_pkgs / "gone_pkg" / "1.0")
      w = World.scan(pkgmgr.all_packages)

      assert_equal 2, w.of("t").length
      assert_empty w.of("gone_pkg"), "an orphan is not a package's install"
      assert_equal ["gone_pkg"], w.orphans.map(&:pkgname)
      assert_equal 3, w.installs.length
      assert_equal w.claimed + w.orphans, w.installs

      want = pkg.at(scope.with(arch: RV)).coords
      found = w.find("t", pkg.default_ver, want)
      assert_equal want, found.coords
      assert_nil w.find("t", Ver("9.9.9"), want)
      assert_nil w.find("t", pkg.default_ver,
                        Coords.new("tilck-x86_64", "pc", "gcc-1.0"))
    end
  end

  def test_a_broken_install_is_listed_but_never_found
    with_fake_tc do
      reset_pkgmgr!
      pkg = FakePackage.new("t")
      pkg.define_singleton_method(:expected_files) { |v = nil|
        [["bin/t", false]]
      }
      pkgmgr.register(pkg)
      dir = bound(pkg).install_dir(bound(pkg).default_ver)
      # Whole is what says so and has all of its files. Neither is enough.
      says = -> { FileUtils.touch(dir / Whole::FILE) }
      has = -> {
        FileUtils.mkdir_p(dir / "bin")
        FileUtils.touch(dir / "bin" / "t")
      }
      for made, whole in { [] => false, [says] => false, [has] => false,
                           [says, has] => true } do
        FileUtils.rm_rf(dir)
        FileUtils.mkdir_p(dir)
        made.each(&:call)
        w = World.scan([pkg])
        assert_equal [!whole], w.of("t").map(&:broken)
        found = w.find("t", bound(pkg).default_ver, bound(pkg).coords)
        assert_equal whole, !found.nil?
      end
    end
  end

  # The install that is being judged counts, in the world of who judges it
  # and in no other; one with a file missing does not, nor does any other
  # install that is not whole.
  def test_an_install_counts_for_who_judges_it
    with_fake_tc do
      reset_pkgmgr!
      pkgs = %w[a b c].map { |n|
        FakePackage.new(n).tap { |p|
          p.define_singleton_method(:expected_files) { |v = nil|
            [["bin/#{name}", false]]
          }
          pkgmgr.register(p)
        }
      }
      a, b, c = pkgs.map { |p| fake_install(p, record: :broken) }
      FileUtils.rm(c / "bin" / "c")
      w = World.scan(pkgs)
      broken = ->(x) { x.installs.map { |i| [i.pkgname, i.broken] }.to_h }

      seen = w.counting([a, c])
      assert_equal({ "a" => false, "b" => true, "c" => true }, broken.(seen))
      assert_equal({ "a" => true, "b" => true, "c" => true }, broken.(w))
      assert_equal w.installs.map(&:path), seen.installs.map(&:path)
      assert_equal w.tc, seen.tc
      assert_predicate seen.installs, :frozen?

      # One that is whole stays so.
      FileUtils.touch(b / Whole::FILE)
      w = World.scan(pkgs)
      assert_equal w.of("b"), w.counting([b]).of("b")
      refute w.of("b").first.broken
    end
  end

  # A file where a directory of the layout could be is none, at any level.
  def test_a_file_in_the_way_is_passed_over
    with_fake_tc do
      reset_pkgmgr!
      planted(noarch_pkgs / "gone" / "1.0")
      FileUtils.touch(TC / "tilck-i386")
      FileUtils.touch(TC / "noarch" / "a_file")
      FileUtils.touch(TC / "noarch" / "any" / "a_file")
      FileUtils.touch(noarch_pkgs / "a_file")
      assert_equal ["gone"], World.scan([]).installs.map(&:pkgname)
    end
  end

  # What no package claims is judged by what it says itself.
  def test_an_orphan_is_whole_where_it_says_so
    with_fake_tc do
      reset_pkgmgr!
      planted(noarch_pkgs / "gone" / "1.0")
      FileUtils.mkdir_p(noarch_pkgs / "left" / "1.0")
      w = World.scan([]).judged(pkgmgr, scope)
      assert_equal({ "gone" => :ok, "left" => :broken },
                   w.orphans.to_h { |i| [i.pkgname, i.record] })
    end
  end

  # At a version that the tree does not know there is nothing to judge by,
  # whatever the record says and whether the install is whole. A version is
  # known as well when the package offers it, or another one pins it.
  def test_a_version_that_the_tree_does_not_know_is_not_judged
    with_fake_tc do
      reset_pkgmgr!
      host = { on_host: true, host_tier: :distro,
               arch_list: ALL_HOST_ARCHS.values }
      p = FakePackage.new("host_p", **host, versions: %w[1.0.0 2.0.0])
      x = FakePackage.new("host_x", **host)
      top = FakePackage.new("host_top", **host, dep_list: [
        Dep("host_x", true, ver: Ver("3.0.0"))
      ])
      [p, x, top].each { |k| pkgmgr.register(k) }
      older, newer = Ver("0.9.0"), Ver("4.0.0")
      verdicts = ->(pkg) {
        World.scan([p, x, top]).judged(pkgmgr, scope).of(pkg.name)
             .to_h { |i| [i.ver.to_s, [i.record, i.broken]] }
      }
      for pkg, known in { p => %w[1.0.0 2.0.0], x => %w[1.0.0 3.0.0] } do
        known.each { |v| fake_install(pkg, Ver(v), record: :changed) }
        fake_install(pkg, older)
        Whole.unsay(fake_install(pkg, newer, record: :changed))
        want = known.to_h { |v| [v, [:changed, false]] }
        assert_equal want.merge("0.9.0" => [:unknown, false],
                                "4.0.0" => [:unknown, true]),
                     verdicts.(pkg)
      end
    end
  end

  # A world built from the installs a scan found answers exactly as
  # the scan does: the planner can be handed one with no tree behind it.
  def test_a_world_built_in_memory_answers_as_the_scanned_one
    with_fake_tc do
      pkg = two_installs
      scanned = World.scan([pkg])
      built = World.of(scanned.installs)
      assert_equal [TC, nil, nil], [scanned, built, World.empty].map(&:tc)
      assert_equal scanned.installs, built.installs
      want = pkg.at(scope.with(arch: I386)).coords
      assert_equal scanned.find("t", pkg.default_ver, want),
                   built.find("t", pkg.default_ver, want)
    end
  end

  # --- the manager's one copy ------------------------------------------

  # Held until a writer says the tree changed, then read again.
  def test_the_manager_scans_once_per_change
    with_fake_tc do
      reset_pkgmgr!
      pkg = FakePackage.new("t")
      pkgmgr.register(pkg)
      before = pkgmgr.world
      assert_same before, pkgmgr.world, "no change, no rescan"
      assert_empty before.of("t")

      fake_install(pkg)                          # announces the change
      after = pkgmgr.world
      refute_same before, after
      assert_equal 1, after.of("t").length
      assert_equal 1, pkg.get_install_list.length
      assert bound(pkg).installed?(bound(pkg).default_ver)
    end
  end

  # A package bound with a world reads that world, whatever the
  # manager holds.
  def test_a_package_bound_with_a_world_reads_that_world
    with_fake_tc do
      reset_pkgmgr!
      pkg = FakePackage.new("t")
      pkgmgr.register(pkg)
      fake_install(pkg)
      empty = World.empty
      b = pkg.at(scope, world: empty)
      refute b.installed?(pkg.default_ver)
      assert bound(pkg).installed?(bound(pkg).default_ver),
             "bound without a world: the manager's"
      assert_raises(ArgumentError) { pkg.at(scope, world: []) }
    end
  end

  # The index behind World#of is not part of the value: two worlds of
  # the same installs are equal, and a world built from another's
  # installs answers the same.
  def test_the_index_is_not_a_field
    with_fake_tc do
      two_installs
      a = World.scan(pkgmgr.all_packages)
      b = World.of(a.installs)
      assert_equal a.installs, b.installs
      assert_equal a.of("t"), b.of("t")
      assert_equal 2, a.of("t").length
      assert_equal [], a.of("nobody")
      assert a.of("nobody").frozen?
      refute_includes a.of("t").map(&:pkg), nil, "orphans are not claimed"
    end
  end
end

# The dependency graph is remembered per scope for the life of the
# registry, and forgotten when the registry changes.
class TestGraphMemo < Minitest::Test
  include TestHelper

  def setup = reset_pkgmgr!

  def test_the_graph_is_built_once_per_scope
    pkgmgr.register(FakePackage.new("a", dep_list: [Dep("b", false)]))
    pkgmgr.register(FakePackage.new("b"))
    g1 = Planner.graph(pkgmgr, scope)
    g2 = Planner.graph(pkgmgr, scope)
    assert_same g1, g2, "rebuilt for the same scope"
    assert g1.frozen?
    # Another arch than the scope's, whichever the scope's is: on a
    # riscv64 runner, riscv64 IS the scope.
    other = ALL_ARCHS.values.find { |a| a != scope.arch }
    refute_same g1, Planner.graph(pkgmgr, scope.with(arch: other))
    refute_same g1, Planner.graph(pkgmgr, scope, stacks: false)
  end

  def test_registering_a_package_forgets_the_graph
    pkgmgr.register(FakePackage.new("a"))
    g1 = Planner.graph(pkgmgr, scope)
    assert_equal({ "a" => [] }, g1.slice("a"))
    pkgmgr.register(FakePackage.new("c", dep_list: [Dep("a", false)]))
    g2 = Planner.graph(pkgmgr, scope)
    refute_same g1, g2
    assert_equal ["a"], g2["c"]
  end

  # A package's default version can follow the stack in effect
  # (host_gcc's does), and its dependencies follow its version.
  def test_moving_the_default_stack_forgets_the_graph
    pkgmgr.register(FakePackage.new("a"))
    g1 = Planner.graph(pkgmgr, scope)
    with_host_stack(Ver("9.9.9")) {
      refute_same g1, Planner.graph(pkgmgr, scope)
    }
  end
end
