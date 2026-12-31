# SPDX-License-Identifier: BSD-2-Clause
#
# Tests for the test harness itself.
#
# The suite runs on whatever Ruby the machine provides: the one pkgmgr
# builds locally, and the distro's own on each CI image. Anything the
# tests rely on that a Ruby release is free to move has to be asserted
# here, so that a missing piece is reported once, by name, instead of
# as a pile of NoMethodErrors in whichever file happened to use it.
#

require_relative 'test_helper'

class TestHarnessCapabilities < Minitest::Test

  # minitest/mock. Some releases load it from minitest/autorun and
  # some do not; test_helper requires it explicitly, and this is what
  # says so out loud.
  def test_object_stub_is_available
    assert_respond_to Object.new, :stub
    assert_respond_to Process, :stub, "module-level stubbing is used too"
  end

  def test_minitest_mock_is_available
    assert defined?(Minitest::Mock), "Minitest::Mock is not loaded"
  end

  # The stub has to actually take effect, not merely exist: a stub
  # that silently no-ops would turn every test using it into a test of
  # the real system.
  def test_a_stub_replaces_the_method_for_the_block
    outside = Process.respond_to?(:uid) ? Process.uid : nil
    Process.stub(:uid, 4242) do
      assert_equal 4242, Process.uid
    end
    assert_equal outside, Process.uid
  end
end

#
# A command line that breaks a law often does because something failed, and
# what failed is in what it printed.
#
class TestABrokenLawSaysWhatWasPrinted < Minitest::Test

  include TestHelper

  def test_the_message_has_the_output_and_the_exit_code
    with_fake_tc do
      Laws.stub(:check, ["L0  a law"]) do
        err = assert_raises(Minitest::Assertion) {
          run_cli("-s", "no_such_package", "-q")
        }
        assert_match(/L0  a law\n\nit exited with 1 and said:\n.*no_such_pa/m,
                     err.message)
      end
    end
  end
end

#
# A fake toolchain is on a host of its own (FAKE_HOST), whichever machine
# runs the suite. It was on the machine's: and on the first that had no host
# stacks, 92 tests failed for that alone.
#
class TestAFakeToolchainHasItsHost < Minitest::Test

  include TestHelper

  def test_it_is_the_same_on_every_machine
    elsewhere = { HOST_OS: "macos", HOST_ARCH: ALL_HOST_ARCHS["aarch64"],
                  HOST_OS_ARCH: "macos-aarch64" }
    with_context(**elsewhere) do
      with_fake_tc do
        assert_equal "linux-x86_64", scope.host.machine
        assert_equal scope.host.machine, HOST_OS_ARCH
        refute_nil scope.host.abi, "a stack can be asked about"
      end
      assert_equal "macos-aarch64", scope.host.machine
    end
  end
end

#
# A test gets nothing from the one before it (ManagerState). Which one that
# is changes with every run, so the two are run here, one after the other:
# as the suite runs them, and of a class that the suite does not know.
#
class TestNoTestGetsWhatAnotherLeft < Minitest::Test

  include TestHelper

  def run_a_test(&block)
    c = Class.new(Minitest::Test) {
      include TestHelper
      define_method(:test_it, &block)
    }
    Minitest::Runnable.runnables.delete(c)
    result = c.new(:test_it).run
    assert result.passed?, result.failures.join("\n")
  end

  def test_every_test_has_a_new_manager
    left = found = nil
    run_a_test {
      pkgmgr.register(FakePackage.new("host_left", on_host: true))
      pkgmgr.dep_closure("host_left")
      pkgmgr.default_stack = Ver("7.7.7")
      pkgmgr.pins = {}
      pkgmgr.instance_variable_set(:@what_it_remembers_next, 1)
      left = ManagerState.held
    }
    run_a_test { found = ManagerState.held }
    new = ManagerState::NEW.merge(:@packages => {})
    assert_equal new, found
    refute_equal new, left
  end

  # The dependency graph goes and comes with the packages it is of. The
  # packages alone used to: the ones of before were registered again, and
  # the graph was of the real set and knew none of them.
  def test_the_real_registry_leaves_the_manager_as_it_was
    pkgmgr.register(FakePackage.new("host_foo", on_host: true))
    pkgmgr.default_stack = Ver("7.7.7")
    before = ManagerState.held
    with_real_registry { pkgmgr.dep_closure(REAL_PACKAGES.first.name) }
    assert_equal before, ManagerState.held
    assert_empty pkgmgr.dep_closure("host_foo")
  end
end

