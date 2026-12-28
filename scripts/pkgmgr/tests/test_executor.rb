# SPDX-License-Identifier: BSD-2-Clause
#
# THE EXECUTOR, JUDGED BY THE PLAN.
#
# The only lane that touches the disk for the sake of logic. For each
# kind of action -- Build, Remove, Mark, Replace -- one plan is run on
# a fake tree, and the tree read back (World.scan, judged) must equal
# the world the plan says it leaves (Plan#apply): every install, every
# field, the path and the record included. The exhaustive lane
# compares the planner with the model on values alone; this is what
# makes those values mean the tree.
#

require 'find'
require_relative 'test_helper'
require_relative 'model/bridge'
require_relative 'stops/ctrl_c'

class TestExecutor < Minitest::Test

  include TestHelper

  I386 = ALL_ARCHS["i386"]
  RV   = ALL_ARCHS["riscv64"]

  def setup
    reset_pkgmgr!
  end

  # The tree as it is, judged: what the executor left.
  def tree = World.scan(pkgmgr.all_packages).judged(pkgmgr, scope)

  # The world a plan starts from, cut loose from the tree.
  def world_now = World.of(tree.installs)

  # Same installs (identity: name, version, coordinates, path, origin,
  # mark, ...) and the same records.
  def assert_same_world(want, got, what)
    assert_equal want.installs.to_set, got.installs.to_set,
                 "#{what}: the tree is not what the plan said"
    assert_equal Bridge.keys_of_world(want), Bridge.keys_of_world(got),
                 "#{what}: the records are not what the plan said"
  end

  def run_plan(plan)
    with_stubbed_externals { Executor.run(pkgmgr, plan) }
  end

  # A target, a noarch and a host build: each kind reads back as the
  # plan said.
  def test_a_build_leaves_the_install_the_plan_says
    with_fake_tc do
      n = FakePackage.new("n", arch_list: nil)
      h = FakePackage.new("host_h", on_host: true, host_tier: :portable,
                          arch_list: ALL_HOST_ARCHS.values)
      b = FakePackage.new("b", dep_list: [Dep("n", false),
                                          Dep("host_h", false)])
      a = FakePackage.new("a", dep_list: [Dep("b", false)])
      [a, b, n, h].each { |p| pkgmgr.register(p) }
      before = world_now
      plan = Planner.plan_install(pkgmgr, before, [["a", nil]], scope)
      assert_equal %w[a b host_h n], plan.builds.map(&:name).sort
      assert run_plan(plan)
      assert_same_world(plan.apply(pkgmgr, before), tree, "build")
      assert_equal 4, tree.installs.length
    end
  end

  # A forced build is one, whatever is there, and of a package asked for now.
  def test_a_forced_build_replaces_and_leaves_what_the_plan_says
    with_fake_tc do
      t = FakePackage.new("t")
      pkgmgr.register(t)
      for record in %i[ok broken] do
        dir = fake_install(t, mark: :auto, origin: :pinned, record: record)
        File.write(dir / "old", "")
        before = world_now
        plan = Planner.plan_install(pkgmgr, before, [["t", nil]], scope,
                                    force: true)
        assert_equal [Replace], plan.actions.map(&:class)
        assert run_plan(plan)
        assert_same_world(plan.apply(pkgmgr, before), tree, "forced build")
        refute (dir / "old").exist?
        i = tree.installs.first
        assert_equal [true, true], [i.default_install, i.manual]
      end
    end
  end

  def test_a_removal_leaves_what_the_plan_says
    with_fake_tc do
      t = FakePackage.new("t", arch_list: [I386, RV])
      pkgmgr.register(t)
      fake_install(t, at: t.at(scope.with(arch: I386)).coords)
      fake_install(t, at: t.at(scope.with(arch: RV)).coords)
      before = world_now
      plan = Planner.plan_uninstall(pkgmgr, before, "t", scope)
      assert_equal 1, plan.removes.length
      assert run_plan(plan)
      assert_same_world(plan.apply(pkgmgr, before), tree, "removal")
      assert_equal 1, tree.installs.length
    end
  end

  # --- a removal is whole --------------------------------------------------

  # t installed, with the plan that removes it and where a removal deletes.
  def with_a_removal
    with_fake_tc do
      t = FakePackage.new("t")
      pkgmgr.register(t)
      dir = fake_install(t)
      File.write(dir / "data", "x")
      plan = Planner.plan_uninstall(pkgmgr, world_now, "t", scope)
      assert_equal [Remove], plan.actions.map(&:class)
      yield dir, plan, TC_STAGING / "removed"
    end
  end

  # remove_tree, stopped by `error` in the middle of what it deletes there.
  def stopping_in(garbage, error)
    return ->(path) {
      next if !File.exist?(path)
      if path.to_s.start_with?(garbage.to_s)
        File.unlink(Dir.glob("#{path}/**/data").first)
        raise error
      end
      FileUtils.rm_r(path)
    }
  end

  # Killed while it deletes, a removal has removed: what is left is garbage
  # under staging, and the next run that writes takes it away, one with
  # nothing else to do too.
  def test_a_removal_that_is_stopped_leaves_no_part_of_an_install
    with_a_removal do |dir, plan, garbage|
      Executor.stub(:remove_tree, stopping_in(garbage, Interrupt)) {
        assert_raises(Interrupt) { run_plan(plan) }
      }
      refute dir.exist?
      assert_empty World.scan(pkgmgr.all_packages).installs
      refute_empty Dir.glob("#{garbage}/**/.install", File::FNM_DOTMATCH)

      idle = Planner.plan_uninstall(pkgmgr, World.empty, "t", scope)
      assert_empty idle.actions
      assert run_plan(idle)
      assert_empty Dir.children(TC_STAGING)
    end
  end

  # Nor is it in the way of the next removal of the same install.
  def test_a_removal_after_one_that_was_stopped
    with_a_removal do |dir, plan, garbage|
      left = garbage / dir.relative_path_from(TC)
      FileUtils.mkdir_p(left / "older")
      Executor.remove(plan.actions.first)
      refute dir.exist?
      assert_empty Dir.children(TC_STAGING)
    end
  end

  # What cannot be deleted is said, and the install is gone all the same.
  def test_a_removal_that_cannot_delete
    with_a_removal do |dir, plan, garbage|
      out = capture_output {
        Executor.stub(:remove_tree, stopping_in(garbage, Errno::EPERM)) {
          assert run_plan(plan)
        }
      }
      assert_match(/WARNING.*Could not delete all of #{garbage}/, out)
      refute dir.exist?
    end
  end

  # An install that came with the image of a container is on another layer
  # of the filesystem, and is deleted where it is.
  def test_a_removal_where_a_rename_is_refused
    with_a_removal do |dir, plan, _|
      really = File.method(:rename)
      no = ->(from, to) {
        raise Errno::EXDEV if from.to_s == dir.to_s
        really.call(from, to)
      }
      File.stub(:rename, no) { assert run_plan(plan) }
      refute dir.exist?
      refute dir.dirname.exist?, "an empty parent was left"
      assert_empty Dir.children(TC_STAGING)
    end
  end

  # One at a time, the sweep included.
  def test_a_removal_waits_for_another
    with_a_removal do |_, plan, garbage|
      waits = ->(&work) {
        held = Queue.new
        t = Thread.new {
          Lock.held(Cache.locks_dir, "removed") {
            held << true
            1000.times {
              break if $stdout.is_a?(StringIO) &&
                       $stdout.string.include?("Waiting for")
              sleep 0.01
            }
          }
        }
        held.pop
        out = capture_output(&work)
        t.join
        assert_match(/Waiting for another package manager: a removal/, out)
      }
      waits.call { Executor.remove(plan.actions.first) }
      FileUtils.mkdir_p(garbage / "x")
      waits.call { Executor.sweep_the_garbage }
      refute garbage.exist?

      # ...and with nothing to sweep, a run waits for nobody's removal.
      Lock.stub(:held, ->(*, **) { flunk "it waits" }) {
        Executor.sweep_the_garbage
      }
    end
  end

  # A removal never reaches outside the toolchain. The climb that
  # takes an install's empty parents with it would, outside the tree,
  # climb to / and take every empty directory on the way; an install
  # whose path is elsewhere is refused before anything is touched.
  def test_a_removal_outside_the_toolchain_is_refused_untouched
    with_fake_tc do
      Dir.mktmpdir do |d|
        outside = Pathname(d) / "pkgs" / "t" / "1.0.0"
        FileUtils.mkdir_p(outside)
        File.write(outside / "keep", "")
        t = FakePackage.new("t")
        pkgmgr.register(t)
        stray = InstallInfo.new("t", nil, false, ARCH, Ver("1.0.0"), outside,
                                t, false, coords: bound(t).coords)

        e = assert_raises(RuntimeError) {
          Executor.remove(Remove.new(install: stray))
        }
        assert_match(/INTERNAL ERROR.*not under the toolchain/, e.message)
        assert (outside / "keep").file?, "the stray install was touched"
        assert (Pathname(d) / "pkgs").directory?, "a parent was taken"
      end
    end
  end

  def test_a_mark_leaves_what_the_plan_says
    with_fake_tc do
      t = FakePackage.new("t")
      pkgmgr.register(t)
      fake_install(t, mark: :manual)
      before = world_now
      plan = Planner.plan_mark(pkgmgr, before, "t", false, scope)
      assert_equal 1, plan.marks.length
      assert run_plan(plan)
      assert_same_world(plan.apply(pkgmgr, before), tree, "mark")
      refute tree.installs.first.manual
    end
  end

  def test_a_replace_leaves_what_the_plan_says
    with_fake_tc do
      t = FakePackage.new("t")
      pkgmgr.register(t)
      fake_install(t, record: :changed, origin: :pinned, mark: :auto)
      before = world_now
      assert_equal [:changed], before.installs.map(&:record)
      plan = Planner.plan_rebuild(pkgmgr, before, [scope])
      assert_equal [Replace], plan.actions.map(&:class)
      assert run_plan(plan)
      assert_same_world(plan.apply(pkgmgr, before), tree, "replace")
      assert_equal [:ok], tree.installs.map(&:record)
    end
  end

  # A package that writes several installs from one build -- gnuefi
  # builds for two arches and noarch -- and installs itself whole:
  # every one of its installs gets its origin, its mark and its
  # record, and the tree reads back as the plan said, marks included.
  def test_a_build_that_writes_several_installs_records_each
    with_fake_tc do
      m = FakePackage.new("multi", arch_list: [I386, RV])
      m.define_singleton_method(:install_archs) { |ver = nil| [I386, RV] }
      m.define_singleton_method(:install_impl) { |ver|
        for a in [I386, RV] do
          FileUtils.mkdir_p(at(scope.with(arch: a)).install_dir(ver))
        end
        true
      }
      pkgmgr.register(m)
      before = world_now
      plan = Planner.plan_install(pkgmgr, before, [["multi", nil]], scope,
                                  claimed: [])
      assert_equal :auto, plan.builds.first.mark, "unclaimed: auto"
      assert run_plan(plan)
      assert_same_world(plan.apply(pkgmgr, before), tree, "multi-arch build")
      assert_equal [false, false], tree.installs.map(&:manual)
      assert_equal [:ok, :ok], tree.installs.map(&:record)
    end
  end

  # A plan with nothing in it leaves the tree alone.
  def test_an_empty_plan_leaves_the_tree_as_it_was
    with_fake_tc do
      t = FakePackage.new("t")
      pkgmgr.register(t)
      fake_install(t)
      before = world_now
      plan = Plan.new(actions: [], scope: scope, bound: {}, notes: [])
      assert run_plan(plan)
      assert_same_world(before, tree, "empty plan")
    end
  end
end

#
# A BUILD THAT FAILS LEAVES THE TREE AS IT WAS.
#
# The plan says what a run leaves when every action is done. When one is
# not, the world is what the actions before it leave: a failed install
# installs nothing, and a failed rebuild leaves the old install, with its
# files, its records and its place in the sysroot. The hard half is a build
# that is refused when it is in place already: by a check that has to look
# at it where it lives, or by the sysroot, or because its record cannot be
# written. That used to leave a refused install there, recorded as a good
# one; and, after a rebuild, with the old install moved inside of it.
#
class TestARefusedInstall < Minitest::Test

  include TestHelper
  include CtrlC

  I386 = ALL_ARCHS["i386"]
  X64  = ALL_ARCHS["x86_64"]

  # A postcondition that answers what it is told to.
  class Says < Postcondition::Base
    def initialize(&answer) = @answer = answer
    def check(pkg, dir) = @answer.call
  end

  # A library of a stack. `now` is what a build of it makes, which every
  # copy that is bound for a build shares: another text is another recipe.
  class Lib < TestHelper::FakePackage

    attr_reader :now

    def initialize(name, **kw)
      @now = { text: "first", files: ["lib#{name}.so"] }
      super(name, on_host: true, host_tier: :stack,
            arch_list: ALL_HOST_ARCHS.values, **kw)
    end

    def expected_files(ver = nil) = [["install/usr/lib/lib#{name}.so", false]]
    def build_flags(ver = nil) = [now[:text]]

    def install_impl_internal(install_dir)
      lib = install_dir / "install" / "usr" / "lib"
      FileUtils.mkdir_p(lib)
      now[:files].each { |f| File.write(lib / f, now[:text]) }
      super
    end
  end

  # The same, and it names a stack, as a compiler does.
  class Compiler < Lib
    def stacks_defined(ver, against, compiler_at: nil)
      m = StackManifest.new(kind: :host, compiler_name: name,
                            compiler_ver: ver, compiler_at: coords(ver).to_s,
                            libc: nil, libc_ver: nil, host: now[:text])
      return [[pkgmgr.stack_coords(scope.stack), m]]
    end
  end

  # gnuefi's shape: one build writes an install for each of two archs, right
  # where they go, and fails after the first when it is told to.
  class ForTwoArchs < TestHelper::FakePackage

    attr_reader :now

    def initialize(name)
      @now = { text: "first", fails: false }
      super(name, arch_list: [I386, X64])
    end

    def expected_files(ver = nil) = [["efi.a", false]]
    def build_flags(ver = nil) = [now[:text]]
    def install_archs(ver = nil) = [default_arch, X64].uniq

    def installed?(ver)
      return install_archs.all? { |a|
        at(scope.with(arch: a)).find_install(ver)
      }
    end

    def install_impl(ver)
      return nil if installed?(ver)
      install_archs.each_with_index { |a, i|
        return false if i == 1 && now[:fails]
        dir = at(scope.with(arch: a)).install_dir(ver)
        InstallRecord.clear_place(dir)
        # Not over what is there: an archive extracted onto a tree lands
        # inside of it.
        raise "#{dir} is there" if dir.exist?
        FileUtils.mkdir_p(dir)
        File.write(dir / "efi.a", now[:text])
      }
      return true
    end
  end

  # All that can refuse an install when it is in place.
  REFUSALS = {
    "a_postcondition" => ->(p) {
      p.define_singleton_method(:postconditions) { |v = nil|
        [Says.new { false }]
      }
    },
    "a_postcondition_that_raises" => ->(p) {
      p.define_singleton_method(:postconditions) { |v = nil|
        [Says.new { raise "host_x is not installed" }]
      }
    },
    "a_file_that_another_package_has" => ->(p) {
      p.now[:files] += ["libhost_other.so"]
    },
    "the_check_after_the_sysroot" => ->(p) {
      p.define_singleton_method(:post_sysroot_check) { |v = nil| false }
    },
    "the_portability_audit" => ->(_) {
      pkgmgr.define_singleton_method(:audit_portability) { |_p, _v| false }
    },
    "a_record_that_cannot_be_written" => ->(p) {
      p.define_singleton_method(:write_build_inputs) { |*| raise "disk full" }
    },
  }.freeze

  def setup
    reset_pkgmgr!
  end

  def teardown
    sc = pkgmgr.singleton_class
    sc.send(:remove_method, :audit_portability) if
      sc.method_defined?(:audit_portability, false)
  end

  # --- what is there -------------------------------------------------------

  def tree = World.scan(pkgmgr.all_packages).judged(pkgmgr, scope)

  # Every file of the toolchain with what is in it, but for the sources
  # that were fetched and what a build left under staging.
  def contents
    root = TC.to_s
    skip = [TC_CACHE.to_s, TC_STAGING.to_s]
    out = {}
    Find.find(root) do |p|
      Find.prune if skip.include?(p)
      is = if File.symlink?(p) then "-> #{File.readlink(p)}"
           elsif File.file?(p) then File.binread(p)
           else :directory
           end
      out[p.sub(root, "$TC")] = is
    end
    return out
  end

  # --- running one ---------------------------------------------------------

  def build(plan) = with_stubbed_externals { Executor.run(pkgmgr, plan) }

  def installing(name, **kw)
    world = World.of(tree.installs)
    return Planner.plan_install(pkgmgr, world, [[name, nil]], scope, **kw)
  end

  def rebuilding
    return Planner.plan_rebuild(pkgmgr, World.of(tree.installs), [scope])
  end

  # A run of `plan` that fails at its first action, which is of `name`: it
  # says what failed, and the tree is the one there was.
  def assert_changes_nothing(name, plan)
    before = tree
    was = contents
    out = capture_output { refute build(plan) }
    assert_match(/ERROR: Could not (install|rebuild): #{name}$/, out)
    assert_empty Laws.touched(was, contents), out
    assert_equal before.installs.to_set, tree.installs.to_set
    assert_equal Bridge.keys_of_world(before), Bridge.keys_of_world(tree)

    held = pkgmgr.world.installs.to_set
    assert_equal World.scan(pkgmgr.all_packages).installs.to_set, held,
                 "the package manager holds another world than there is"
    refute_match(/Installed package/, out)
    refute (TC_STAGING / "replaced").exist?, "something was left set aside"
    return out
  end

  # A stack with a package in it, and one more that is known.
  def with_a_stack(lib = Lib.new("host_lib"))
    with_fake_tc do
      other = Lib.new("host_other")
      [other, lib].each { |p| pkgmgr.register(p) }
      capture_output { assert build(installing("host_other")) }
      yield lib
    end
  end

  def install(lib) = capture_output { assert build(installing(lib.name)) }

  def in_sysroot(lib)
    return pkgmgr.stack_sysroot / "usr" / "lib" / "lib#{lib.name}.so"
  end

  REFUSALS.each do |what, arrange|

    define_method("test_nothing_is_installed_when_refused_by_#{what}") do
      with_a_stack do |lib|
        arrange.call(lib)
        plan = installing("host_lib")
        assert_equal [Build], plan.actions.map(&:class)
        assert_changes_nothing("host_lib", plan)
      end
    end

    define_method("test_the_old_install_is_back_when_refused_by_#{what}") do
      with_a_stack do |lib|
        install(lib)
        lib.now[:text] = "second"
        arrange.call(lib)
        plan = rebuilding
        assert_equal [Replace], plan.actions.map(&:class)
        assert_changes_nothing("host_lib", plan)
        assert_equal "first", File.read(in_sysroot(lib))
      end
    end
  end

  # ...and when it is not refused, it is the new one that is there.
  def test_an_accepted_rebuild_is_the_new_install
    with_a_stack do |lib|
      install(lib)
      lib.now[:text] = "second"
      plan = rebuilding
      want = plan.apply(pkgmgr, World.of(tree.installs))
      out = capture_output { assert build(plan) }
      assert_equal Bridge.keys_of_world(want), Bridge.keys_of_world(tree)
      assert_equal "second", File.read(in_sysroot(lib))
      assert_match(/Installed package host_lib/, out)
      refute_match(/is broken/, out)
      assert_empty Dir.children(TC_STAGING)
    end
  end

  # A run that is killed can put nothing back. What it leaves in place was
  # not accepted by all that could refuse it, and does not read as if it
  # was: it has only what says what it is, and why. But what can refuse it
  # finds it there, in the world it is given.
  def test_an_install_is_not_whole_until_it_is_accepted
    lib = Lib.new("host_lib", dep_list: [Dep("host_other", true)])
    with_a_stack(lib) do
      seen = []
      look = -> {
        World.scan(pkgmgr.all_packages).of("host_lib").first.then { |i|
          [i.broken, i.manual, InstallRecord.against(i.path)]
        }
      }
      lib.define_singleton_method(:post_sysroot_check) { |v = nil|
        seen << [find_install(default_ver).broken, *look.call]
        true
      }
      install(lib)
      against = { "host_other" => Ver("1.0.0") }
      assert_equal [[false, true, true, against]], seen
      assert_equal [false, true, against], look.call
      assert_equal [:ok, :ok], tree.installs.map(&:record)
    end
  end

  # ...and has that before the tree is read for it, which takes long in a
  # real one.
  def test_a_new_install_says_what_it_is_before_the_tree_is_read
    with_a_stack do |lib|
      said = []
      really = World.method(:scan)
      look = ->(*args, **kw) {
        really.call(*args, **kw).tap { |w|
          w.of("host_lib").each { |i| said << (i.path / ".install").file? }
        }
      }
      World.stub(:scan, look) { install(lib) }
      assert_equal [true], said.uniq
    end
  end

  # While it is built again, the place of an install is held by what it was
  # and why it was there. A run that is killed then leaves one that is not
  # whole, and not nothing: the check says it, and a rebuild has all that it
  # needs. A build finds none there, as before.
  def test_the_place_of_an_install_is_held_while_it_is_built_again
    lib = Lib.new("host_lib", dep_list: [Dep("host_other", true)])
    with_a_stack(lib) do
      install(lib)
      dir = bound(lib).install_dir(lib.default_ver)
      InstallRecord.remark(dir, false, false)
      record = File.read(dir / ".install")
      lib.now[:text] = "second"
      seen = nil
      lib.define_singleton_method(:install_impl_internal) { |d|
        w = World.scan(pkgmgr.all_packages)
        i = w.of("host_lib").first
        seen = [Dir.children(dir), File.read(dir / ".install"), i.broken,
                i.default_install, i.manual, InstallRecord.against(dir)]
        super(d)
      }
      capture_output { assert build(rebuilding) }
      assert_equal [[".install"], record, true, false, false,
                    { "host_other" => Ver("1.0.0") }], seen
      assert_equal %w[.build_inputs .install install], Dir.children(dir).sort
    end
  end

  # An install from before the one record has a pair, and the pair holds
  # the place as well. What has more in it than a record is no place that is
  # held, and nothing clears it.
  def test_what_holds_a_place
    with_fake_tc do
      from = TC / "from"
      at = TC / "at"
      FileUtils.mkdir_p(from / "bin")
      for f in %w[.install_origin .built_against] do File.write(from / f, f) end
      InstallRecord.hold_place(at, from: from)
      assert_equal %w[.built_against .install_origin], Dir.children(at).sort
      assert_equal ".install_origin", File.read(at / ".install_origin")

      File.write(at / "mine", "")
      InstallRecord.clear_place(at)
      assert_equal 3, Dir.children(at).length
      FileUtils.rm(at / "mine")
      InstallRecord.clear_place(at)
      refute at.exist?
      InstallRecord.clear_place(at)          # nothing is there already

      # An install with no record at all leaves its place, all the same.
      InstallRecord.hold_place(at, from: from / "bin")
      assert_empty Dir.children(at)
    end
  end

  # What was built before the one that is refused stays.
  def test_the_builds_before_the_refused_one_stay
    lib = Lib.new("host_lib", dep_list: [Dep("host_dep", true)])
    with_a_stack(lib) do
      pkgmgr.register(Lib.new("host_dep"))
      lib.define_singleton_method(:post_sysroot_check) { |v = nil| false }
      plan = installing("host_lib")
      assert_equal %w[host_dep host_lib], plan.builds.map(&:name)
      done = plan.with(actions: plan.actions.take(1))
      want = done.apply(pkgmgr, World.of(tree.installs))

      capture_output { refute build(plan) }
      assert_equal want.installs.to_set, tree.installs.to_set
      assert_equal ["libhost_dep.so", "libhost_other.so"],
                   Dir.children(in_sysroot(lib).dirname).sort
    end
  end

  # The first install of a stack: refused, there is no stack.
  def test_a_stack_whose_first_install_is_refused_is_not_there
    with_fake_tc do
      lib = Lib.new("host_lib")
      pkgmgr.register(lib)
      lib.define_singleton_method(:post_sysroot_check) { |v = nil| false }
      assert_changes_nothing("host_lib", installing("host_lib"))
      assert_empty pkgmgr.host_stacks
    end
  end

  # The version file names a new version, and the sysroot is a view over the
  # versions it names: composed again without the refused one, it would have
  # neither, and nothing in the stack would start.
  def test_a_refused_upgrade_leaves_the_old_version_in_the_sysroot
    with_a_stack do |lib|
      install(lib)
      lib.define_singleton_method(:default_ver) { Ver("2.0.0") }
      lib.define_singleton_method(:post_sysroot_check) { |v = nil| false }
      plan = Planner.plan_upgrade(pkgmgr, World.of(tree.installs), scope)
      assert_equal [Ver("2.0.0")], plan.builds.map(&:ver)
      assert_changes_nothing("host_lib", plan)
      assert_equal "first", File.read(in_sysroot(lib))
    end
  end

  # Forced, a build is one more that has an old install to put back. It once
  # took it away first, and left none.
  def test_a_forced_install_that_is_refused_leaves_the_old_one
    with_a_stack do |lib|
      install(lib)
      lib.now[:text] = "second"
      lib.define_singleton_method(:post_sysroot_check) { |v = nil| false }
      plan = installing("host_lib", force: true)
      assert_equal [Replace], plan.actions.map(&:class)
      assert_changes_nothing("host_lib", plan)
      assert_equal "first", File.read(in_sysroot(lib))
    end
  end

  # What a compiler says of the stack it names goes with it.
  def test_the_manifest_of_a_refused_compiler_is_as_it_was
    with_a_stack(Compiler.new("host_cc")) do |cc|
      cc.define_singleton_method(:post_sysroot_check) { |v = nil| false }
      assert_changes_nothing("host_cc", installing("host_cc"))
      assert_nil StackManifest.read(pkgmgr.stack_coords)

      cc.singleton_class.send(:remove_method, :post_sysroot_check)
      install(cc)
      assert_equal "first", StackManifest.read(pkgmgr.stack_coords).host

      cc.now[:text] = "second"
      cc.define_singleton_method(:post_sysroot_check) { |v = nil| false }
      assert_changes_nothing("host_cc", rebuilding)
      assert_equal "first", StackManifest.read(pkgmgr.stack_coords).host
    end
  end

  # Ctrl-C in the middle of a check is one more way of not finishing.
  def test_an_interrupted_check_leaves_the_old_install
    with_a_stack do |lib|
      install(lib)
      was = contents
      lib.now[:text] = "second"
      lib.define_singleton_method(:post_sysroot_check) { |v = nil|
        raise Interrupt
      }
      capture_output { assert_raises(Interrupt) { build(rebuilding) } }
      assert_empty Laws.touched(was, contents)
      refute (TC_STAGING / "replaced").exist?
    end
  end

  # What a run ended with, that a Ctrl-C may end.
  def ended_by(plan) = until_stopped { build(plan) }.first

  # What no run leaves behind, however it ended.
  def left_over
    held = Dir.glob("#{Cache.locks_dir}/*.lock").reject { |f|
      File.open(f) { |l| l.flock(File::LOCK_EX | File::LOCK_NB) } == 0
    }
    aside = Dir.glob("#{TC_STAGING}/{replaced,removed,sysroot}")
    return (held + aside).map { |f| File.basename(f) }
  end

  # A program of a check is ended first, and then the old install is back,
  # and the old sysroot. It is the new ones that the check has looked at.
  def test_a_stop_while_a_program_checks_the_new_install
    with_a_stack do |lib|
      install(lib)
      was = contents
      lib.now[:text] = "second"
      looked_at = held = ended = nil
      new_one = in_sysroot(lib)
      lib.define_singleton_method(:post_sysroot_check) { |v = nil|
        looked_at = File.read(new_one)
        held = Lock.files.length
        ended = Program.run(["sh", "-c", "sleep 4; true"], out: File::NULL)
        true
      }
      # The wait for the program is where the Ctrl-C comes.
      t0 = Process.clock_gettime(Process::CLOCK_MONOTONIC)
      came = with_ctrl_c_after(IO, :select, 0, from: -> { looked_at }) {
        assert_kind_of Interrupt, ended_by(rebuilding)
      }
      assert came
      assert_operator Process.clock_gettime(Process::CLOCK_MONOTONIC) - t0,
                      :<, 3
      assert_equal ["second", 2, nil], [looked_at, held, ended]
      assert_empty Laws.touched(was, contents)
      assert_empty left_over
    end
  end

  # A compiler rebuilt by the block, in a tree of its own. It is the install
  # that changes the most: its files, its records, the sysroot, where it
  # puts one file more and one less, and the manifest of its stack. Returns
  # what was there, what is there, and what no run leaves.
  def a_rebuild
    reset_pkgmgr!
    with_a_stack(Compiler.new("host_cc")) do |cc|
      make = ->(text) {
        cc.now[:text] = text
        cc.now[:files] = ["libhost_cc.so", "lib#{text}.so"]
      }
      make.call("first")
      install(cc)
      was = contents
      make.call("second")
      yield cc, rebuilding
      return [was, contents, left_over]
    end
  end

  # One rebuild for each call of each of `steps`, with a Ctrl-C right after
  # it: what is wrong with what they leave, and which one each left. `cc` is
  # what the block arranges before.
  def stopped_at_every(steps, from: -> { @running })
    old, new, = a_rebuild { |_, plan| capture_output { assert build(plan) } }
    refute_empty Laws.touched(old, new)
    wrong = []
    left = []

    for of, name in steps do
      for n in 0.. do
        stop = is = over = nil
        came = with_ctrl_c_after(of, name, n, from: from) {
          _, is, over = a_rebuild { |cc, plan|
            yield cc if block_given?
            stop = ended_by(plan)
          }
        }
        break if !came
        at = "after #{of}.#{name} #{n}"
        wrong << "#{at}: the run went on" if !stop
        wrong << "#{at}: left over: #{over}" if !over.empty?
        left << { old => :old, new => :new }[is]
        next if left.last
        wrong << "#{at}: not the old one\n#{Laws.touched(old, is)}\n" \
                 "nor the new one\n#{Laws.touched(new, is)}"
      end
      assert_operator n, :>, 0, "#{of}.#{name} is never called"
    end
    return [wrong, left.uniq]
  end

  # WHEREVER A STOP COMES, WHAT IS THERE IS THE OLD OR THE NEW, whole. After
  # whatever a run does with the tree, and what it decides by.
  def test_a_stop_after_any_step_leaves_the_old_or_the_new
    wrong, left = stopped_at_every(
      [[FileUtils, :mv], [File, :rename], [Executor, :discard],
       [Executor, :accept], [Executor, :record],
       [InstallRecord, :write], [StackManifest, :write]]
    )
    assert wrong.empty?, wrong.join("\n")
    assert_equal %i[new old], left.sort
  end

  # Who presses Ctrl-C twice wants it to end sooner, and not half done: the
  # second one comes while the old install is put back, at every step of it.
  def test_a_second_stop_does_not_break_the_putting_back
    first = false
    me = self
    wrong, left = stopped_at_every(
      [[File, :rename], [Executor, :move], [Executor, :discard]],
      from: -> { @running && first }
    ) { |cc|
      first = false
      cc.define_singleton_method(:post_sysroot_check) { |v = nil|
        first = true
        me.ctrl_c
      }
    }
    assert wrong.empty?, wrong.join("\n")
    assert_equal %i[old], left
  end

  # The old install that a killed build had set aside is back in one step too,
  # wherever a stop comes; and a build with nothing set aside has nothing to
  # settle, the sysroot included.
  def test_a_stop_while_the_old_install_comes_back
    with_a_stack do |lib|
      lib.define_singleton_method(:stacks_defined) { |*, **| [] }
      install(lib)
      was = contents
      dir = bound(lib).install_dir(lib.default_ver)
      for of, name in [[Executor, :take_out], [Executor, :move],
                       [Executor, :discard]] do
        aside = Executor::Undo.aside_of(dir)
        FileUtils.mkdir_p(aside.dirname)
        FileUtils.mv(dir, aside)
        InstallRecord.hold_place(dir, from: aside)
        pkgmgr.refresh
        came = with_ctrl_c_after(of, name, 0) {
          assert_kind_of Interrupt, ended_by(installing("host_lib"))
        }
        assert came, name
        assert_empty Laws.touched(was, contents), name
        assert_empty left_over, name
      end

      lib.now[:text] = "second"
      no = ->(*) { flunk "there is nothing to settle" }
      out = capture_output {
        Executor.stub(:recompose, no) { assert build(rebuilding) }
      }
      refute_match(/Back from/, out)
    end
  end

  # A stop is no failure of the action that it comes in: the run ends there,
  # by the stop itself, and the next action is not begun.
  def test_a_stop_is_not_a_failure_of_an_action
    for e in [Interrupt, SystemExit, SignalException.new("SIGTERM")] do
      reset_pkgmgr!
      with_a_stack do |lib|
        pkgmgr.register(Lib.new("host_third"))
        lib.define_singleton_method(:post_sysroot_check) { |v = nil| raise e }
        plan = Planner.plan_install(pkgmgr, World.of(tree.installs),
                                    [["host_lib", nil], ["host_third", nil]],
                                    scope)
        assert_equal %w[host_lib host_third], plan.builds.map(&:name)
        was = contents
        out = capture_output {
          assert_raises(e.is_a?(Class) ? e : e.class) { build(plan) }
        }
        assert_empty Laws.touched(was, contents)
        refute_match(/ERROR|host_third/, out)
      end
    end
  end

  # An install that lost a file is replaced by the build, and is not made
  # better by one that is refused.
  def test_a_broken_install_is_replaced_and_only_by_a_good_one
    with_a_stack do |lib|
      install(lib)
      dir = bound(lib).install_dir(lib.default_ver)
      FileUtils.rm(dir / "install/usr/lib/libhost_lib.so")
      File.write(dir / "mine", "")
      pkgmgr.installs_changed!
      assert_equal [true], pkgmgr.world.of("host_lib").map(&:broken)

      lib.define_singleton_method(:post_sysroot_check) { |v = nil| false }
      assert_changes_nothing("host_lib", installing("host_lib"))
      assert (dir / "mine").file?

      lib.singleton_class.send(:remove_method, :post_sysroot_check)
      out = install(lib)
      assert_match(/#{dir} is broken/, out)
      refute (dir / "mine").exist?
      assert_equal [false], pkgmgr.world.of("host_lib").map(&:broken)
    end
  end

  # What a killed run left aside is in the way of nothing, where the install
  # is whole; and what it left of another install is not ours to take. The
  # rest is in test_killed_runs.rb.
  def test_what_a_killed_run_left_aside_of_a_whole_install
    with_a_stack do |lib|
      install(lib)
      dir = bound(lib).install_dir(lib.default_ver)
      left = TC_STAGING / "replaced" / dir.relative_path_from(TC)
      FileUtils.mkdir_p(left / "install")
      File.write(left / "stranded", "")
      others = TC_STAGING / "replaced" / "noarch" / "x"
      FileUtils.mkdir_p(others)

      was = contents
      lib.now[:text] = "second"
      lib.define_singleton_method(:post_sysroot_check) { |v = nil| false }
      capture_output { refute build(rebuilding) }
      assert_empty Laws.touched(was, contents)
      assert_equal ["noarch"], Dir.children(TC_STAGING / "replaced")

      FileUtils.mkdir_p(left)
      File.write(left / "stranded", "")
      lib.singleton_class.send(:remove_method, :post_sysroot_check)
      capture_output { assert build(rebuilding) }
      assert_equal %w[.build_inputs .install install], Dir.children(dir).sort
      assert_equal "second", File.read(in_sysroot(lib))
      assert_equal ["noarch"], Dir.children(TC_STAGING / "replaced")
      assert others.directory?
    end
  end

  # --- with another package manager ------------------------------------------

  def waiting?
    return $stdout.is_a?(StringIO) && $stdout.string.include?("Waiting for")
  end

  # The block, while somebody else holds the build of `lib`, and once the
  # block says that it waits, does `work` and lets go. Ten seconds is for a
  # block that does not wait: it fails by what it says.
  def while_held(lib, work)
    held = Queue.new
    t = Thread.new {
      bound(lib).holding_the_build(lib.default_ver) {
        held << true
        1000.times { break if waiting?; sleep 0.01 }
        work.call
      }
    }
    held.pop
    return capture_output { yield }
  ensure
    t&.join
  end

  # What it finds is what the other one left, whatever it read before.
  def test_a_build_that_waited_and_finds_it_installed
    with_a_stack do |lib|
      plan = installing("host_lib")
      install(lib)
      dir = bound(lib).install_dir(lib.default_ver)
      FileUtils.mv(dir, TC / "theirs")
      pkgmgr.refresh
      lib.now[:text] = "second"
      theirs = -> {
        FileUtils.mv(TC / "theirs", dir)
        Executor.recompose(pkgmgr.default_stack_cc_ver)
      }
      out = while_held(lib, theirs) { assert build(plan) }
      assert_match(/Waiting for another package manager/, out)
      assert_match(/Installed by another package manager while waiting/, out)
      refute_match(/Install host_lib/, out)
      assert_equal "first", File.read(in_sysroot(lib))
      assert_equal 2, pkgmgr.world.installs.length
    end
  end

  # A rebuild is one all the same: what the other one left can well be the
  # old install.
  def test_a_rebuild_that_waited
    with_a_stack do |lib|
      install(lib)
      lib.now[:text] = "second"
      plan = rebuilding
      out = while_held(lib, -> {}) { assert build(plan) }
      assert_match(/Waiting for another package manager/, out)
      refute_match(/Installed by another/, out)
      assert_equal "second", File.read(in_sysroot(lib))
    end
  end

  # -C is a build of the install too, which nobody else can build, or put
  # another in the place of, while it runs. Before it is sure of that, the
  # other one can: what it finds then is not what the menu was about, and it
  # leaves both of them as they are.
  def test_a_reconfiguration_that_waited
    with_a_stack do |lib|
      install(lib)
      dir = bound(lib).install_dir(lib.default_ver)
      File.write(dir / ".config", "")
      made = []
      lib.define_singleton_method(:config_impl) {
        rebuild_from_config("a.config") { made << Dir.pwd; true }
      }
      theirs = -> {
        FileUtils.mv(dir, TC / "aside")
        FileUtils.cp_r(TC / "aside", dir)
      }
      back = -> {
        theirs.call
        FileUtils.rm_r(dir)
        FileUtils.mv(TC / "aside", dir)
      }
      gone = -> { FileUtils.mv(dir, TC / "aside") }
      configure = -> {
        pkgmgr.stub(:with_cc, ->(_arch, &blk) { blk.call }) {
          bound(lib).configure
        }
      }
      for work, builds in { back => true, theirs => false } do
        made.clear
        was = nil
        look = -> { work.call; was = contents }
        out = while_held(lib, look) { assert_equal builds, configure.call }
        assert_match(/Waiting for another package manager/, out)
        assert_equal builds ? [dir.to_s] : [], made
        assert_equal builds, !out.match?(/has built or removed host_lib:1/)
        assert_empty Laws.touched(was, contents) if !builds
        assert bound(lib).installed?(lib.default_ver)
      end
      FileUtils.rm_r(TC / "aside")
      out = while_held(lib, gone) { assert_equal false, configure.call }
      assert_match(/has built or removed host_lib:1/, out)
      refute dir.exist?
    end
  end

  # Not waited for, it was installed all along.
  def test_a_build_of_what_is_installed_is_nothing
    with_a_stack do |lib|
      plan = installing("host_lib")
      refute_match(/is broken/, install(lib))
      was = contents
      out = capture_output { assert build(plan) }
      assert_match(/Package already installed, skip/, out)
      refute_match(/another package manager/, out)
      assert_empty Laws.touched(was, contents)
    end
  end

  # --- the sysroot of a stack ------------------------------------------------

  OTHER_STACK = Ver("8.8.8")

  def uninstalling(name)
    return Planner.plan_uninstall(pkgmgr, World.of(tree.installs), name, scope)
  end

  # host_lib and host_other here, and host_other in another stack too: the
  # sysroot of that one is yielded beside it.
  def with_two_stacks
    with_a_stack do |lib|
      install(lib)
      with_host_stack(OTHER_STACK) { install(pkgmgr.get("host_other")) }
      yield lib, pkgmgr.stack_sysroot(OTHER_STACK)
    end
  end

  # A removal composes the sysroot of every stack. Those that it does not
  # change stay the directories that they are: a program of theirs finds its
  # loader all along.
  def test_a_removal_does_not_touch_the_sysroot_of_another_stack
    with_two_stacks do |lib, other|
      was = File.stat(other).ino
      out = capture_output { assert build(uninstalling("host_lib")) }
      refute in_sysroot(lib).symlink?
      assert_equal was, File.stat(other).ino
      assert_equal 1, out.scan("Composed sysroot").length, out
      refute (TC_STAGING / "sysroot").exist?
    end
  end

  # A plan that removes `lib`, then the others, and then builds `lib`: what no
  # command line comes to, and any plan can.
  def removing_and_installing(lib, *others)
    gone = [lib, *others].flat_map { |p| uninstalling(p.name).actions }
    rest = World.of(tree.installs.reject { |i| i.pkgname == lib.name })
    plan = Planner.plan_install(pkgmgr, rest, [[lib.name, nil]], scope)
    assert_equal [Build], plan.actions.map(&:class)
    return plan.with(actions: gone + plan.actions)
  end

  # A run that fails at one of its removals ends there, and what was removed
  # before it is in the sysroot no more.
  def test_a_removal_that_fails_after_another
    with_a_stack do |lib|
      install(lib)
      gone, stays = [lib, pkgmgr.get("host_other")]
      plan = removing_and_installing(gone, stays)
      really = Executor.method(:take_out)
      fails = ->(path) {
        raise Errno::EACCES, "no" if path.to_s.include?("/other/")
        really.call(path)
      }
      out = capture_output {
        Executor.stub(:take_out, fails) { refute build(plan) }
      }
      assert_match(/ERROR: Permission denied - no$/, out)
      assert_match(/ERROR: Could not remove: host_other$/, out)
      assert_equal ["host_other"], tree.installs.map(&:pkgname)
      refute in_sysroot(gone).symlink?
      assert in_sysroot(stays).file?
    end
  end

  # ...and of one with nothing wrong, the sysroots are composed once.
  def test_the_sysroots_are_composed_once_for_all_the_removals
    with_two_stacks do
      plan = uninstalling("ALL")
      assert_equal 3, plan.removes.length
      n = 0
      capture_output {
        Executor.stub(:recompose_all, -> { n += 1 }) { assert build(plan) }
      }
      assert_equal 1, n
    end
  end

  # Three removals, in two stacks, and a build after them: the block runs the
  # plan and says what ended it. It is wrong if an install is there in part;
  # if a sysroot has a link to what is gone, or lacks one that it should have;
  # if anything is under staging, or locked; or if the plan went on after the
  # removal that the stop came in. Returns what is wrong, and how many of the
  # three are gone.
  def removals_ended_by
    reset_pkgmgr!
    with_two_stacks do |lib, _|
      pkgmgr.register(Lib.new("host_third"))
      plan = uninstalling("ALL")
      assert_equal 3, plan.removes.length
      plan = plan.with(actions: plan.actions + installing("host_third").actions)
      dirs = plan.removes.map { |r| r.install.path }
      was = contents
      built = false
      stop = Executor.stub(:build, ->(*) { built = true }) { yield plan }
      gone = dirs.reject(&:exist?)
      wrong = []

      went = gone.map { |d| d.parent.to_s.sub(TC.to_s, "$TC") }
      in_part = Laws.touched(was, contents).lines.map(&:strip).select { |l|
        l.include?("/pkgs/") && went.none? { |d| l.include?(d) }
      }
      wrong << "in part: #{in_part}" if !in_part.empty?
      wrong << "an empty parent" if gone.any? { |d| d.parent.exist? }
      wrong << "not in order" if gone != dirs.first(gone.length)
      wrong << "left over: #{left_over}" if !left_over.empty?
      said = capture_output { Executor.recompose_all }
      wrong << "a sysroot is not right: #{said}" if !said.empty?
      wrong << "it was built: #{built}" if built != stop.nil?
      return [wrong, gone.length]
    end
  end

  # A STOP IN A REMOVAL WAITS for the removal, and for the sysroots after it.
  # The removals that are left are not begun, and neither is the build.
  def test_a_stop_after_any_step_of_the_removals
    wrong = []
    gone = []
    for of, name in [[File, :rename], [Executor, :discard],
                     [Executor, :remove_empty_parents], [Executor, :take_out],
                     [Executor, :remove], [Executor, :recompose],
                     [Sysroot, :write]] do
      for n in 0.. do
        stop = found = nil
        came = with_ctrl_c_after(of, name, n) {
          found = removals_ended_by { |plan| stop = ended_by(plan) }
        }
        break if !came
        at = "after #{of}.#{name} #{n}"
        wrong << "#{at}: no stop was heard" if !stop
        wrong.concat(found.first.map { |w| "#{at}: #{w}" })
        gone << found.last
      end
      assert_operator n, :>, 0, "#{of}.#{name} is never called"
    end
    assert wrong.empty?, wrong.join("\n")
    assert_equal [1, 2, 3], gone.uniq.sort
  end

  # ...and in the middle of what it deletes: out of the way, or in its place,
  # where a rename is refused.
  def test_a_stop_while_an_install_is_deleted
    really = File.method(:rename)
    refused = ->(from, to) {
      raise Errno::EXDEV if from.to_s.include?("/pkgs/")
      really.call(from, to)
    }
    halfway = ->(path) {
      next if !File.exist?(path)
      file = Dir.glob("#{path}/**/*.so").first
      if @running && file
        File.unlink(file)
        ctrl_c
      end
      FileUtils.rm_r(path)
    }
    for rename in [really, refused] do
      stop = nil
      wrong, gone = removals_ended_by { |plan|
        File.stub(:rename, rename) {
          Executor.stub(:remove_tree, halfway) { stop = ended_by(plan) }
        }
      }
      assert stop
      assert wrong.empty?, wrong.join("\n")
      assert_equal 1, gone
    end
  end

  # Nothing is built against a sysroot that is not what is installed.
  def test_nothing_is_built_when_the_sysroot_cannot_be_composed
    with_a_stack do |lib|
      install(lib)
      plan = removing_and_installing(lib)
      no = ->(*) { raise Sysroot::ConflictError, "a is in both" }
      out = capture_output {
        Executor.stub(:recompose_all, no) { refute build(plan) }
      }
      assert_match(/ERROR: a is in both$/, out)
      assert_equal 1, out.scan("ERROR: Could not compose the sysroots").length
      assert_equal ["host_other"], tree.installs.map(&:pkgname)
    end
  end

  # A Ctrl-C while the new one is written, and one after the old one has
  # gone aside.
  def test_an_interrupted_composition_leaves_the_old_sysroot
    write = ->(dir, _) { FileUtils.mkdir_p(dir / "usr"); raise Interrupt }
    really = File.method(:rename)
    move = ->(from, to) {
      raise Interrupt if from.to_s.start_with?("#{TC_STAGING}/sysroot/")
      really.call(from, to)
    }
    for of, name, stop in [[Sysroot, :write, write], [File, :rename, move]] do
      reset_pkgmgr!
      with_a_stack do |lib|
        install(lib)
        old = Sysroot.read(pkgmgr.stack_sysroot)
        plan = uninstalling("host_lib")
        capture_output {
          of.stub(name, stop) { assert_raises(Interrupt) { build(plan) } }
        }
        assert_equal old, Sysroot.read(pkgmgr.stack_sysroot), name
        assert_empty Dir.children(TC_STAGING), name
      end
    end
  end

  # A run that was killed between the two renames left no sysroot, and all
  # the installs. Whatever run writes next composes it, one with nothing
  # else to do too. A stack with no packages has none to compose.
  def test_a_sysroot_that_is_missing_is_composed_by_the_next_run
    with_two_stacks do |lib, other|
      want = Sysroot.read(other)
      FileUtils.rm_r(other)
      FileUtils.mkdir_p(pkgmgr.stack_root(Ver("9.9.9")))
      plan = installing("host_lib")
      assert_empty plan.actions
      capture_output { assert build(plan) }
      assert_equal want, Sysroot.read(other)
      refute pkgmgr.stack_sysroot(Ver("9.9.9")).exist?
    end
  end

  # Nor does it stay with links into an install that is gone: a run was
  # killed after the removal. But one that is being built again has its place
  # held: whoever builds it composes the sysroot after that, and until then
  # it is not ours to change.
  def test_a_sysroot_with_links_into_what_is_gone_is_composed_by_the_next_run
    with_two_stacks do |lib, _|
      dir = bound(lib).install_dir(lib.default_ver)
      id = pkgmgr.host_stacks.find { |s| s.ver == pkgmgr.default_stack_cc_ver }
      idle = Plan.new(actions: [], scope: scope, bound: {}, notes: [])
      refute pkgmgr.sysroot_left_behind?(id)

      FileUtils.mv(dir, TC / "aside")
      InstallRecord.hold_place(dir, from: TC / "aside")
      pkgmgr.refresh
      refute pkgmgr.sysroot_left_behind?(id)
      out = capture_output { assert build(idle) }
      refute_match(/Composed/, out)
      assert in_sysroot(lib).symlink?

      FileUtils.rm_r(dir)
      pkgmgr.refresh
      assert pkgmgr.sysroot_left_behind?(id)
      out = capture_output { assert build(idle) }
      assert_equal 1, out.scan("Composed sysroot").length
      refute in_sysroot(lib).symlink?
      refute pkgmgr.sysroot_left_behind?(id)

      # A link to a file that a whole install does not have is of another
      # one. That a file of an install is a link to nothing is its own
      # business.
      install(lib)
      its = dir / "install/usr/lib"
      File.symlink("nowhere", its / "libodd.so")
      capture_output { Executor.recompose(id) }
      refute pkgmgr.sysroot_left_behind?(id)
      FileUtils.rm(its / "libodd.so")
      assert pkgmgr.sysroot_left_behind?(id)
    end
  end

  # What is set aside of an install can be of somebody who is building it: a
  # removal waits then, and removes what there is when that is done. Of an
  # install that no package claims nobody can be.
  def test_a_removal_of_what_somebody_builds
    with_a_stack do |lib|
      install(lib)
      dir = bound(lib).install_dir(lib.default_ver)
      aside = Executor::Undo.aside_of(dir)
      FileUtils.mkdir_p(aside)
      plan = uninstalling("host_lib")
      theirs = -> {
        assert dir.directory?, "it did not wait"
        FileUtils.rm_r(aside)
        File.write(dir / "theirs", "")
      }
      out = while_held(lib, theirs) { assert build(plan) }
      assert_match(/Waiting for another package manager: the build of/, out)
      refute dir.exist?
      refute_match(/Waiting/, install(lib))

      # One of two that go is enough.
      FileUtils.mkdir_p(aside)
      plan = uninstalling("host_other")
      plan = plan.with(actions: plan.actions + uninstalling("host_lib").actions)
      capture_output { assert build(plan) }
      refute aside.exist?
      assert_empty pkgmgr.world.installs
      install(lib)

      gone = planted(noarch_pkgs / "gone" / "1.0")
      FileUtils.mkdir_p(Executor::Undo.aside_of(gone))
      pkgmgr.refresh
      plan = Planner.plan_uninstall(pkgmgr, pkgmgr.world, "gone", scope)
      capture_output { assert build(plan) }
      refute gone.exist?
      assert_empty Dir.children(TC_STAGING)
    end
  end

  # What another package manager has installed into the stack while this one
  # waited is in the sysroot that this one composes: after an install, and
  # after a removal.
  def test_what_came_while_waiting_for_the_sysroot_is_in_it
    for how in %i[installing uninstalling] do
      reset_pkgmgr!
      with_a_stack do |lib|
        third = Lib.new("host_third")
        pkgmgr.register(third)
        install(lib) if how == :uninstalling
        plan = send(how, "host_lib")
        held = Queue.new
        t = Thread.new {
          Executor.holding_the_sysroot(pkgmgr.default_stack_cc_ver) {
            held << true
            1000.times { break if waiting?; sleep 0.01 }
            dir = planted(bound(third).install_dir(third.default_ver))
            FileUtils.mkdir_p(dir / "install/usr/lib")
            File.write(dir / "install/usr/lib/libhost_third.so", "theirs")
          }
        }
        held.pop
        out = capture_output { assert build(plan) }
        t.join
        assert_match(/Waiting for another package manager: the sysroot/, out)
        assert_equal "theirs", File.read(in_sysroot(third)), how
        assert_equal how == :installing, in_sysroot(lib).exist?
      end
    end
  end

  # Only an install that is in the sysroot has to do with it.
  def test_an_install_that_is_in_no_sysroot_waits_for_none
    with_a_stack do
      tool = FakePackage.new("host_tool", on_host: true, host_tier: :distro,
                             arch_list: ALL_HOST_ARCHS.values)
      pkgmgr.register(tool)
      Executor.stub(:holding_the_sysroot, ->(*) { flunk "it waits" }) {
        install(tool)
      }
    end
  end

  # --- a build that writes two installs, where they go -----------------------

  def with_two_archs
    with_fake_tc do
      two = ForTwoArchs.new("two")
      pkgmgr.register(two)
      yield two
    end
  end

  def test_a_build_for_two_archs_that_fails_leaves_neither
    with_two_archs do |two|
      two.now[:fails] = true
      assert_changes_nothing("two", installing("two"))
    end
  end

  # The one that is there is built again beside the one that is missing.
  def test_a_build_for_two_archs_with_one_of_them_there
    with_two_archs do |two|
      fake_install(two, at: two.at(scope.with(arch: X64)).coords)
      two.now[:fails] = true
      assert_changes_nothing("two", installing("two"))

      two.now[:fails] = false
      plan = installing("two")
      want = plan.apply(pkgmgr, World.of(tree.installs))
      capture_output { assert build(plan) }
      assert_equal want.installs.to_set, tree.installs.to_set
      assert_equal 2, tree.installs.length
    end
  end

  # A rebuild of one is a build of both.
  def test_a_rebuild_for_two_archs
    with_two_archs do |two|
      install(two)
      two.now.merge!(text: "second", fails: true)
      plan = rebuilding
      assert_equal [Replace, Replace], plan.actions.map(&:class)
      assert_changes_nothing("two", plan)

      two.now[:fails] = false
      plan = rebuilding
      want = plan.apply(pkgmgr, World.of(tree.installs))
      capture_output { assert build(plan) }
      assert_equal want.installs.to_set, tree.installs.to_set
      assert_equal %w[second second],
                   tree.installs.map { |i| File.read(i.path / "efi.a") }
      assert_equal [:ok, :ok], tree.installs.map(&:record)
    end
  end
end
