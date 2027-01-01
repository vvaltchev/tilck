# SPDX-License-Identifier: BSD-2-Clause
#
# THE PLANNER, ON VALUES.
#
# Every case hands the planner a World built in memory -- the installs
# a scan found, with no tree behind them any more -- and reads the
# Plan back. Nothing here runs a build: what -s would do is a value,
# and these pin what the value says for the shapes the bugs had.
#

require_relative 'test_helper'

class TestPlanner < Minitest::Test

  include TestHelper

  HOST = { on_host: true, host_tier: :distro,
           arch_list: ALL_HOST_ARCHS.values }.freeze
  I386 = ALL_ARCHS["i386"]
  RV   = ALL_ARCHS["riscv64"]

  def setup
    reset_pkgmgr!
  end

  # a -> b -> c, registered.
  def chain
    c = FakePackage.new("c")
    b = FakePackage.new("b", dep_list: [Dep("c", false)])
    a = FakePackage.new("a", dep_list: [Dep("b", false)])
    [a, b, c].each { |p| pkgmgr.register(p) }
    return [a, b, c]
  end

  # The world as a value, cut loose from the tree it was read from.
  def world_now = World.of(World.scan(pkgmgr.all_packages).installs)

  def plan(requested, **kw)
    return Planner.plan_install(pkgmgr, world_now, requested, scope,
                                **kw)
  end

  # --- what is built, in what order, with what marks -----------------------

  def test_the_closure_is_built_dependencies_first_and_deps_are_auto
    with_fake_tc do
      chain
      p = plan([["a", nil]])
      assert_equal %w[c b a], p.builds.map(&:name)
      assert_equal %i[auto auto manual], p.builds.map(&:mark)
      assert_equal %i[default default default], p.builds.map(&:origin)
      assert_empty p.removes
      assert_empty p.marks
    end
  end

  def test_what_is_installed_at_its_bound_version_is_not_built
    with_fake_tc do
      a, b, c = chain
      fake_install(c)
      p = plan([["a", nil]])
      assert_equal %w[b a], p.builds.map(&:name)
      fake_install(b)
      fake_install(a)
      assert_empty plan([["a", nil]]).builds
    end
  end

  # A version asked for by name is pinned even when it is the default;
  # a dependency's is pinned only when a pin moved it off the default.
  def test_origin_is_pinned_for_a_named_version_and_a_moved_one
    with_fake_tc do
      gmp = FakePackage.new("host_gmp", **HOST)
      gmp.define_singleton_method(:default_ver) { Ver("2.0.0") }
      gmp.define_singleton_method(:installable_versions) {
        [Ver("1.0.0"), Ver("2.0.0")]
      }
      pinner = FakePackage.new("host_pinner", **HOST,
                               dep_list: [Dep("host_gmp", true,
                                              ver: Ver("1.0.0"))])
      [gmp, pinner].each { |p| pkgmgr.register(p) }

      p = plan([["host_pinner", Ver("1.0.0")]])
      by = p.builds.to_h { |b| [b.name, b] }
      assert_equal :pinned, by["host_pinner"].origin, "named"
      assert_equal :pinned, by["host_gmp"].origin, "moved by the pin"
      assert_equal Ver("1.0.0"), by["host_gmp"].ver
      assert_equal({ "host_gmp" => Ver("1.0.0") }, by["host_pinner"].against)
      assert_equal Ver("1.0.0"), by["host_pinner"].bound["host_gmp"]
      assert_match(/host_gmp: using 1.0.0, not the default 2.0.0/,
                   p.notes.join("\n"))
    end
  end

  def test_two_pins_that_disagree_are_a_refusal_not_a_plan
    with_fake_tc do
      x = FakePackage.new("host_x", **HOST)
      x.define_singleton_method(:installable_versions) {
        [Ver("1.0.0"), Ver("2.0.0")]
      }
      a = FakePackage.new("host_a", **HOST,
                          dep_list: [Dep("host_x", true, ver: Ver("1.0.0"))])
      b = FakePackage.new("host_b", **HOST,
                          dep_list: [Dep("host_x", true, ver: Ver("2.0.0"))])
      [x, a, b].each { |p| pkgmgr.register(p) }

      r = plan([["host_a", nil], ["host_b", nil]])
      assert_kind_of Refusal, r
      assert_match(/Version conflict/, r.message)
    end
  end

  # --- -f: what is replaced is what comes back -----------------------------

  def test_force_replaces_exactly_what_the_request_recreates
    with_fake_tc do
      a, b, c = chain
      dir = [a, b, c].map { |p| fake_install(p) }.first
      p = plan([["a", nil]], force: true)
      assert_equal [Replace], p.actions.map(&:class), "the dependencies stay"
      r = p.replaces.first
      assert_equal ["a", dir, "a"],
                   [r.install.pkgname, r.install.path, r.build.name]
    end
  end

  # What is built is in the order in which it is built, replaced or not.
  def test_force_on_what_is_not_installed_is_an_install
    with_fake_tc do
      _, b, = chain
      p = plan([["a", nil]], force: true)
      assert_equal [Build] * 3, p.actions.map(&:class)
      assert_equal %w[c b a], p.builds.map(&:name)

      fake_install(b)
      p = plan([["a", nil], ["b", nil]], force: true)
      assert_equal [Build, Replace, Build], p.actions.map(&:class)
      assert_equal %w[c b a], p.builds.map(&:name)
      assert_empty p.removes
    end
  end

  # One version is asked for, the default one if none is named, and the
  # others stay, there for a reason of their own. A forced GCC once took all
  # six away. Where the one that is asked for is not there, it is installed.
  def test_force_is_about_the_one_version_that_is_asked_for
    with_fake_tc do
      t = two_versions("t")                  # 2.0.0 is the default
      v1, v2 = Ver("1.0.0"), Ver("2.0.0")
      replaced = ->(ver) {
        p = plan([["t", ver]], force: true)
        left = p.apply(pkgmgr, world_now).of("t").map(&:ver)
        assert_equal [v1, v2], left.sort
        assert_equal [ver || v2], p.builds.map(&:ver)
        p.replaces.map { |r| r.install.ver }
      }
      fake_install(t, v1)
      assert_empty replaced.(nil)
      assert_equal [v1], plan([["t", v1]], force: true)
                           .replaces.map { |r| r.install.ver }
      fake_install(t, v2)
      assert_equal [v2], replaced.(nil)
      assert_equal [v2], replaced.(v2)
      assert_equal [v1], replaced.(v1)
    end
  end

  # The real package whose build writes two installs: i386's is about both,
  # x86_64's about its own.
  def test_what_a_forced_gnuefi_is_about
    with_fake_tc do
      gnuefi = REAL_PACKAGES.find { |p| p.name == "gnuefi" }
      pkgmgr.register(gnuefi)
      x64 = scope.with(arch: ALL_ARCHS["x86_64"])
      both = [scope, x64].map { |sc|
        fake_install(gnuefi, at: gnuefi.at(sc).coords)
      }
      about = ->(sc) {
        ver = gnuefi.at(sc).default_ver
        Planner.at_the_place_of(pkgmgr, world_now, "gnuefi", ver, sc)
               .map(&:path)
      }
      assert_equal both.sort, about.(scope).sort
      assert_equal both.last(1), about.(x64)
    end
  end

  # One build writes an install for each of two archs, and replaces both, or
  # the one that there is.
  def test_force_is_one_build_for_the_installs_of_two_archs
    archs = [ALL_ARCHS["i386"], ALL_ARCHS["x86_64"]]
    for there in [archs, archs.first(1), archs.last(1)] do
      reset_pkgmgr!
      with_fake_tc do
        t = FakePackage.new("t", arch_list: archs)
        t.define_singleton_method(:install_archs) { |v = nil| archs }
        pkgmgr.register(t)
        there.each { |a|
          fake_install(t, at: t.at(scope.with(arch: a)).coords)
        }
        p = plan([["t", nil]], force: true)
        assert_equal [Replace], p.actions.map(&:class)
        assert_equal 2, p.apply(pkgmgr, world_now).installs.length
      end
    end
  end

  # --- claims ----------------------------------------------------------------

  def test_a_claimed_package_already_here_as_a_dependency_is_re_marked
    with_fake_tc do
      _, b, c = chain
      fake_install(c, mark: :auto)
      fake_install(b, mark: :auto)
      p = plan([["b", nil]])
      assert_equal ["b"], p.marks.map { |m| m.install.pkgname }
      assert p.marks.first.manual
      assert_empty p.builds
      assert_empty plan([["b", nil]], claimed: []).marks, "not claimed"
    end
  end

  # An upgrade has the mark of what it replaces. A root that is neither
  # claimed nor an upgrade is a dependency that is named by its version,
  # as --rebuild names them: another version that the user has asked for
  # does not make it the user's.
  def test_only_an_upgrade_inherits_the_mark_of_what_it_replaces
    with_fake_tc do
      t = FakePackage.new("t")
      t.define_singleton_method(:installable_versions) {
        [Ver("1.0.0"), Ver("2.0.0")]
      }
      pkgmgr.register(t)
      fake_install(t, Ver("1.0.0"), mark: :manual)
      two = [["t", Ver("2.0.0")]]
      mark = ->(**kw) { plan(two, **kw).builds.first.mark }
      assert_equal :manual, mark.call(claimed: [], upgrades: ["t"]),
                   "the old default install was the user's"
      assert_equal :auto, mark.call(claimed: [])
      assert_equal :manual, mark.call(claimed: ["t"])
    end
  end

  # What a rebuild puts in is a dependency at a version that nobody asked
  # for: not pinned at its default, which --upgrade has then to move. And
  # an install that is not whole is built against what its record names,
  # and where it names nothing against what a new one would be, however
  # many versions there are.
  def test_what_a_rebuild_puts_in_is_nobody_s_wish
    with_fake_tc do
      a, b, = chain
      b.define_singleton_method(:installable_versions) {
        [Ver("1.0.0"), Ver("2.0.0")]
      }
      dir = fake_install(a, record: :broken)
      build = ->(name) {
        Planner.plan_rebuild(pkgmgr, judged, [scope]).builds
               .find { |x| x.name == name }
               .then { |x| [x.ver.to_s, x.origin, x.mark] }
      }
      assert_equal ["1.0.0", :default, :auto], build.call("b")
      InstallRecord.remark_against(dir, { "b" => Ver("2.0.0"),
                                          "gone" => Ver("1.0.0") })
      pkgmgr.refresh
      assert_equal ["2.0.0", :pinned, :auto], build.call("b")

      InstallRecord.remark_against(dir, {})
      fake_install(b, Ver("1.0.0"))
      fake_install(b, Ver("2.0.0"), origin: :pinned)
      plan = Planner.plan_rebuild(pkgmgr, judged, [scope])
      assert_equal({ "b" => Ver("1.0.0") }, plan.builds.last.against)
    end
  end

  # What is built because the one that is there is not whole is that one
  # again: pinned if it was, and the user's if it was. Neither is what a
  # request that needs it as a dependency would say.
  def test_a_build_in_the_place_of_a_broken_install_keeps_its_reasons
    for origin, mark in %i[default pinned].product(%i[manual auto]) do
      reset_pkgmgr!
      with_fake_tc do
        chain
        fake_install(pkgmgr.get("c"), record: :broken, origin: origin,
                     mark: mark)
        c, b, = plan([["b", nil]]).builds
        assert_equal ["c", origin, mark], [c.name, c.origin, c.mark]
        assert_equal ["b", :default, :manual], [b.name, b.origin, b.mark]

        # Asked for by name it is the user's, as one that is whole is.
        c, = plan([["c", nil]]).builds
        assert_equal [origin, :manual], [c.origin, c.mark]
      end
    end
  end

  # A build that writes two installs keeps what either of them says.
  def test_a_build_of_two_installs_keeps_the_reasons_of_both
    with_fake_tc do
      archs = [ALL_ARCHS["i386"], ALL_ARCHS["x86_64"]]
      t = FakePackage.new("t", arch_list: archs)
      t.define_singleton_method(:install_archs) { |v = nil| archs }
      pkgmgr.register(t)
      i386, x64 = archs.map { |a| t.at(scope.with(arch: a)).coords }
      fake_install(t, at: i386, record: :broken, origin: :pinned)
      fake_install(t, at: x64, mark: :auto)
      b = plan([["t", nil]], claimed: []).builds.first
      assert_equal %i[pinned manual], [b.origin, b.mark]
    end
  end

  # --- the stack -----------------------------------------------------------

  # A request that binds host_gcc builds into that stack; one that
  # binds no compiler builds into the stack in effect.
  def test_the_plan_builds_into_the_stack_the_request_resolves_to
    with_fake_tc do
      gcc = FakePackage.new("host_gcc", **HOST)
      gcc.define_singleton_method(:installable_versions) {
        [Ver("7.7.7"), Ver("8.8.8")]
      }
      gcc.define_singleton_method(:default_ver) { scope.stack }
      s = FakePackage.new("host_s", on_host: true, host_tier: :stack,
                          arch_list: ALL_HOST_ARCHS.values,
                          dep_list: [Dep("host_gcc", true)])
      [gcc, s].each { |p| pkgmgr.register(p) }
      pkgmgr.default_stack = Ver("7.7.7")

      p = plan([["host_gcc", Ver("8.8.8")]])
      assert_equal Ver("8.8.8"), p.scope.stack
      assert_equal Ver("7.7.7"), plan([["host_s", nil]]).scope.stack
      assert_equal Ver("7.7.7"), plan([["host_s", nil]]).bound["host_gcc"]
    end
  end

  # A target package is built with the cross compiler of its arch, a
  # dependency it does not declare. The binder has to see it as the
  # graph does, or the compiler is in the plan with no version bound.
  def test_the_implicit_cross_compiler_is_bound_and_built_first
    with_fake_tc do
      t = FakePackage.new("t")
      cc = FakePackage.new("gcc-#{ARCH.name}-musl", on_host: true,
                           is_compiler: true, host_tier: :portable,
                           arch_list: ALL_HOST_ARCHS.values,
                           target_arch: ARCH)
      [t, cc].each { |p| pkgmgr.register(p) }

      p = plan([["t", nil]])
      assert_equal [cc.name, "t"], p.builds.map(&:name)
      assert_equal cc.default_ver, p.bound[cc.name]
      refute_nil p.builds.first.ver

      fake_install(cc)
      assert_equal ["t"], plan([["t", nil]]).builds.map(&:name),
                   "an installed compiler is not in the plan"
    end
  end

  # A target that declares its compiler itself gets it once, not twice.
  def test_a_declared_cross_compiler_dependency_is_not_added_again
    with_fake_tc do
      cc_name = "gcc-#{ARCH.name}-musl"
      t = FakePackage.new("t", dep_list: [Dep(cc_name, true)])
      cc = FakePackage.new(cc_name, on_host: true, is_compiler: true,
                           host_tier: :portable,
                           arch_list: ALL_HOST_ARCHS.values,
                           target_arch: ARCH)
      [t, cc].each { |p| pkgmgr.register(p) }
      assert_equal [cc_name], Planner.graph(pkgmgr, scope)["t"]
      assert_equal [cc_name, "t"], plan([["t", nil]]).builds.map(&:name)
    end
  end

  def test_a_name_that_is_no_package_is_refused_not_planned
    with_fake_tc do
      chain
      FileUtils.mkdir_p(noarch_pkgs / "ghost" / "1.0")   # an orphan
      r = plan([["ghost", nil]], force: true)
      assert_kind_of Refusal, r
      assert_match(/Package not found: ghost/, r.message)
    end
  end

  # The mark an upgrade inherits comes from a DEFAULT install that is
  # the user's, whole or not: a pinned one and an automatic one say
  # nothing.
  def test_an_inherited_mark_comes_only_from_a_manual_default
    with_fake_tc do
      t = FakePackage.new("t")
      t.define_singleton_method(:expected_files) { |v = nil|
        [["bin/t", false]]
      }
      pkgmgr.register(t)
      one = Ver("1.0.0")

      dir = fake_install(t, one, origin: :default, mark: :manual)
      assert_equal :manual, Planner.inherited_mark(pkgmgr.world, "t")

      FileUtils.rm_f(dir / "bin" / "t")                   # broken now
      pkgmgr.installs_changed!
      assert pkgmgr.world.of("t").first.broken
      assert_equal :manual, Planner.inherited_mark(pkgmgr.world, "t")

      FileUtils.rm_rf(dir)
      fake_install(t, one, origin: :pinned, mark: :manual)
      assert_equal :auto, Planner.inherited_mark(pkgmgr.world, "t")

      FileUtils.rm_rf(dir)
      fake_install(t, one, origin: :default, mark: :auto)
      assert_equal :auto, Planner.inherited_mark(pkgmgr.world, "t")
    end
  end

  # --- -u, --mark, --autoremove: on values -----------------------------------

  def uninstall(name, **kw)
    return Planner.plan_uninstall(pkgmgr, world_now, name, scope, **kw)
  end

  def test_uninstall_takes_the_default_here_else_everything_here
    with_fake_tc do
      t = FakePackage.new("t")
      t.define_singleton_method(:installable_versions) {
        [Ver("1.0.0"), Ver("2.0.0")]
      }
      pkgmgr.register(t)
      fake_install(t, Ver("2.0.0"))
      vers = ->(pl) { pl.removes.map { |r| r.install.ver } }
      assert_equal [Ver("2.0.0")], vers.call(uninstall("t")),
                   "the default is not here: everything here goes"
      fake_install(t, Ver("1.0.0"))
      assert_equal [Ver("1.0.0")], vers.call(uninstall("t")),
                   "the default is here: only it goes"
      assert_empty uninstall("t").notes, "a match has nothing to say"
      assert_equal 2, uninstall("t", ver: "ALL").removes.length
    end
  end

  def test_a_version_that_is_not_here_removes_nothing_and_says_so
    with_fake_tc do
      t = FakePackage.new("t")
      pkgmgr.register(t)
      fake_install(t)
      p = uninstall("t", ver: Ver("9.9.9"))
      assert_empty p.removes
      assert_match(/9.9.9 is not installed at these coordinates/,
                   p.notes.join("\n"))
      refute_match(/nothing matched/, p.notes.join("\n"))
    end
  end

  def test_nothing_matched_names_where_it_is
    with_fake_tc do
      t = FakePackage.new("t", arch_list: [I386, RV])
      pkgmgr.register(t)
      fake_install(t, at: t.at(scope.with(arch: RV)).coords)
      p = uninstall("t")                       # the scope's arch: i386
      assert_empty p.removes
      assert_match(/t: nothing matched/, p.notes.join("\n"))
      assert_match(/installed at tilck-riscv64/, p.notes.join("\n"))
    end
  end

  def test_all_spares_the_compilers_unless_forced_and_never_the_interpreter
    with_fake_tc do
      t = FakePackage.new("t")
      cc = FakePackage.new("gcc-#{ARCH.name}-musl", on_host: true,
                           is_compiler: true, host_tier: :portable,
                           arch_list: ALL_HOST_ARCHS.values,
                           target_arch: ARCH)
      ruby = FakePackage.new("ruby")     # the name is what is spared
      [t, cc, ruby].each { |p| pkgmgr.register(p) }
      [t, cc, ruby].each { |p| fake_install(p) }
      names = ->(pl) { pl.removes.map { |r| r.install.pkgname }.sort }
      assert_equal ["t"], names.call(uninstall("ALL"))
      assert_equal [cc.name, "t"], names.call(uninstall("ALL", force: true))
      assert_equal [cc.name], names.call(uninstall("ALL", force: true,
                                                   except: ["t"]))
      assert_empty uninstall("ALL").notes, "ALL that matched says nothing"
    end
  end

  # `-u ALL` on a clean tree is a no-op by design, and so is --clean:
  # neither says "nothing matched".
  def test_all_on_an_empty_tree_says_nothing
    with_fake_tc do
      chain
      p = uninstall("ALL")
      assert_empty p.removes
      assert_empty p.notes
      c = Planner.plan_clean(pkgmgr, world_now, scope)
      assert_empty c.removes
      assert_empty c.notes
    end
  end

  # --clean is every arch: without -a ALL, ALL means the scope's arch.
  def test_clean_takes_every_arch_where_all_takes_the_scopes
    with_fake_tc do
      t = FakePackage.new("t", arch_list: [I386, RV])
      pkgmgr.register(t)
      fake_install(t, at: t.at(scope.with(arch: I386)).coords)
      fake_install(t, at: t.at(scope.with(arch: RV)).coords)
      assert_equal 1, uninstall("ALL").removes.length
      c = Planner.plan_clean(pkgmgr, world_now, scope)
      assert_equal 2, c.removes.length
    end
  end

  def test_mark_is_the_same_selection_re_marked
    with_fake_tc do
      _, b, c = chain
      fake_install(c, mark: :auto)
      fake_install(b, mark: :manual)
      p = Planner.plan_mark(pkgmgr, world_now, "c", true, scope)
      assert_equal ["c"], p.marks.map { |m| m.install.pkgname }
      assert p.marks.first.manual
      assert_empty p.notes, "a match has nothing to say"
      gone = Planner.plan_mark(pkgmgr, world_now, "c", true, scope,
                               ver: Ver("9.9.9"))
      assert_empty gone.marks
      assert_match(/9.9.9 is not installed/, gone.notes.join("\n"))
      refute_match(/nothing matched/, gone.notes.join("\n"))
      p2 = Planner.plan_mark(pkgmgr, world_now, "a", false, scope)
      assert_empty p2.marks
      assert_match(/a: nothing matched, so nothing was marked/,
                   p2.notes.join("\n"))
    end
  end

  # A host install is not built with a cross compiler, so it does not
  # hold one; a target install does.
  def test_only_a_target_install_needs_the_cross_compiler
    with_fake_tc do
      t = FakePackage.new("t")
      h = FakePackage.new("host_h", **HOST)
      cc = FakePackage.new("gcc-#{ARCH.name}-musl", on_host: true,
                           is_compiler: true, host_tier: :portable,
                           arch_list: ALL_HOST_ARCHS.values,
                           target_arch: ARCH)
      [t, h, cc].each { |p| pkgmgr.register(p) }
      [t, h, cc].each { |p| fake_install(p) }
      installs, needs, = Planner.install_graph(pkgmgr, world_now,
                                               scope)
      by = installs.to_h { |i| [i.pkgname, i] }
      assert_equal [cc.name], needs[by["t"]].map(&:pkgname)
      assert_empty needs[by["host_h"]]
    end
  end

  # Unusable travels the whole chain whatever order the installs are
  # visited in: top needs mid needs base needs what is gone, and top
  # is visited first.
  def test_unusable_reaches_the_end_of_a_chain_visited_top_first
    with_fake_tc do
      gone = FakePackage.new("gone")
      base = FakePackage.new("base", dep_list: [Dep("gone", false)])
      mid  = FakePackage.new("mid",  dep_list: [Dep("base", false)])
      top  = FakePackage.new("top",  dep_list: [Dep("mid", false)])
      [top, mid, base, gone].each { |p| pkgmgr.register(p) }
      [top, mid, base].each { |p| fake_install(p) }
      bad = Planner.unusable(*Planner.install_graph(pkgmgr, world_now,
                                                    scope))
      words = bad.to_h { |i, w| [i.pkgname, w] }
      assert_equal({ "base" => ["gone 1.0.0"], "mid" => ["base 1.0.0"],
                     "top" => ["mid 1.0.0"] }, words,
                   "each says what it waits for: the gone, or the unusable")
    end
  end

  # What nothing manual holds goes, dependents before what they need.
  def test_autoremove_takes_the_unheld_dependents_first
    with_fake_tc do
      a, b, c = chain
      fake_install(c, mark: :auto)
      fake_install(b, mark: :auto)
      fake_install(a, mark: :auto)
      p = Planner.plan_autoremove(pkgmgr, world_now, scope)
      assert_equal %w[a b c], p.removes.map { |r| r.install.pkgname }

      ba = bound(a)
      InstallRecord.remark(ba.install_dir(ba.default_ver), true, true)
      pkgmgr.installs_changed!
      p2 = Planner.plan_autoremove(pkgmgr, world_now, scope)
      assert_empty p2.removes, "a manual root holds its closure"
      assert_match(/Nothing to remove/, p2.notes.join("\n"))
    end
  end

  # --- upgrades, staleness, rebuilds: on values ------------------------------

  def two_versions(name, **kw)
    p = FakePackage.new(name, **kw)
    p.define_singleton_method(:installable_versions) {
      [Ver("1.0.0"), Ver("2.0.0")]
    }
    p.define_singleton_method(:default_ver) { Ver("2.0.0") }
    pkgmgr.register(p)
    return p
  end

  def judged = world_now.judged(pkgmgr, scope)

  # An install made as the default whose default moved wants the new
  # one; a pinned install is left alone.
  def test_upgradable_is_a_default_install_whose_default_moved
    with_fake_tc do
      t = two_versions("t")
      fake_install(t, Ver("1.0.0"), origin: :default, mark: :manual)
      assert_equal ["t"], Planner.upgradable(pkgmgr, world_now,
                                             scope).map(&:name)
      p = Planner.plan_upgrade(pkgmgr, world_now, scope)
      assert_equal [["t", Ver("2.0.0"), :manual]],
                   p.builds.map { |b| [b.name, b.ver, b.mark] },
                   "the new version inherits the old one's mark"

      FileUtils.rm_rf(bound(t).install_dir(Ver("1.0.0")))
      fake_install(t, Ver("1.0.0"), origin: :pinned)
      assert_empty Planner.upgradable(pkgmgr, world_now, scope)
      assert Planner.plan_upgrade(pkgmgr, world_now, scope).empty?
    end
  end

  # A package as most are: it offers no choice of versions, and has moved on
  # to 2.0.0.
  def moved_on(name, **kw)
    p = FakePackage.new(name, **kw)
    p.define_singleton_method(:default_ver) { Ver("2.0.0") }
    pkgmgr.register(p)
    return p
  end

  # ...until the default version is there, whole, whoever asked for it, and
  # at the same place: the one of another arch is that arch's.
  def test_nothing_is_upgradable_once_the_default_version_is_there
    v1, v2 = Ver("1.0.0"), Ver("2.0.0")
    rv = scope.with(arch: RV)
    for how in [{}, { origin: :pinned }, { mark: :auto }] do
      reset_pkgmgr!
      with_fake_tc do
        t = moved_on("t")
        fake_install(t, v1, record: :changed)
        fake_install(t, v2, at: t.at(rv).coords)
        assert_equal [t.name],
                     Planner.upgradable(pkgmgr, judged, scope).map(&:name)
        fake_install(t, v2, record: :broken)
        assert_equal [2, ["NEEDS_UPGRADE t", "NEEDS_REBUILD t"]],
                     Planner.check_updates(pkgmgr, judged, [scope])
        fake_install(t, v2, **how)
        assert_empty Planner.upgradable(pkgmgr, judged, scope)
        assert Planner.plan_upgrade(pkgmgr, judged, scope).empty?
        assert_equal [0, []], Planner.check_updates(pkgmgr, judged, [scope, rv])

        # The old one is behind still, and that is all right.
        old, new = [v1, v2].map { |v| bound(t).find_install(v) }
        assert bound(t).behind?(old)
        refute bound(t).behind?(new)
      end
    end
  end

  # At a version that this tree does not know, an install is not judged: the
  # version's pin goes when the default moves, so it would read as changed
  # for good, and could not be built. So it is wherever the install is,
  # whoever asked for it, and whether it is whole. The new one is built
  # again, which it was not as long as the old one was there.
  def test_an_install_at_a_version_that_is_not_known_is_not_stale
    with_fake_tc do
      s = moved_on("host_s", on_host: true, host_tier: :stack,
                   arch_list: ALL_HOST_ARCHS.values)
      other = s.at(scope.with(stack: Ver("8.8.8"))).coords
      v1, v2 = Ver("1.0.0"), Ver("2.0.0")
      stale = -> { Planner.stale_installs(pkgmgr, judged, scope).map(&:last) }
      fake_install(s, v1, record: :changed)
      fake_install(s, v1, at: other, record: :changed)
      assert_empty stale.call
      new = fake_install(s, v2, record: :changed)
      assert_equal [new], stale.call.map(&:path)
      p = Planner.plan_rebuild(pkgmgr, judged, [scope])
      assert_equal [new], p.replaces.map { |r| r.install.path }

      Whole.unsay(fake_install(s, v1, at: other))
      fake_install(s, Ver("0.9.0"), record: :changed, origin: :pinned)
      assert_equal [new], stale.call.map(&:path)

      # One that the package still offers is known, and judged.
      s.define_singleton_method(:installable_versions) { [Ver("2.0.0"), v1] }
      assert_equal 3, stale.call.length
    end
  end

  # The stack of a compiler that this tree does not build any more. What is
  # in it is at a version that the tree knows, and is not judged; nor can it
  # be built again there, against a new version of what it needs.
  def test_nothing_is_judged_in_a_stack_that_this_tree_does_not_build
    with_fake_tc do
      gcc = FakePackage.new("host_gcc", **HOST)
      gcc.define_singleton_method(:default_ver) { scope.stack }
      gcc.define_singleton_method(:installable_versions) {
        [Ver("7.7.7"), Ver("8.8.8")]
      }
      pkgmgr.register(gcc)
      x = moved_on("host_x", **HOST)
      s = FakePackage.new("host_s", on_host: true, host_tier: :stack,
                          arch_list: ALL_HOST_ARCHS.values,
                          dep_list: [Dep("host_gcc", true),
                                     Dep("host_x", true)])
      pkgmgr.register(s)
      with_host_stack(Ver("7.7.7")) do
        fake_install(x, Ver("1.0.0"), origin: :pinned)
        for v, state, again in [["6.6.6", :unknown, false],
                                ["8.8.8", :changed, true]] do
          at = Coords.new(HOST_OS_ARCH, nil, "gcc-#{v}")
          fake_install(s, at: at, record: :changed,
                       against: { "host_gcc" => Ver(v),
                                  "host_x" => Ver("1.0.0") })
          i = judged.of("host_s").find { |e| e.coords == at }
          assert_equal state, i.record, v
          gone = world_now.of("host_x")
          alone = World.of([i, *gone])
          b = Planner.breaks_of(pkgmgr, alone, gone, scope)
          assert_equal [i], b.direct.keys
          assert_equal again, !b.again.nil?, v
        end
      end
    end
  end

  # What an install needs and is not there, in two: what can be put back and
  # what cannot. The recipe of today is not the only one who says what is
  # needed: the install was built with what its record names. Of a name that
  # is no package nobody knows where it would be, and none is asked for.
  def test_what_is_absent_can_be_put_back_or_not
    with_fake_tc do
      d = moved_on("d")
      old, now = Ver("1.0.0"), Ver("2.0.0")
      e = FakePackage.new("e")
      t = FakePackage.new("t", dep_list: [Dep("d", false)])
      [e, t].each { |p| pkgmgr.register(p) }
      away = ->(against) {
        fake_install(t, against: against)
        w = judged
        [Planner.absent(pkgmgr, w, scope).values_at(*w.of("t")).first,
         Planner.check_updates(pkgmgr, w, [scope]).last]
      }
      assert_equal [[["d"], []], ["NEEDS_INSTALL d"]], away.({ "d" => now })
      assert_equal [[[], ["d"]], ["NEEDS_REBUILD t"]], away.({ "d" => old })
      assert_equal [[["d", "e"], []], ["NEEDS_INSTALL d e"]],
                   away.({ "d" => now, "e" => old })
      assert_equal [[["d"], ["e"]],
                    ["NEEDS_REBUILD t", "NEEDS_INSTALL d"]],
                   away.({ "d" => now, "e" => Ver("0.5.0"), "x" => old })

      # Built again it is against what the recipe names, at the version of
      # today, which is put in first.
      p = Planner.plan_rebuild(pkgmgr, judged, [scope])
      assert_equal [["d", now], ["t", Ver("1.0.0")]],
                   p.builds.map { |b| [b.name, b.ver] }
      assert_equal({ "d" => now }, p.builds.last.against)

      # Not from before its version was written down: with none there it is
      # the one of today. With two, elsewhere, it was one or the other, and
      # one of them can be put back. And where one of them is here, it does.
      assert_equal ["NEEDS_INSTALL d"], away.({}).last
      there = d.at(scope.with(arch: RV))
      [old, now].each { |v| fake_install(d, v, at: there.coords(v)) }
      assert_equal [[["d"], []], ["NEEDS_INSTALL d"]], away.({})
      fake_install(d, old, origin: :pinned)
      assert_equal [[[], []], []], away.({})
    end
  end

  # What a removal breaks, as a value: who names it, each with what it loses;
  # who names those; and the builds that would do without it. Not a list of
  # packages, though its record has a version of each.
  def test_what_a_removal_breaks
    with_fake_tc do
      d = moved_on("d")
      t = FakePackage.new("t", dep_list: [Dep("d", false)])
      u = FakePackage.new("u", dep_list: [Dep("t", false)])
      list = FakePackage.new("list", dep_list: [Dep("d", false)])
      list.define_singleton_method(:metapackage?) { true }
      [t, u, list].each { |p| pkgmgr.register(p) }
      old = Ver("1.0.0")
      fake_install(d, old, origin: :pinned)
      fake_install(t, against: { "d" => old })
      fake_install(u, against: { "t" => Ver("1.0.0") })
      fake_install(list, against: { "d" => old })

      w = world_now
      gone = w.of("d")
      b = Planner.breaks_of(pkgmgr, w, gone, scope)
      assert_equal({ w.of("t").first => gone }, b.direct)
      assert_equal w.of("u"), b.through
      assert_equal w.of("t") + w.of("u"), b.installs
      assert_equal [Build, Replace], b.again.map(&:class)
      assert_equal ["d", Ver("2.0.0")], [b.again[0].name, b.again[0].ver]

      # One that is not whole is built again in any case: it loses nothing.
      Whole.unsay(w.of("t").first.path)
      pkgmgr.installs_changed!
      half = world_now
      assert half.of("t").first.broken
      assert_nil Planner.breaks_of(pkgmgr, half, half.of("d"), scope)

      # Not looked for where nobody asks; and nothing at all of what
      # nobody names, or of what goes together.
      assert_nil Planner.breaks_of(pkgmgr, w, gone, scope, again: false)
                        .again
      assert_nil Planner.breaks_of(pkgmgr, w, w.of("u"), scope)
      assert_nil Planner.breaks_of(pkgmgr, w,
                                   gone + w.of("t") + w.of("u"), scope)
    end
  end

  # One build can write two installs, for two archs, and either will do for
  # who needs it: that one is broken when both go.
  def test_a_removal_that_leaves_another_install_breaks_nothing
    with_fake_tc do
      archs = [ALL_ARCHS["i386"], ALL_ARCHS["x86_64"]]
      d = FakePackage.new("d", arch_list: archs)
      d.define_singleton_method(:install_archs) { |v = nil| archs }
      t = FakePackage.new("t", dep_list: [Dep("d", false)])
      [d, t].each { |p| pkgmgr.register(p) }
      archs.each { |a| fake_install(d, at: d.at(scope.with(arch: a)).coords) }
      fake_install(t, against: { "d" => Ver("1.0.0") })

      w = world_now
      one, two = w.of("d")
      assert_nil Planner.breaks_of(pkgmgr, w, [one], scope)
      assert_nil Planner.breaks_of(pkgmgr, w, [two], scope)
      b = Planner.breaks_of(pkgmgr, w, [one, two], scope)
      assert_equal({ w.of("t").first => [one, two] }, b.direct)
    end
  end

  # All that name it can be built again, or it is not on offer: not with one
  # at a version that the tree does not know, one that is for another board,
  # or one of which nobody knows what else it was built against.
  def test_all_can_be_built_again_or_none
    old = Ver("1.0.0")
    d_and_e = [Dep("d", false), Dep("e", false)]
    tool = { on_host: true, host_tier: :portable,
             arch_list: ALL_HOST_ARCHS.values,
             board_list: ["licheerv-nano"] }
    for what, kw, now, can in [
      ["fine",            {},                    old,          true],
      ["unknown version", {},                    Ver("3.0.0"), false],
      ["another board",   tool,                  old,          false],
      ["no record",       { dep_list: d_and_e }, old,          false],
    ] do
      reset_pkgmgr!
      with_fake_tc do
        d = moved_on("d")
        e = moved_on("e")
        t = FakePackage.new("t", dep_list: [Dep("d", false)])
        x = FakePackage.new(kw[:on_host] ? "host_x" : "x",
                            **{ dep_list: [Dep("d", false)] }, **kw)
        x.define_singleton_method(:default_ver) { now }
        [t, x].each { |p| pkgmgr.register(p) }
        fake_install(d, old, origin: :pinned)
        [old, Ver("2.0.0")].each { |v| fake_install(e, v, origin: :pinned) }
        [t, x].each { |p| fake_install(p, old, against: { "d" => old }) }
        w = world_now
        b = Planner.breaks_of(pkgmgr, w, w.of("d"), scope)
        assert_equal [t, x].map(&:name).sort,
                     b.direct.keys.map(&:pkgname).sort, what
        assert_equal can, !b.again.nil?, what
      end
    end
  end

  # ...and nobody has to put back what only that one was built against.
  def test_what_an_install_that_is_not_judged_needs_is_not_missing
    with_fake_tc do
      dep = FakePackage.new("dep")
      t = moved_on("t", dep_list: [Dep("dep", false)])
      pkgmgr.register(dep)
      fake_install(t, Ver("1.0.0"), origin: :pinned)
      assert_equal [0, []], Planner.check_updates(pkgmgr, judged, [scope])
      fake_install(t)
      assert_equal [2, ["NEEDS_INSTALL dep"]],
                   Planner.check_updates(pkgmgr, judged, [scope])
    end
  end

  # A judged world carries each install's record; stale is what does
  # not read :ok, dependencies first.
  def test_stale_installs_read_the_judged_world_dependencies_first
    with_fake_tc do
      a, b, c = chain
      fake_install(c, record: :changed)
      fake_install(b)
      fake_install(a, record: :broken)
      w = judged
      assert_equal %i[changed ok broken],
                   %w[c b a].map { |n| w.of(n).first.record }
      stale = Planner.stale_installs(pkgmgr, w, scope)
      assert_equal %w[c a], stale.map { |p, _| p.name }
      rc, lines = Planner.check_updates(pkgmgr, w, [scope])
      assert_equal 2, rc
      assert_equal ["NEEDS_REBUILD a c"], lines
    end
  end

  # A package an installed one was built against and that is gone --
  # a stack's compiler removed with its distro env -- is reported as
  # NEEDS_INSTALL: a tree with an install nothing can build with is
  # not up to date, though every record in it reads :ok.
  def test_a_missing_dependency_is_reported_as_needing_install
    with_fake_tc do
      a, b, _ = chain
      fake_install(a)
      fake_install(b)
      rc, lines = Planner.check_updates(pkgmgr, judged, [scope])
      assert_equal 2, rc
      assert_equal ["NEEDS_INSTALL c"], lines
      assert_equal ["c"], Planner.missing_dependencies(pkgmgr, judged, scope)
    end
  end

  # A cross compiler offers more than one GCC and every one is in use
  # at once: an install of the one that is not the default -- the
  # default of a GCC_TC_VER=12.4.0 invocation, seen from a 13.3.0 one
  # -- is not behind. One at a version no longer offered is.
  def test_a_cross_compiler_at_an_offered_version_is_not_behind
    with_fake_tc do
      cc = FakePackage.new("gcc-i386-musl", on_host: true, is_compiler: true,
                           host_tier: :portable,
                           arch_list: ALL_HOST_ARCHS.values,
                           target_arch: ALL_ARCHS["i386"],
                           versions: ["1.0.0", "2.0.0"])
      pkgmgr.register(cc)
      fake_install(cc, Ver("1.0.0"))
      fake_install(cc, Ver("2.0.0"))
      assert_equal [0, []], Planner.check_updates(pkgmgr, judged, [scope])
      assert_empty Planner.upgradable(pkgmgr, judged, scope)

      # One asked for by name at a version no longer offered is the
      # user's, and left alone; the same version installed as a
      # default is behind, until the default one is there.
      gone = fake_install(cc, Ver("1.0.0"))
      FileUtils.rm_rf(gone)
      fake_install(cc, Ver("0.9.0"), origin: :pinned)
      assert_equal [0, []], Planner.check_updates(pkgmgr, judged, [scope])
      fake_install(cc, Ver("0.8.0"), record: :changed)
      assert_equal [2, ["NEEDS_UPGRADE gcc-i386-musl"]],
                   Planner.check_updates(pkgmgr, judged, [scope])
      fake_install(cc, Ver("1.0.0"))
      assert_equal [0, []], Planner.check_updates(pkgmgr, judged, [scope])
    end
  end

  # What is behind is decided at THESE coordinates: an old default
  # install of the same package for another arch is that arch's to
  # upgrade, and says nothing about this one.
  def test_an_old_install_at_other_coordinates_is_not_this_scope_s_upgrade
    with_fake_tc do
      t = FakePackage.new("t", versions: ["1.0.0", "2.0.0"])
      pkgmgr.register(t)
      fake_install(t, Ver("1.0.0"))
      fake_install(t, Ver("0.9.0"), at: t.at(scope.with(arch: RV)).coords)
      refute bound(t).needs_upgrade?
      assert_equal [0, []], Planner.check_updates(pkgmgr, judged, [scope])
      assert t.at(scope.with(arch: RV), world: judged).needs_upgrade?
    end
  end

  # A compiler that declares no choice offers any version: an install
  # of it is never behind for being at one.
  def test_a_compiler_declaring_no_versions_is_never_behind
    with_fake_tc do
      cc = FakePackage.new("gcc-i386-musl", on_host: true, is_compiler: true,
                           host_tier: :portable,
                           arch_list: ALL_HOST_ARCHS.values,
                           target_arch: ALL_ARCHS["i386"])
      pkgmgr.register(cc)
      fake_install(cc, Ver("7.7.7"))
      assert_equal [0, []], Planner.check_updates(pkgmgr, judged, [scope])
    end
  end

  # ...for the installs of the target. One for another arch reports what
  # it misses when that arch is asked about; one at a board its package
  # no longer builds for (the board was dropped from board_list) is
  # nobody's to complete, and is left out.
  def test_a_missing_dependency_is_reported_for_the_target_that_misses_it
    with_fake_tc do
      d = FakePackage.new("d", arch_list: [RV])
      u = FakePackage.new("u", arch_list: [RV], dep_list: [Dep("d", false)])
      [d, u].each { |p| pkgmgr.register(p) }
      rv = scope.with(arch: RV)
      fake_install(u, at: u.at(rv).coords)

      assert_equal [], Planner.missing_dependencies(pkgmgr, judged, scope)
      assert_equal ["d"], Planner.missing_dependencies(pkgmgr, judged, rv)
      assert_equal [0, []], Planner.check_updates(pkgmgr, judged, [scope])
      assert_equal [2, ["NEEDS_INSTALL d"]],
                   Planner.check_updates(pkgmgr, judged, [scope, rv])

      u.instance_variable_set(:@board_list, ["licheerv-nano"])
      assert_equal [], Planner.missing_dependencies(pkgmgr, judged, rv)
      assert_equal [0, []], Planner.check_updates(pkgmgr, judged, [scope, rv])
    end
  end

  # -a and -b, as targets: every board of an arch, every arch, an arch
  # that has no board and a stack that is the invocation's in all.
  def test_the_targets_a_request_is_about
    with_fake_tc do
      sc = scope.with(stack: Ver("8.8.8"))
      of = ->(**kw) {
        ts = Planner.targets_of(req(:rebuild, **kw), sc)
        assert_equal [Ver("8.8.8")], ts.map(&:stack).uniq
        ts.map(&:target)
      }
      nano, virt = "riscv64/licheerv-nano", "riscv64/qemu-virt"
      assert_equal ["i386/pc"], of.()
      assert_equal ["i386/pc"], of.(board: :all)
      assert_equal [virt], of.(arch: RV)
      assert_equal [nano], of.(arch: RV, board: "licheerv-nano")
      assert_equal [virt, nano], of.(arch: RV, board: :all)
      assert_equal ["aarch64"], of.(arch: ALL_ARCHS["aarch64"], board: :all)
      assert_equal ["i386/pc", "x86_64/pc", virt, nano, "aarch64"],
                   of.(arch: :all)
      # The shell's BOARD, where the arch is the shell's.
      sc = Scope.new(**sc.to_h, arch: RV, board: "licheerv-nano", env_arch: RV,
                     env_board: "licheerv-nano")
      assert_equal [nano], of.()
    end
  end

  # gnuefi, the one package an install of which is for two archs: i386's
  # needs both, x86_64's its own.
  def test_the_gnuefi_of_x86_64_is_of_i386_too
    with_fake_tc do
      gnuefi = REAL_PACKAGES.find { |p| p.name == "gnuefi" }
      src = REAL_PACKAGES.find { |p| p.name == "gnuefi_src" }
      [src, gnuefi].each { |p| pkgmgr.register(p) }
      x64 = scope.with(arch: ALL_ARCHS["x86_64"])
      fake_install(src)
      fake_install(gnuefi)
      fake_install(gnuefi, at: gnuefi.at(x64).coords, record: :changed)
      stale = ->(sc) { Planner.stale_installs(pkgmgr, judged, sc)
                              .map { |_, i| i.coords.machine } }
      assert_equal ["tilck-x86_64"], stale.(scope)
      assert_equal ["tilck-x86_64"], stale.(x64)
      assert_empty stale.(scope.with(arch: RV))

      fake_install(gnuefi, record: :changed)
      assert_equal ["tilck-x86_64"], stale.(x64)
      assert_equal 2, stale.(scope).length
    end
  end

  def test_an_unjudged_world_is_refused_not_misread
    with_fake_tc do
      _, _, c = chain
      fake_install(c)
      assert_raises(ArgumentError) {
        Planner.stale_installs(pkgmgr, world_now, scope)
      }
    end
  end

  # --rebuild replaces each stale install where it is, as it was asked
  # for, after any dependency the recipe has grown since.
  def test_rebuild_replaces_in_place_after_the_grown_dependency
    with_fake_tc do
      grown = FakePackage.new("grown")
      t = FakePackage.new("t")
      [grown, t].each { |p| pkgmgr.register(p) }
      fake_install(t, record: :changed, origin: :pinned, mark: :auto)
      t.define_singleton_method(:dep_list) { [Dep("grown", false)] }

      p = Planner.plan_rebuild(pkgmgr, judged, [scope])
      assert_equal %w[grown], p.actions.grep(Build).map(&:name)
      r = p.replaces.first
      assert_equal "t", r.install.pkgname
      assert_equal [Ver("1.0.0"), :pinned, :auto],
                   [r.build.ver, r.build.origin, r.build.mark]
      assert_match(/Installs to rebuild/, p.notes.join("\n"))
      assert_equal p.actions.last, r, "the replace comes after the grown dep"
    end
  end

  # What an install was built against comes with the world, and no plan reads
  # it from the tree: here there is none any more.
  def test_a_plan_reads_nothing_from_the_tree
    with_fake_tc do
      d = two_versions("host_d", **HOST)
      u = FakePackage.new("host_u", **HOST, dep_list: [Dep("host_d", true)])
      pkgmgr.register(u)
      fake_install(d, Ver("1.0.0"))
      fake_install(d, Ver("2.0.0"))
      dir = fake_install(u, record: :changed)
      InstallRecord.remark_against(dir, { "host_d" => Ver("1.0.0") })
      pkgmgr.installs_changed!
      w = judged
      assert_equal({ "host_d" => Ver("1.0.0") }, w.of("host_u").first.against)
      Dir.children(TC).each { |f| FileUtils.rm_rf(TC / f) }
      b = Planner.plan_rebuild(pkgmgr, w, [scope]).builds.first
      assert_equal({ "host_d" => Ver("1.0.0") }, b.against)
    end
  end

  def test_rebuild_refuses_an_install_whose_deps_cannot_be_known
    with_fake_tc do
      d = two_versions("host_d", **HOST)
      u = FakePackage.new("host_u", **HOST, dep_list: [Dep("host_d", true)])
      pkgmgr.register(u)
      fake_install(d, Ver("1.0.0"))
      fake_install(d, Ver("2.0.0"))
      fake_install(u, record: :changed)      # a fake install has no record
      r = Planner.plan_rebuild(pkgmgr, judged, [scope])
      assert_kind_of Refusal, r
      assert_match(/host_u:1.0.0 has no record of which host_d/, r.message)
    end
  end

  # The host stack that -H names: --rebuild and the check leave the others'
  # installs out, and what is in no stack in.
  def test_the_questions_about_one_host_stack
    with_fake_tc do
      dep, lib = %w[host_dep host_lib].map { |n|
        FakePackage.new(n, on_host: true, host_tier: :stack,
                        arch_list: ALL_HOST_ARCHS.values)
      }
      tool = FakePackage.new("host_tool", **HOST)
      [dep, lib, tool].each { |p| pkgmgr.register(p) }
      a, b = Ver("7.7.7"), Ver("8.8.8")
      at = ->(v) { lib.at(scope.with(stack: v)).coords }
      [a, b].each { |v| fake_install(lib, at: at.(v), record: :changed) }
      fake_install(tool, record: :changed)

      ask = ->(mode, v) {
        Planner.step(pkgmgr, judged, req(mode, stack: v), scope)
      }
      built = ->(v) {
        ask.(:rebuild, v).acts.flat_map { |x| x.plan.replaces }
                         .map { |r| [r.install.pkgname, r.install.coords] }
      }
      none = ["host_tool", tool.at(scope).coords]
      assert_equal [["host_lib", at.(a)], none].to_set, built.(a).to_set
      assert_equal [["host_lib", at.(b)], none].to_set, built.(b).to_set
      assert_equal 3, built.(nil).length
      assert_equal ["NEEDS_REBUILD host_lib host_tool"],
                   ask.(:check_updates, b).notes

      # What an install of the stack was built with, and is gone.
      fake_install(tool)
      fake_install(lib, at: at.(b))
      lib.define_singleton_method(:dep_list) { [Dep("host_dep", true)] }
      fake_install(dep, at: at.(b))
      assert_equal [], ask.(:check_updates, b).notes
      assert_equal ["NEEDS_REBUILD host_lib", "NEEDS_INSTALL host_dep"],
                   ask.(:check_updates, a).notes
      assert_match(%r{Every install for i386/pc and the gcc-8.8.8 stack was},
                   ask.(:rebuild, b).acts.first.plan.notes.first)
    end
  end

  # What a build of Tilck uses: the check, --rebuild and --upgrade leave the
  # other packages of the host out, and take the rest as without it.
  def test_the_questions_about_what_a_build_uses
    with_fake_tc do
      used = two_versions("host_used", needed_by_tilck: true, **HOST)
      other = two_versions("host_other",
                           dep_list: [Dep("host_dep", true)], **HOST)
      dep = FakePackage.new("host_dep", **HOST)
      t = FakePackage.new("t")
      [dep, t].each { |p| pkgmgr.register(p) }
      ask = ->(mode, needed = true) {
        Planner.step(pkgmgr, judged, req(mode, needed: needed), scope)
      }
      built = ->(*a) {
        ask.(*a).plans.flat_map(&:builds).map { |b| [b.name, b.ver.to_s] }
      }

      [used, other, t].each { |p| fake_install(p, record: :changed) }
      assert_equal ["NEEDS_REBUILD host_other host_used t",
                    "NEEDS_INSTALL host_dep"],
                   ask.(:check_updates, false).notes
      assert_equal [2, ["NEEDS_REBUILD host_used t"]],
                   ask.(:check_updates).then { |o| [o.rc, o.notes] }
      assert_equal [%w[host_used 2.0.0], %w[t 1.0.0]], built.(:rebuild).sort
      assert_equal 4, built.(:rebuild, false).length

      [used, t].each { |p| fake_install(p) }
      assert_equal [0, []], ask.(:check_updates).then { |o| [o.rc, o.notes] }
      assert_equal ["Every install for i386/pc that a build of Tilck uses " \
                    "was built from the sources we have"],
                   ask.(:rebuild).plans.flat_map(&:notes)
      assert_empty built.(:rebuild)

      # The dependency that is gone, of an install that a build does use.
      fake_install(t, against: { "host_dep" => Ver("1.0.0") })
      assert_equal ["NEEDS_REBUILD host_other", "NEEDS_INSTALL host_dep"],
                   ask.(:check_updates, false).notes
      assert_equal [], ask.(:check_updates).notes
    end
  end

  def test_an_upgrade_of_what_a_build_uses
    with_fake_tc do
      used = two_versions("host_used", needed_by_tilck: true, **HOST)
      other = two_versions("host_other", **HOST)
      [used, other].each { |p| fake_install(p, Ver("1.0.0")) }
      ask = ->(mode, needed) {
        Planner.step(pkgmgr, judged, req(mode, needed: needed), scope)
      }
      built = ->(needed) {
        ask.(:upgrade, needed).plans.flat_map(&:builds).map(&:name)
      }
      assert_equal ["NEEDS_UPGRADE host_used"],
                   ask.(:check_updates, true).notes
      assert_equal [%w[host_used], %w[host_other host_used]],
                   [built.(true), built.(false).sort]
      fake_install(used)
      assert_equal ["All packages installed for i386/pc that a build of " \
                    "Tilck uses are up to date"], ask.(:upgrade, true).notes
      assert_equal %w[host_other], built.(false)
    end
  end

  # An install at a board the package no longer builds for is no
  # target's: nobody can rebuild it, and the check does not ask to, not
  # even about that board.
  def test_an_install_its_package_cannot_build_is_nobody_s_to_rebuild
    with_fake_tc do
      with_context(ARCH: RV, BOARD: "qemu-virt") do   # inside: the fake
        t = FakePackage.new("t", arch_list: [RV])     # tc sets ARCH too
        pkgmgr.register(t)
        nano = scope.with(arch: RV, board: "licheerv-nano")
        fake_install(t, at: t.at(nano).coords, record: :changed)
        both = [scope, nano]
        assert_equal 1, Planner.plan_rebuild(pkgmgr, judged, both).actions.length

        t.instance_variable_set(:@board_list, ["qemu-virt"])  # dropped
        p = Planner.plan_rebuild(pkgmgr, judged, both)
        assert_empty p.actions
        assert_equal ["Every install for riscv64/qemu-virt, " \
                      "riscv64/licheerv-nano was built from the sources " \
                      "we have"], p.notes
        assert_equal [0, []], Planner.check_updates(pkgmgr, judged, both)
      end
    end
  end

  # A host tool for one board is built for that board, whichever targets
  # are asked about before it; and one two targets share, once.
  def test_rebuild_builds_a_host_tool_for_the_board_that_has_it
    with_fake_tc do
      nano = scope.with(arch: RV, board: "licheerv-nano")
      tool = FakePackage.new("host_nano", **HOST,
                             board_list: ["licheerv-nano"])
      any = FakePackage.new("host_any", **HOST)
      [tool, any].each { |p| pkgmgr.register(p) }
      [tool, any].each { |p| fake_install(p, record: :changed) }
      p = Planner.plan_rebuild(pkgmgr, judged, [scope, nano])
      assert_equal [["host_any", "i386/pc"],
                    ["host_nano", "riscv64/licheerv-nano"]],
                   p.replaces.map { |r| [r.build.name, r.build.scope.target] }
    end
  end

  # A grown dependency two stale installs share is built once.
  def test_rebuild_builds_a_shared_grown_dependency_once
    with_fake_tc do
      grown = FakePackage.new("grown")
      a = FakePackage.new("a")
      b = FakePackage.new("b")
      [grown, a, b].each { |p| pkgmgr.register(p) }
      [a, b].each { |p| fake_install(p, record: :changed) }
      [a, b].each { |p|
        p.define_singleton_method(:dep_list) { [Dep("grown", false)] }
      }
      p = Planner.plan_rebuild(pkgmgr, judged, [scope])
      assert_equal ["grown"], p.actions.grep(Build).map(&:name)
      assert_equal %w[a b], p.replaces.map { |r| r.install.pkgname }.sort
    end
  end

  # An install recorded against one version of a dependency that its
  # recipe now pins to another cannot be planned: a conflict, refused.
  def test_rebuild_refuses_a_record_that_conflicts_with_the_recipe
    with_fake_tc do
      d = two_versions("host_d", **HOST)
      u = FakePackage.new("host_u", **HOST,
                          dep_list: [Dep("host_d", true, ver: Ver("2.0.0"))])
      pkgmgr.register(u)
      fake_install(d, Ver("1.0.0"))
      inst = fake_install(u, record: :changed)
      InstallRecord.remark_against(inst, { "host_d" => Ver("1.0.0") })
      r = Planner.plan_rebuild(pkgmgr, judged, [scope])
      assert_kind_of Refusal, r
      assert_match(/Version conflict/, r.message)
    end
  end

  # A stale install is rebuilt WHERE IT IS -- at its own stack -- even
  # when the compiler of that stack is gone and the request resolves
  # to another one: the install was there before, and nothing already
  # there moves. Found by the exhaustive lane (stack/124/2/51): the
  # request's stack was taken for the install's, which built a second
  # copy at the wrong stack, as pinned, and took the old one away.
  def test_rebuild_keeps_an_install_at_its_own_stack
    with_fake_tc do
      gcc = FakePackage.new("host_gcc", **HOST)
      gcc.define_singleton_method(:installable_versions) {
        [Ver("7.7.7"), Ver("8.8.8")]
      }
      gcc.define_singleton_method(:default_ver) { scope.stack }
      s = FakePackage.new("host_s", on_host: true, host_tier: :stack,
                          arch_list: ALL_HOST_ARCHS.values,
                          dep_list: [Dep("host_gcc", true)])
      [gcc, s].each { |p| pkgmgr.register(p) }
      pkgmgr.default_stack = Ver("7.7.7")
      fake_install(gcc)
      fake_install(s, at: pkgmgr.stack_coords(Ver("8.8.8")),
                   record: :changed, mark: :auto)

      p = Planner.plan_rebuild(pkgmgr, judged, [scope])
      assert_equal [Replace], p.actions.map(&:class)
      b = p.replaces.first.build
      assert_equal Ver("8.8.8"), b.scope.stack
      assert_equal [:default, :auto], [b.origin, b.mark]
    end
  end

  # ...and a dependency it has no record of, none of which is
  # installed, is taken at the REQUEST's default -- the stack in
  # effect for the stack compiler -- not at the install's: the
  # install's coordinates name a compiler nothing here can put back.
  # The model says the same (stack/7/0/51).
  def test_rebuild_takes_an_unrecorded_dependency_at_the_request_default
    with_fake_tc do
      gcc = FakePackage.new("host_gcc", **HOST)
      gcc.define_singleton_method(:installable_versions) {
        [Ver("7.7.7"), Ver("8.8.8")]
      }
      gcc.define_singleton_method(:default_ver) { scope.stack }
      s = FakePackage.new("host_s", on_host: true, host_tier: :stack,
                          arch_list: ALL_HOST_ARCHS.values,
                          dep_list: [Dep("host_gcc", true)])
      [gcc, s].each { |p| pkgmgr.register(p) }
      pkgmgr.default_stack = Ver("7.7.7")
      fake_install(s, at: pkgmgr.stack_coords(Ver("8.8.8")),
                   record: :changed)

      p = Planner.plan_rebuild(pkgmgr, judged, [scope])
      assert_equal [Build, Replace], p.actions.map(&:class)
      assert_equal ["host_gcc", Ver("7.7.7")],
                   [p.actions.first.name, p.actions.first.ver]
      assert_equal Ver("8.8.8"), p.replaces.first.build.scope.stack
      assert_equal %w[host_gcc host_s], p.builds.map(&:name),
                   "what is replaced is built too"
    end
  end

  def test_installable_tags_defaults_and_the_rest
    with_fake_tc do
      d = FakePackage.new("dflt", default: true, dep_list: [Dep("lib", false)])
      lib = FakePackage.new("lib")
      opt = FakePackage.new("opt")
      [d, lib, opt].each { |p| pkgmgr.register(p) }
      list = Planner.installable(pkgmgr, scope)
      assert_equal [["lib", "default"], ["dflt", "default"],
                    ["opt", "optional"]], list
    end
  end

  # --- one request, and the world it leaves ----------------------------------

  def req(mode, targets = [], **kw)
    return Request.make(mode, targets: targets, **kw)
  end

  # `-a ALL` plans each arch from the world the arch before it leaves:
  # a noarch dependency is built under the first arch and found there
  # by the second.
  def test_step_threads_the_world_through_every_arch
    with_fake_tc do
      n = FakePackage.new("n", arch_list: nil)
      t = FakePackage.new("t", dep_list: [Dep("n", false)])
      [n, t].each { |p| pkgmgr.register(p) }

      out = Planner.step(pkgmgr, world_now, req(:install, [["t", nil]],
                                                arch: :all), scope)
      assert_equal 0, out.rc
      assert_equal ALL_ARCHS.values, out.acts.map(&:arch)
      builds = out.acts.map { |a| a.plan.builds.map(&:name) }
      assert_equal %w[n t], builds.first
      assert_equal %w[t], builds.last, "n was built under the first arch"
      assert_equal ALL_ARCHS.length + 1, out.world.installs.length
    end
  end

  # --- ALL and the host world --------------------------------------------

  # The host world, in small: a root (as host_qemu is) and what only it
  # needs, beside a target package and a host tool the target needs.
  def world_pkgs
    t = FakePackage.new("t", dep_list: [Dep("host_tool", true)])
    tool = FakePackage.new("host_tool", on_host: true, host_tier: :portable,
                           arch_list: ALL_HOST_ARCHS.values)
    only = FakePackage.new("host_only", on_host: true, host_tier: :portable,
                           arch_list: ALL_HOST_ARCHS.values)
    root = FakePackage.new("host_q", on_host: true, host_tier: :portable,
                           arch_list: ALL_HOST_ARCHS.values,
                           world_root: true,
                           dep_list: [Dep("host_only", true)])
    [t, tool, only, root].each { |p| pkgmgr.register(p) }
    assert_equal %w[host_only host_q].to_set, pkgmgr.host_world_names.to_set
  end

  # -s ALL is Tilck's packages and the host tools they need, and none
  # of the world; with --with-host-packages the world's root comes at
  # its default and brings what it needs. The flag alone, with a name,
  # is refused.
  def test_all_stops_at_the_host_world_unless_asked
    with_fake_tc do
      world_pkgs
      out = Planner.step(pkgmgr, world_now, req(:install, [[:all, nil]]),
                         scope)
      assert_equal 0, out.rc
      assert_equal %w[host_tool t], out.world.installs.map(&:pkgname).sort

      out = Planner.step(pkgmgr, world_now,
                         req(:install, [[:all, nil]], host_packages: true),
                         scope)
      assert_equal 0, out.rc
      assert_equal %w[host_only host_q host_tool t],
                   out.world.installs.map(&:pkgname).sort

      out = Planner.step(pkgmgr, world_now,
                         req(:install, [["t", nil]], host_packages: true),
                         scope)
      assert_equal 1, out.rc
      assert_match(/--with-host-packages applies to ALL/, out.message)

      # ...but ALL among other names is ALL.
      out = Planner.step(pkgmgr, world_now,
                         req(:install, [["t", nil], [:all, nil]],
                             host_packages: true), scope)
      assert_equal 0, out.rc
    end
  end

  # The world's roots come at their default version only: ALL:ALL
  # asks every version of Tilck's packages, and still one QEMU.
  def test_the_host_world_s_roots_come_at_their_default_only
    with_fake_tc do
      t = FakePackage.new("t", versions: ["1.0.0", "2.0.0"])
      root = FakePackage.new("host_q", on_host: true, host_tier: :portable,
                             arch_list: ALL_HOST_ARCHS.values,
                             world_root: true, versions: ["1.0.0", "2.0.0"])
      [t, root].each { |p| pkgmgr.register(p) }
      out = Planner.step(pkgmgr, world_now,
                         req(:install, [[:all, :all]], host_packages: true),
                         scope)
      assert_equal 0, out.rc
      got = out.world.installs.map { |i| [i.pkgname, i.ver.to_s] }.sort
      assert_equal [["host_q", "1.0.0"], ["t", "1.0.0"], ["t", "2.0.0"]], got
    end
  end

  # -u ALL spares the world as -s ALL leaves it alone; with the flag
  # it takes every install of it; --clean takes everything regardless.
  def test_u_all_spares_the_host_world_unless_asked
    with_fake_tc do
      world_pkgs
      full = Planner.step(pkgmgr, world_now,
                          req(:install, [[:all, nil]], host_packages: true),
                          scope).world
      assert_equal 4, full.installs.length

      out = Planner.step(pkgmgr, full, req(:uninstall, [[:all, nil]]), scope)
      assert_equal %w[host_only host_q], out.world.installs.map(&:pkgname).sort

      out = Planner.step(pkgmgr, full,
                         req(:uninstall, [[:all, nil]], host_packages: true),
                         scope)
      assert_empty out.world.installs

      out = Planner.step(pkgmgr, full, req(:mark_auto, [[:all, nil]]), scope)
      marked = out.acts.flat_map { |a| a.plan.actions.map { |m| m.install.pkgname } }
      assert_equal %w[host_tool t], marked.sort

      out = Planner.step(pkgmgr, full, req(:clean), scope)
      assert_empty out.world.installs
    end
  end

  # ...and an arch that cannot build a root is skipped and said, the
  # others still installed.
  def test_step_skips_an_arch_a_root_does_not_build_for
    with_fake_tc do
      pkgmgr.register(FakePackage.new("rv", arch_list: [RV]))
      out = Planner.step(pkgmgr, world_now, req(:install, [["rv", nil]],
                                                arch: :all), scope)
      assert_equal 0, out.rc
      skipped = out.acts.select { |a| a.plan.nil? }
      assert_equal ALL_ARCHS.length - 1, skipped.length
      assert_match(/Skipping rv: not supported on arch i386/,
                   skipped.first.notes.join)
      assert_equal 1, out.world.installs.length
    end
  end

  # A dry run plans and leaves the world as it was.
  def test_a_dry_step_leaves_the_world_as_it_was
    with_fake_tc do
      t = FakePackage.new("t")
      pkgmgr.register(t)
      before = world_now
      out = Planner.step(pkgmgr, before, req(:install, [["t", nil]],
                                             dry: true), scope)
      assert_equal 0, out.rc
      assert_equal %w[t], out.plans.first.builds.map(&:name)
      assert_equal before, out.world
    end
  end

  # What is refused, and how: an unknown name, a version the package
  # does not offer, a package the arch does not build, a short name
  # that is ambiguous. Nothing is planned.
  def test_step_refuses_at_the_door
    with_fake_tc do
      two_versions("t")
      pkgmgr.register(FakePackage.new("rv", arch_list: [RV]))
      pkgmgr.register(FakePackage.new("aa"))
      pkgmgr.register(FakePackage.new("ab"))

      out = Planner.step(pkgmgr, world_now, req(:install, [["nope", nil]]),
                         scope)
      assert_equal [1, "Package not found: nope"], [out.rc, out.message]
      assert_empty out.acts

      out = Planner.step(pkgmgr, world_now,
                         req(:install, [["t", Ver("9.9.9")]]), scope)
      assert_equal 1, out.rc
      assert_match(/t:9.9.9 is not a version t can install\nAvailable: /,
                   out.message)

      out = Planner.step(pkgmgr, world_now, req(:install, [["rv", nil]]),
                         scope)
      assert_equal [1, "Package rv is not supported for arch i386"],
                   [out.rc, out.message]

      out = Planner.step(pkgmgr, world_now, req(:uninstall, [["a", nil]]),
                         scope)
      assert_equal 1, out.rc
      assert_match(/Ambiguous package name 'a' matches: aa, ab/, out.message)
    end
  end

  # A short name resolves, and the resolution is said.
  def test_step_says_the_name_it_matched
    with_fake_tc do
      pkgmgr.register(FakePackage.new("longname"))
      out = Planner.step(pkgmgr, world_now, req(:install, [["long", nil]]),
                         scope)
      assert_equal 0, out.rc
      assert_equal ["Matched 'long' -> 'longname'"], out.acts.first.notes
      assert_equal %w[longname], out.plans.first.builds.map(&:name)
    end
  end

  # -u takes its targets one at a time, each from the world the one
  # before leaves, and an orphan by its name.
  def test_step_uninstalls_each_target_in_turn
    with_fake_tc do
      a = FakePackage.new("a")
      b = FakePackage.new("b")
      [a, b].each { |p| pkgmgr.register(p) }
      fake_install(a)
      fake_install(b)
      orphan = FakePackage.new("gone")
      pkgmgr.register(orphan)
      fake_install(orphan)
      pkgmgr.instance_variable_get(:@packages).delete("gone")
      pkgmgr.installs_changed!

      out = Planner.step(pkgmgr, world_now,
                         req(:uninstall, [["a", nil], ["gone", nil]]), scope)
      assert_equal 0, out.rc
      assert_equal 2, out.plans.length
      assert_equal %w[b], out.world.installs.map(&:pkgname)
    end
  end

  # The default install claims the stack's members and carries the
  # upgrades beside them; --contrib appends the extras when they are
  # registered.
  def test_step_default_installs_the_stack_and_the_upgrades
    with_fake_tc do
      register_tilck_stack!
      d = FakePackage.new("dflt", default: true)
      u = two_versions("u")
      pkgmgr.register(d)
      fake_install(u, Ver("1.0.0"))
      out = Planner.step(pkgmgr, world_now, req(:default), scope)
      assert_equal 0, out.rc
      act = out.acts.first
      assert_equal %w[u], act.upgrades
      marks = act.plan.builds.to_h { |b| [b.name, b.mark] }
      assert_equal :auto, marks.fetch("dflt"), "a member is a dependency"
      assert_equal :manual, marks.fetch(pkgmgr.tilck_stacks.first.name),
                   "the stack itself is claimed"
      assert_equal :manual, marks.fetch("u"),
                   "an upgrade inherits the mark of what it replaces"
    end
  end

  # -C plans nothing: it refuses what is not configurable, and a dry
  # run says what it would do.
  def test_step_configure_refuses_and_says
    with_fake_tc do
      pkgmgr.register(FakePackage.new("t"))
      out = Planner.step(pkgmgr, world_now, req(:configure, [["t", nil]]),
                         scope)
      assert_equal [1, "Package t does not support reconfiguration"],
                   [out.rc, out.message]
      out = Planner.step(pkgmgr, world_now, req(:configure, [["x", nil]]),
                         scope)
      assert_equal "Package not found: x", out.message
    end
  end

  # The observations change nothing; --check-for-updates answers its
  # exit code and its lines.
  def test_step_observations_leave_the_world_and_check_updates_reports
    with_fake_tc do
      t = two_versions("t")
      fake_install(t, Ver("1.0.0"))
      before = judged
      for mode in %i[list installable layout context other] do
        out = Planner.step(pkgmgr, before, req(mode), scope)
        assert_equal [0, before, []], [out.rc, out.world, out.acts]
      end
      out = Planner.step(pkgmgr, before, req(:check_updates), scope)
      assert_equal [2, ["NEEDS_UPGRADE t"]], [out.rc, out.notes]
      assert_equal before, out.world
      assert_nil out.message
    end
  end

  # Plan#apply: a build's install is what the scan reads, a removal
  # takes exactly one, a mark keeps the rest of the install as it is.
  def test_apply_makes_the_installs_the_plan_describes
    with_fake_tc do
      t = FakePackage.new("t", arch_list: [I386, RV])
      pkgmgr.register(t)
      i = fake_install(t, at: t.at(scope.with(arch: I386)).coords, mark: :auto)
      before = world_now
      inst = before.installs.first
      assert_equal i, inst.path

      built = Planner.plan_install(pkgmgr, before, [["t", nil]],
                                   scope.with(arch: RV)).apply(pkgmgr, before)
      assert_equal 2, built.installs.length
      made = built.installs.find { |x| x.arch == RV }
      assert_equal [t.at(scope.with(arch: RV)).install_dir(Ver("1.0.0")),
                    true, true, :ok, Ver("13.3.0")],
                   [made.path, made.default_install, made.manual, made.record,
                    made.compiler]

      marked = Plan.new(actions: [Mark.new(install: inst, manual: true)],
                        scope: scope, bound: {}, notes: [])
                   .apply(pkgmgr, before)
      assert_equal [true, inst.path], [marked.installs.first.manual,
                                       marked.installs.first.path]

      gone = Plan.new(actions: [Remove.new(install: inst)], scope: scope,
                      bound: {}, notes: []).apply(pkgmgr, built)
      assert_equal [RV], gone.installs.map(&:arch)
    end
  end

  # A name as typed: exact wins without a word; a short name is
  # matched and said; three candidates are listed whole, four with an
  # ellipsis.
  def test_resolve_name_says_only_what_it_changed
    with_fake_tc do
      %w[t tx ty tz].each { |n| pkgmgr.register(FakePackage.new(n)) }
      assert_equal ["t", nil], Planner.resolve_name(pkgmgr, "t")
      assert_equal ["tx", "Matched 'x' -> 'tx'"],
                   Planner.resolve_name(pkgmgr, "x")
      r = Planner.resolve_name(pkgmgr, "z")
      assert_equal ["tz", "Matched 'z' -> 'tz'"], r
      pkgmgr.register(FakePackage.new("ta"))
      pkgmgr.register(FakePackage.new("tb"))
      %w[tc].each { |n| pkgmgr.register(FakePackage.new(n)) }
      r = Planner.resolve_name(pkgmgr, "t")
      assert_equal ["t", nil], r, "exact wins over every substring"
      pkgmgr.instance_variable_get(:@packages).delete("t")
      r = Planner.resolve_name(pkgmgr, "t")
      assert_kind_of Refusal, r
      assert_match(/matches: tx, ty, tz, \.\.\.\z/, r.message)
      %w[tx ty tz].each { |n|
        pkgmgr.instance_variable_get(:@packages).delete(n)
      }
      r = Planner.resolve_name(pkgmgr, "t")
      assert_match(/matches: ta, tb, tc\z/, r.message)
    end
  end

  # The words the selector is handed for -a and -c.
  def test_the_selector_is_handed_words
    r = Request.make(:uninstall, cc: :all, arch: :all)
    assert_equal ["ALL", "ALL"], [Planner.cc_word(r), Planner.arch_word(r)]
    r = Request.make(:uninstall, cc: Ver("7.7.7"), arch: RV)
    assert_equal ["7.7.7", "riscv64"],
                 [Planner.cc_word(r), Planner.arch_word(r)]
    r = Request.make(:uninstall, cc: "syscc")
    assert_equal ["syscc", nil], [Planner.cc_word(r), Planner.arch_word(r)]
    assert_nil Planner.cc_word(Request.make(:uninstall))
  end

  # --contrib appends the extras that are registered, once.
  def test_step_default_appends_the_contrib_extras_once
    with_fake_tc do
      register_tilck_stack!
      names = ->(contrib) {
        out = Planner.step(pkgmgr, world_now, req(:default, contrib: contrib),
                           scope)
        assert_equal 0, out.rc
        out.acts.first.roots
      }
      refute_includes names.call(true), "host_mconf", "not registered: skipped"
      m = two_versions("host_mconf", **HOST)
      refute_includes names.call(false), "host_mconf"
      assert_equal 1, names.call(true).count("host_mconf")
      fake_install(m, Ver("1.0.0"))
      assert_equal 1, names.call(true).count("host_mconf"),
                   "an upgrade already in the set is not appended again"
    end
  end

  # A default install or an upgrade whose plan is refused says so and
  # plans nothing.
  def test_step_default_and_upgrade_pass_a_refusal_on
    with_fake_tc do
      register_tilck_stack!
      x = two_versions("host_x", **HOST)
      a = two_versions("a", default: true,
                       dep_list: [Dep("host_x", true, ver: Ver("1.0.0"))])
      b = two_versions("b", default: true,
                       dep_list: [Dep("host_x", true, ver: Ver("2.0.0"))])
      out = Planner.step(pkgmgr, world_now, req(:default), scope)
      assert_equal 1, out.rc
      assert_match(/Version conflict/, out.message)
      assert_empty out.acts

      fake_install(a, Ver("1.0.0"))
      fake_install(b, Ver("1.0.0"))
      out = Planner.step(pkgmgr, world_now, req(:upgrade), scope)
      assert_equal 1, out.rc
      assert_match(/Version conflict/, out.message)
      assert_empty out.acts
      assert_nil x.instance_variable_get(:@nothing)
    end
  end

  # A mark of what is not a package is refused like an uninstall.
  def test_step_mark_refuses_an_unknown_name
    with_fake_tc do
      out = Planner.step(pkgmgr, world_now, req(:mark_auto, [["nope", nil]]),
                         scope)
      assert_equal [1, "Package not found: nope", []],
                   [out.rc, out.message, out.acts]
    end
  end

  # A dry -C names the version it would reconfigure: the one asked
  # for, else the default.
  def test_step_configure_dry_names_the_version
    with_fake_tc do
      t = two_versions("t")
      t.define_singleton_method(:configurable?) { true }
      out = Planner.step(pkgmgr, world_now, req(:configure, [["t", nil]],
                                                dry: true), scope)
      assert_equal 0, out.rc
      assert_nil out.acts.first.plan
      assert_equal ["t", nil], out.acts.first.roots
      assert_match(/would reconfigure t 2.0.0,/, out.notes.join)
      out = Planner.step(pkgmgr, world_now,
                         req(:configure, [["t", Ver("1.0.0")]], dry: true),
                         scope)
      assert_match(/would reconfigure t 1.0.0,/, out.notes.join)
      assert_equal ["t", Ver("1.0.0")], out.acts.first.roots
      out = Planner.step(pkgmgr, world_now, req(:configure, [["t", nil]]),
                         scope)
      assert_equal [0, []], [out.rc, out.notes]
    end
  end

  # An outcome that went through has no message.
  def test_an_outcome_that_went_through_has_no_message
    with_fake_tc do
      pkgmgr.register(FakePackage.new("t"))
      out = Planner.step(pkgmgr, world_now, req(:install, [["t", nil]]), scope)
      assert_nil out.message
      assert_nil Outcome.ok(world_now).message
    end
  end

  # --- the plan is a value of its arguments ----------------------------------

  def test_the_same_arguments_give_the_same_plan
    with_fake_tc do
      a, _, c = chain
      fake_install(c)
      w = world_now
      p1 = Planner.plan_install(pkgmgr, w, [["a", nil]], scope)
      p2 = Planner.plan_install(pkgmgr, w, [["a", nil]], scope)
      assert_equal p1, p2
      assert_equal p1.builds.map(&:name), %w[b a]
    end
  end
end