#
# The system tests run in this same process, after the unit lane, and
# read the real tree from end to end. What they inherit is a world
# built for unit tests: a registry holding whatever fakes the last
# test registered, and the guard that forbids reading toolchain5/.
# TestHelper#real_world! hands the real one back, and SystemTests.run
# asks for it before anything else.
#
# It went unnoticed for seven commits, because the lane costs hours
# and nobody had run it since the guard was added. Both ways it fails
# are here: the registry with something in it raises, and the registry
# empty is worse -- host_world_names computes [] from it, and the wipe
# that means to keep the host world takes it instead.
#
# A test never reaches the machine's package manager or an installer:
# the stubbed world satisfies every system dependency by itself, and
# the real machine refuses. Found by a mutant that let host_qemu
# through on a host it does not support -- the plan went on to its
# system dependencies, and CI ran `cargo install cargo-c`.
class TestNoRealInstallers < Minitest::Test

  include TestHelper

  def setup = reset_pkgmgr!

  def test_the_stubbed_world_satisfies_every_system_dependency
    with_fake_tc do
      with_stubbed_externals do
        needy = FakePackage.new("needy")
        needy.define_singleton_method(:system_deps) { |ver = nil|
          [SystemDeps::CARGO, SystemDeps::CARGO_C]
        }
        pkgmgr.register(needy)

        rc, _ = run_cli("-s", "needy", "-q")
        assert_equal 0, rc
        assert_empty SystemDeps.env.ran, "an installer ran"
        assert bound(needy).installed?(bound(needy).default_ver)
      end
    end
  end

  def test_the_real_machine_refuses_to_run_anything_in_a_test
    e = assert_raises(RuntimeError) { SystemDeps::Env.new.run(["true"]) }
    assert_match(/with_stubbed_externals/, e.message)
  end

  def test_the_stub_is_lifted_with_the_block
    before = SystemDeps.env
    with_stubbed_externals { refute_same before, SystemDeps.env }
    assert_same before, SystemDeps.env
  end
end

# The world is read from the tree once per change to it: no change,
# the same world; a change announced with installs_changed!, a new
# one; another tree, a new one; and a change nobody announced is
# what the fifth law is for.
class TestInstallListsFollowTheTree < Minitest::Test

  include TestHelper

  def setup = reset_pkgmgr!

  def test_unchanged_tree_same_list
    with_fake_tc do
      with_stubbed_externals do
        foo = FakePackage.new("foo")
        pkgmgr.register(foo)
        pkgmgr.install("foo")
        once = pkgmgr.world
        assert_same once, pkgmgr.world, "walked the tree again"
        assert once.installs.frozen?
        assert_equal 1, foo.get_install_list.length

        pkgmgr.installs_changed!
        refute_same once, pkgmgr.world, "the change went unread"
      end
    end
  end

  def test_a_different_tree_is_read_afresh
    foo = FakePackage.new("foo")
    pkgmgr.register(foo)
    with_fake_tc do
      with_stubbed_externals { pkgmgr.install("foo") }
      assert_equal 1, foo.get_install_list.length
    end
    with_fake_tc do
      assert_empty foo.get_install_list, "a list from the tree before"
    end
  end

  # The law: what the manager holds is what the disk says. A removal
  # that says nothing leaves a list that lies, and the snapshot names
  # the key it lied about.
  def test_a_change_nobody_announced_is_caught
    with_fake_tc do
      with_stubbed_externals do
        foo = FakePackage.new("foo")
        pkgmgr.register(foo)
        pkgmgr.install("foo")
        assert_empty Bridge.snapshot.stale

        inst = foo.get_install_list.first
        FileUtils.rm_rf(inst.path)          # behind the manager's back
        stale = Bridge.snapshot.stale
        assert_equal 1, stale.length
        assert_match(/held, not on disk: \["foo@1.0.0/, stale.first)
        assert_empty Bridge.snapshot.stale, "the re-read did not settle it"
      end
    end
  end
end

class TestTheRealWorldIsHandedBack < Minitest::Test

  include TestHelper

  def test_a_unit_test_may_not_read_the_real_toolchain
    refute NoRealToolchainReads.allowed?
  end

  def test_real_world_replaces_the_fakes_and_lifts_the_guard
    saved = pkgmgr.all_packages.dup
    was_allowed = NoRealToolchainReads.allowed?

    # The unit lane, as it leaves the process behind.
    reset_pkgmgr!
    pkgmgr.register(FakePackage.new("gcc-i386-musl", on_host: true,
                                    is_compiler: true,
                                    arch_list: ALL_HOST_ARCHS.values))

    real_world!

    pkgs = pkgmgr.all_packages
    assert_equal REAL_PACKAGES.length, pkgs.length
    assert_empty pkgs.select { |p| p.is_a?(FakePackage) },
                 "a fake from the unit lane survived into the real world"

    # What wipe_toolchain keeps. Computed from the registry alone, so
    # an empty one does not fail: it answers "keep nothing".
    refute_empty pkgmgr.host_world_names,
                 "the wipe would remove the host world with this keep-list"

    assert NoRealToolchainReads.allowed?,
           "the lane cannot read the tree it is installing into"

  ensure
    NoRealToolchainReads.allow!(was_allowed)
    reset_pkgmgr!
    saved.each { |p| pkgmgr.register(p) }
  end
end
