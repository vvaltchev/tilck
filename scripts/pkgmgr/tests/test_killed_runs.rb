# SPDX-License-Identifier: BSD-2-Clause
#
# WHAT A RUN THAT IS KILLED LEAVES, AND WHAT THE NEXT ONE MAKES OF IT.
#
# Nothing is killed here. A process that is killed does nothing any more, so
# what it leaves is the tree as it is at that instant: and so the tree is
# read at every instant at which it can change, right before each call that
# makes, moves, writes or deletes a file. Each of those trees is then put in
# the place of the toolchain, and another package manager finds it.
#
# What each of them can be is the model's to say (Model.killed), and what the
# next build makes of it (Model.ends).
#

require 'find'
require_relative 'test_helper'
require_relative 'model/model'

class TestKilledRuns < Minitest::Test

  include TestHelper

  V1 = Ver("1.0.0")

  # A package of a stack that changes all that a build can change: its
  # install, the sysroot, where it has one file more than before and one
  # less, and the manifest of the stack.
  class Changing < TestHelper::FakePackage

    # `text` is what a build makes, and `stop` how it does not come to that.
    # Both are for whoever runs it, and every binding of it sees them.
    attr_reader :now

    def initialize(name = "host_x")
      @now = { text: "old", stop: nil }
      super(name, on_host: true, host_tier: :stack,
            arch_list: ALL_HOST_ARCHS.values)
    end

    def build_flags(ver = nil) = [now[:text]]

    def expected_files(ver = nil)
      return [["install/usr/lib/libx.so", false]]
    end

    def install_impl_internal(dir)
      lib = dir / "install/usr/lib"
      FileUtils.mkdir_p(lib)
      for f in ["libx.so", "only_#{now[:text]}"] do
        File.write(lib / f, now[:text])
      end
      return now[:stop] != :failed && super
    end

    def post_sysroot_check(gcc_ver = nil)
      raise Interrupt if now[:stop] == :stopped
      return now[:stop] != :refused
    end

    def stacks_defined(ver, against, compiler_at: nil)
      m = StackManifest.new(kind: :host, compiler_name: name,
                            compiler_ver: ver, compiler_at: coords(ver).to_s,
                            libc: nil, libc_ver: nil, host: now[:text])
      return [[pkgmgr.stack_coords(scope.stack), m]]
    end
  end

  # The files of these packages are not programs, for the audit to look at.
  def setup
    pkgmgr.define_singleton_method(:audit_portability) { |_p, _v| true }
  end

  # The object is the same for the tests that follow, whatever it holds.
  def teardown
    pkgmgr.singleton_class.send(:remove_method, :audit_portability)
  end

  # --- the tree at an instant -------------------------------------------------

  # The calls by which a file or a directory comes, goes or changes.
  CHANGES = %i[rename write mkdir rmdir unlink delete symlink copy_stream
               open utime chmod].freeze

  # Everything under the toolchain but for the cache and the locks in it:
  # {path => what is there}.
  def the_tree
    out = {}
    Find.find(TC.to_s) do |p|
      Find.prune if p == TC_CACHE.to_s
      next if p == TC.to_s
      out[p.delete_prefix("#{TC}/")] =
        if File.symlink?(p) then [:link, File.readlink(p)]
        elsif File.directory?(p) then :dir
        else [:file, File.binread(p)]
        end
    end
    return out
  end

  def put_the_tree(tree)
    for f in Dir.children(TC) do
      FileUtils.rm_r(TC / f) if TC / f != TC_CACHE
    end
    for rel, what in tree do
      p = TC / rel
      case what
      in :dir          then Dir.mkdir(p)
      in [:link, to]   then File.symlink(to, p)
      in [:file, text] then File.binwrite(p, text)
      end
    end
    pkgmgr.installs_changed!
  end

  # Each tree there is while the block runs, once, in the order they come.
  def trees_during
    seen = {}
    here = Thread.current
    trace = TracePoint.new(:c_call) { |tp|
      next if Thread.current != here || !CHANGES.include?(tp.method_id)
      next if ![File, Dir, IO].include?(tp.self)
      seen[the_tree] = true
    }
    trace.enable { yield }
    seen[the_tree] = true
    return seen.keys
  end

  # --- the runs ---------------------------------------------------------------

  # A stack with another package in it, and the package of the test, known.
  def with_the_stack(pkg = Changing.new)
    with_fake_tc do
      with_stubbed_externals do
        other = FakePackage.new("host_other", on_host: true, host_tier: :stack,
                                arch_list: ALL_HOST_ARCHS.values)
        [other, pkg].each { |p| pkgmgr.register(p) }
        quietly { assert Executor.run(pkgmgr, asking("host_other")) }
        yield pkg
      end
    end
  end

  def quietly(&work) = capture_output(&work)

  def world = World.of(pkgmgr.world.installs)

  def asking(name, **kw)
    return Planner.plan_install(pkgmgr, world, [[name, nil]], scope, **kw)
  end

  # A build of `pkg` whatever is there, as --rebuild plans one.
  def building(pkg)
    rest = World.of(world.installs.reject { |i| i.pkgname == pkg.name })
    plan = Planner.plan_install(pkgmgr, rest, [[pkg.name, nil]], scope)
    was = bound(pkg).future_install(V1, default_install: true, manual: true)
    return plan.with(actions: plan.actions.map { |b|
      Replace.new(install: was, build: b)
    })
  end

  # One build of `pkg` that makes `text`, and ends `how`.
  def run_one(pkg, text, how)
    pkg.now.merge!(text: text, stop: how == :accepted ? nil : how)
    pkgmgr.installs_changed!
    quietly {
      begin
        assert_equal how == :accepted, Executor.run(pkgmgr, building(pkg))
      rescue Interrupt
        assert_equal :stopped, how
      end
    }
  ensure
    pkg.now.merge!(text: "new", stop: nil)
    pkgmgr.installs_changed!
  end

  # --- what is at one place --------------------------------------------------

  def place(pkg) = bound(pkg).install_dir(V1).relative_path_from(TC).to_s

  # What is at the place of `pkg` in a tree, what is kept of it, and whether
  # one is being built, in the model's words. `old` is what the old install
  # was, {path in it => what is there}.
  def place_of(pkg, tree, old)
    here = under(tree, place(pkg))
    kept = under(tree, "staging/replaced/#{place(pkg)}")
    return Model::Place.new(
      here: if here.nil? then nil
            elsif here == old then :old
            elsif here.key?(Whole::FILE) then :new
            elsif (here.keys - InstallRecord::FILES).empty? then :held
            else :part
            end,
      kept: if kept.nil? then nil
            elsif kept == old then :old
            else :part
            end,
      staged: !under(tree, "staging/#{pkg.pkg_dirname}/#{V1}").nil?
    )
  end

  def under(tree, dir)
    return nil if !tree.key?(dir)
    return tree.select { |p, _| p.start_with?("#{dir}/") }
               .transform_keys { |p| p.delete_prefix("#{dir}/") }
  end

  # A tree but for what is under staging; and for the two things that a kill
  # leaves elsewhere and nobody reads: the temporary file of a record that
  # was being written, and the directory of a package that was removed,
  # empty.
  def installed(tree)
    return tree.reject { |p, what|
      p.start_with?("staging") || p.end_with?(".tmp") ||
        what == :dir && p.end_with?("/pkgs/x") && under(tree, p).empty?
    }
  end

  # What a run that has come to an end does not leave: what it had set aside.
  # But for a sysroot, which can be composed again, and which the next one to
  # compose it finds: there is one of a stack at most.
  def assert_nothing_is_kept(tree, why, sysroot: false)
    left = tree.keys.grep(%r{\Astaging/(replaced|removed|sysroot)/})
    left = left.grep_v(%r{/any/[^/]+(/|\z)(sysroot|\z)}) if !sysroot
    assert_empty left.reject { |p| tree[p] == :dir }, why
  end

  # --- builds ----------------------------------------------------------------

  # A BUILD THAT IS KILLED AT ANY INSTANT, in the place of an install or where
  # there was none, and the next one, however that ends. `runs`: the build on
  # a filesystem that renames what is there, and on one that does not,
  # {renames => build}. Most trees are the same in both, and what the next one
  # makes of a tree does not depend on how it came to be: so each is judged
  # once. Returns how many instants there are in each.
  def judge_every_instant(old:, runs:)
    with_the_stack do |pkg|
      run_one(pkg, "old", :accepted) if old
      before = the_tree
      was = under(before, place(pkg))
      ends = {}                 # tree => the one that its build comes to
      instants = runs.map { |renames, build|
        put_the_tree(before)
        left = trees_during { build.call(pkg) }
        after = the_tree
        left.each { |t| ends[t] ||= after }

        # What the model says that there can be, and all of it.
        assert_equal Model.killed(old: old, renames: renames)
                          .map(&:to_s).sort,
                     left.map { |t| place_of(pkg, t, was).to_s }.uniq.sort
        left.length
      }

      for tree, after in ends do
        at = place_of(pkg, tree, was)
        why = "killed with #{at}"

        # It is an install where it is whole, and is reported where it is
        # there and is not.
        put_the_tree(tree)
        assert_equal at.whole?, bound(pkg).installed?(V1), why
        assert_equal at.here && !at.whole? ? ["NEEDS_REBUILD host_x"] : [],
                     check.grep(/host_x/).reject { at.here == :old }, why
        assert_equal tree, the_tree, "#{why}: a question changed the tree"

        for how in %i[accepted failed refused stopped] do
          put_the_tree(tree)
          run_one(pkg, "new", how)
          now = the_tree
          so = "#{why}, and then #{how}"
          want = Model.ends(at, how)
          assert_equal want.to_s, place_of(pkg, now, was).to_s, so
          assert_nothing_is_kept(now, so, sysroot: how == :accepted)
          # The tree of a build that failed is of this one: nothing of the
          # one that was killed is in it.
          staged = under(now, "staging/#{pkg.pkg_dirname}/#{V1}")
          assert_equal %w[install/usr/lib/libx.so install/usr/lib/only_new],
                       staged.keys.grep(/lib\//).sort, so if staged
          next if want.here == :part
          assert_equal installed(want.here == :new ? after : before),
                       installed(now), so
        end
      end
      return instants
    end
  end

  def check
    w = pkgmgr.world.judged(pkgmgr, scope)
    return Planner.check_updates(pkgmgr, w, [scope]).last
  end

  def test_a_first_build_killed_at_any_instant
    build = ->(pkg) { run_one(pkg, "new", :accepted) }
    n, = judge_every_instant(old: false, runs: { true => build })
    assert_operator n, :>, 30
  end

  # The block, on a filesystem where what is at `path` cannot be renamed: it
  # came with the image of a container. Nothing of it is deleted while it
  # says that it is whole, in whatever order the filesystem has its files.
  def where_it_cannot_be_renamed(path)
    really = File.method(:rename)
    no = ->(from, to) {
      raise Errno::EXDEV if from.to_s == path.to_s
      really.call(from, to)
    }
    delete = Executor.method(:remove_tree)
    look = ->(dir) {
      refute Whole.said?(dir) if dir.to_s == path.to_s
      delete.call(dir)
    }
    File.stub(:rename, no) {
      Executor.stub(:remove_tree, look) { yield }
    }
  end

  # A rebuild, and one there: the old one is copied, and deleted then. Of the
  # two there is always one that is whole, and it says so.
  def test_a_rebuild_killed_at_any_instant
    build = ->(pkg) { run_one(pkg, "new", :accepted) }
    there = ->(pkg) {
      where_it_cannot_be_renamed(TC / place(pkg)) { build.call(pkg) }
    }
    renamed, copied = judge_every_instant(old: true, runs: { true => build,
                                                             false => there })
    assert_operator renamed, :>, 40
    assert_operator copied, :>, renamed
  end

  # What was being built when the run was killed is what the check and
  # --rebuild find, with the old one or without it: somebody cleaned staging.
  # It is the same install then, there for the same reasons.
  def test_a_place_that_is_held_is_built_again_as_what_it_was
    with_the_stack do |pkg|
      run_one(pkg, "old", :accepted)
      InstallRecord.remark(TC / place(pkg), false, false)
      was = under(the_tree, place(pkg))
      held = trees_during { run_one(pkg, "new", :accepted) }.find { |t|
        place_of(pkg, t, was).to_s == "held, kept: old, a tree being built"
      }
      pkg.now[:text] = "new"
      rebuild = -> {
        Planner.plan_rebuild(pkgmgr, pkgmgr.world.judged(pkgmgr, scope),
                             [scope])
      }
      # A build is one all the same where the old one is back before it: it
      # is the old one, which nobody has asked for.
      need = -> { asking("host_x", claimed: []) }
      for plan, kind in { rebuild => Replace, need => Build } do
        for tree in [held, held.reject { |p, _| p.start_with?("staging/") }] do
          put_the_tree(tree)
          planned = plan.call
          assert_equal [kind], planned.actions.map(&:class)
          quietly { assert Executor.run(pkgmgr, planned) }
          i = pkgmgr.world.of("host_x").first
          assert_equal [false, false, false],
                       [i.broken, i.default_install, i.manual]
          assert_equal "new", File.read(i.path / "install/usr/lib/libx.so")
          assert_nothing_is_kept(the_tree, "rebuilt", sysroot: true)
        end
      end
    end
  end

  # A rebuild was killed, and the package has moved on to another version
  # since. The check does not speak of what is left, which nothing here can
  # build. The old install is there still: asking for it by its version
  # brings it back, though the build that follows cannot have its source; and
  # removing it takes all of it.
  def test_what_a_killed_rebuild_left_of_a_version_that_is_gone
    with_the_stack do |pkg|
      run_one(pkg, "old", :accepted)
      was = under(the_tree, place(pkg))
      left = trees_during { run_one(pkg, "new", :accepted) }.select { |t|
        place_of(pkg, t, was).kept == :old && !place_of(pkg, t, was).whole?
      }
      pkg.define_singleton_method(:default_ver) { Ver("2.0.0") }
      assert_operator left.length, :>, 10
      for tree in left do
        put_the_tree(tree)
        assert_empty check
        pkg.now.merge!(text: "new", stop: :failed)
        plan = Planner.plan_install(pkgmgr, world, [["host_x", V1]], scope)
        quietly { refute Executor.run(pkgmgr, plan) }
        assert bound(pkg).installed?(V1)
        assert_equal was, under(the_tree, place(pkg))
        assert_nothing_is_kept(the_tree, "asked for by its version")

        # Between the two renames there is nothing at its place to remove.
        next if place_of(pkg, tree, was).here.nil?
        put_the_tree(tree)
        plan = Planner.plan_uninstall(pkgmgr, world, "host_x", scope, ver: V1)
        quietly { assert Executor.run(pkgmgr, plan) }
        assert_nil under(the_tree, place(pkg))
        assert_nil under(the_tree, "staging/replaced/#{place(pkg)}")
      end
    end
  end

  # --- one build of two installs ---------------------------------------------

  # gnuefi's shape: one build makes an install for each of two archs, right
  # where they go.
  class ForTwoArchs < TestHelper::FakePackage

    ARCHS = ALL_ARCHS.values_at("i386", "x86_64").freeze

    attr_reader :now

    def initialize
      @now = { text: "old", stop: nil }
      super("two", arch_list: ARCHS)
    end

    def expected_files(ver = nil) = [["efi.a", false]]
    def build_flags(ver = nil) = [now[:text]]
    def install_archs(ver = nil) = ARCHS

    def installed?(ver)
      return ARCHS.all? { |a| at(scope.with(arch: a)).find_install(ver) }
    end

    def install_impl(ver)
      return nil if installed?(ver)
      for a in ARCHS do
        dir = at(scope.with(arch: a)).install_dir(ver)
        InstallRecord.clear_place(dir)
        raise "#{dir} is there" if dir.exist?
        return false if a != ARCHS.first && now[:stop] == :failed
        FileUtils.mkdir_p(dir)
        File.write(dir / "efi.a", now[:text])
      end
      return true
    end
  end

  # Each of the two is settled by itself: the old one or the new one, whole,
  # after a build that fails, and the new ones after one that does not.
  def test_a_rebuild_of_two_installs_killed_at_any_instant
    with_the_stack(ForTwoArchs.new) do |two|
      run_one(two, "old", :accepted)
      left = trees_during { run_one(two, "new", :accepted) }
      now = -> {
        world.of("two").map { |i| [File.read(i.path / "efi.a"), i.broken] }
      }
      seen = left.flat_map { |tree|
        put_the_tree(tree)
        run_one(two, "new", :failed)
        assert_nothing_is_kept(the_tree, "failed", sysroot: true)
        ends = now.call

        put_the_tree(tree)
        run_one(two, "new", :accepted)
        assert_nothing_is_kept(the_tree, "accepted", sysroot: true)
        assert_equal [["new", false]] * 2, now.call

        # So does a build of what another package needs, where one of the two
        # is not whole: both are of one build.
        put_the_tree(tree)
        plan = asking("two")
        if !plan.builds.empty?
          quietly { assert Executor.run(pkgmgr, plan) }
          assert_equal [["new", false]] * 2, now.call
        end
        [ends]
      }.uniq
      old, new = %w[old new].map { |t| [t, false] }
      assert_equal [[old, old], [new, old], [new, new]].sort_by(&:to_s),
                   seen.sort_by(&:to_s)
    end
  end

  # --- a build where the install is ------------------------------------------

  # What busybox and u-boot do after the menu of -C.
  class Configured < Changing
    def configurable? = true

    def config_impl
      return rebuild_from_config("a.config") {
        File.write("install/usr/lib/libx.so", "a part")
        raise Interrupt if now[:stop] == :stopped
        next false if now[:stop] == :failed
        File.write("install/usr/lib/libx.so", "by hand")
        true
      }
    end
  end

  # -C, which ends `how`.
  def reconfigure(pkg, how)
    pkg.now[:stop] = how
    quietly {
      begin
        assert_equal how == :accepted, bound(pkg).configure
      rescue Interrupt
        assert_equal :stopped, how
      end
    }
  ensure
    pkg.now[:stop] = nil
  end

  # There is no old install to come back: it is not whole from before make
  # starts until it ends well. A run that is killed or stopped in between, or
  # a make that fails, leaves what the check reports, and the next -s builds
  # from the sources, not from what is there.
  def test_a_reconfiguration_killed_at_any_instant
    with_the_stack(Configured.new) do |pkg|
      run_one(pkg, "old", :accepted)
      File.write(TC / place(pkg) / ".config", "")
      before = the_tree
      was = under(before, place(pkg))
      left = trees_during { reconfigure(pkg, :accepted) }
      assert_equal "by hand", File.binread(TC / place(pkg) /
                                           "install/usr/lib/libx.so")
      for how in %i[failed stopped] do
        put_the_tree(before)
        reconfigure(pkg, how)
        assert_equal "part, kept: nothing", place_of(pkg, the_tree, was).to_s
        left << the_tree
      end

      places = left.map { |t| place_of(pkg, t, was) }
      assert_equal Model.killed_in_place.map(&:to_s).sort,
                   places.map(&:to_s).uniq.sort
      for tree, at in left.zip(places) do
        put_the_tree(tree)
        assert_equal at.whole?, bound(pkg).installed?(V1)
        next if at.whole?
        assert_equal ["NEEDS_REBUILD host_x"], check
        pkg.now[:text] = "new"
        quietly { assert Executor.run(pkgmgr, asking("host_x")) }
        now = the_tree
        assert_equal Model.ends(at, :accepted).to_s,
                     place_of(pkg, now, was).to_s
        assert_equal "new", now["#{place(pkg)}/install/usr/lib/libx.so"].last
        refute now.key?("#{place(pkg)}/.config")
        assert_nothing_is_kept(now, "built again", sysroot: true)
      end
    end
  end

  # --- removals --------------------------------------------------------------

  # A removal that is killed has removed or has not, and the sysroot is what
  # the installs say as soon as another run writes, one with nothing else to
  # do too. So where the install can only be deleted in its place.
  def test_a_removal_killed_at_any_instant
    for renames in [true, false] do
      reset_pkgmgr!
      with_the_stack do |pkg|
        run_one(pkg, "old", :accepted)
        was = under(the_tree, place(pkg))
        gone = Planner.plan_uninstall(pkgmgr, world, "host_x", scope)
        run = -> { quietly { assert Executor.run(pkgmgr, gone) } }
        left = trees_during {
          if renames then run.call
          else where_it_cannot_be_renamed(TC / place(pkg)) { run.call }
          end
        }
        after = the_tree
        refute_equal :dir, after[place(pkg)]

        for tree in left do
          put_the_tree(tree)
          whole = bound(pkg).installed?(V1)
          assert_equal under(tree, place(pkg)) == was, whole
          # Another run writes, and that one is of another package.
          quietly { assert Executor.run(pkgmgr, asking("host_other")) }
          sysroot = pkgmgr.stack_sysroot / "usr/lib/libx.so"
          if whole then assert sysroot.file?
          elsif !(TC / place(pkg)).exist?
            refute sysroot.symlink?, "a link into what is gone"
          end
          # ...and what is left of it can be removed.
          quietly {
            assert Executor.run(pkgmgr, Planner.plan_uninstall(
              pkgmgr, world, "host_x", scope
            ))
          }
          assert_equal installed(after), installed(the_tree)
          assert_nothing_is_kept(the_tree, "removed")
        end
      end
    end
  end

  # What a killed build set aside goes with the install that is removed: a
  # later build that fails would put back what the user has removed.
  def test_a_removal_takes_what_was_set_aside_too
    with_the_stack do |pkg|
      run_one(pkg, "old", :accepted)
      left = trees_during { run_one(pkg, "new", :accepted) }
      left = left.select { |t|
        t.key?("staging/replaced/#{place(pkg)}") && t.key?(place(pkg))
      }
      refute_empty left
      for tree in left do
        put_the_tree(tree)
        quietly {
          assert Executor.run(pkgmgr, Planner.plan_uninstall(
            pkgmgr, world, "host_x", scope
          ))
        }
        run_one(pkg, "new", :failed)
        assert_empty world.of("host_x")
        assert_nothing_is_kept(the_tree, "removed")
      end
    end
  end
end
