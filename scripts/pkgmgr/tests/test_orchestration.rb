# SPDX-License-Identifier: BSD-2-Clause
#
# THE HALF OF AN INSTALL NO UNIT TEST REACHES.
#
# The ordinary harness stubs run_command, so every test that
# "installs" a package answers "did it build?" with a boolean and
# never runs a subprocess. Everything after that answer -- the
# staging directory, what a half-finished build leaves behind, the
# atomic move, starting again, composing a sysroot out of what is actually
# on disk -- is real code that only real installs execute.
#
# These packages build for real. Their build steps are mkdir and
# touch, so the whole file runs in about a second, but the machinery
# around them is the machinery that runs when GCC builds: same
# staging path, same move, same rollback, same failure handling.
#
# What this deliberately does NOT do is pretend to be a build. It
# cannot catch a configure option upstream removed, or a meson that
# refuses another meson's build directory, or an interpreter found on
# PATH -- five of this session's failures, every one of which needed
# the real QEMU. Fake packages exercise the ORCHESTRATION; only real
# builds exercise the contract with the outside world.
#

require_relative 'test_helper'

class TestOrchestration < Minitest::Test

  include TestHelper

  # A package that really builds: two commands, both real, producing
  # the file its expected_files names.
  class RealPackage < TestHelper::FakePackage

    # FakePackage's install_impl_internal logs the name and returns
    # true without building anything -- which is the whole point of it,
    # and the reason it cannot exercise any of this. These run the
    # steps for real, and still log, so ordering stays observable.
    def install_impl_internal(install_dir)
      TestHelper::FakePackage.install_log << name
      return run_build_steps(install_dir)
    end

    def build_steps(ver = nil) = [
      Mkdir(path: "$INSTALL/install/bin"),
      Run(log: "touch.log", argv: ["touch", "$INSTALL/install/bin/#{name}"]),
    ]

    def expected_files(ver = nil) = [["install/bin/#{name}", false]]
  end

  # ...and one that fails partway, after making a mess.
  class FailingPackage < TestHelper::FakePackage

    def install_impl_internal(install_dir)
      TestHelper::FakePackage.install_log << name
      return run_build_steps(install_dir)
    end

    def build_steps(ver = nil) = [
      Mkdir(path: "$INSTALL/install/bin"),
      Run(log: "half.log",
          argv: ["touch", "$INSTALL/install/bin/half-written"]),
      Run(log: "boom.log", argv: ["false"]),
    ]

    def expected_files(ver = nil) = [["install/bin/#{name}", false]]
  end

  def setup
    reset_pkgmgr!
    FakePackage.clear_log!
  end

  # --- ordering ------------------------------------------------------

  # A diamond: top needs both sides, both sides need the base. The
  # base must be built once, and before anything that uses it.
  def test_a_diamond_is_built_bottom_up
    with_fake_tc do
      with_real_commands do
        pkgmgr.register(RealPackage.new("base"))
        pkgmgr.register(RealPackage.new("left", dep_list: [Dep("base", false)]))
        pkgmgr.register(RealPackage.new("right", dep_list: [Dep("base", false)]))
        pkgmgr.register(RealPackage.new("top",
                                        dep_list: [Dep("left", false),
                                                   Dep("right", false)]))

        plan = pkgmgr.resolve_install_plan([["top", nil]])
        for name, ver in plan do
          assert pkgmgr.install(name, ver), "#{name} failed to install"
        end

        log = FakePackage.install_log
        assert_equal 1, log.count("base"), "the base was built #{log.count("base")} times"
        assert log.index("base") < log.index("left"), "left before its base"
        assert log.index("base") < log.index("right"), "right before its base"
        assert log.index("left") < log.index("top"), "top before left"
        assert log.index("right") < log.index("top"), "top before right"
      end
    end
  end

  # --- the atomic move ------------------------------------------------

  # What the build produced is what the install contains, and the
  # staging tree is gone. Nothing is left half-moved.
  # A package that installs itself whole -- its own install_impl,
  # not the base's atomic move (gnuefi) -- is recorded like
  # any other: the executor announces the change, and the install it
  # reads back gets its origin, its dependencies and its record.
  # Without that, the world the executor read was the one before
  # the build, the install was "not there", and --check-for-updates
  # called it stale for ever.
  def test_a_package_that_installs_itself_is_recorded
    with_fake_tc do
      with_stubbed_externals do
        pkg = FakePackage.new("self")
        pkg.define_singleton_method(:install_impl) { |ver|
          FileUtils.mkdir_p(install_dir(ver))
          true
        }
        pkgmgr.register(pkg)

        rc, _ = run_cli("-s", "self", "-q")
        assert_equal 0, rc

        inst = pkgmgr.world.of("self").first
        refute_nil inst
        assert_equal :ok, bound(pkg).build_inputs_state_of(inst)
        assert inst.default_install
        assert inst.manual
        assert_equal({}, InstallRecord.against(inst.path))
        assert_equal [0, []],
                     Planner.check_updates(pkgmgr, pkgmgr.world.judged(pkgmgr,
                                                                      scope),
                                           [scope])
      end
    end
  end

  def test_a_successful_install_leaves_nothing_in_staging
    with_fake_tc do
      with_real_commands do
        pkg = RealPackage.new("movey")
        pkgmgr.register(pkg)

        assert pkgmgr.install("movey")
        pkgmgr.refresh

        inst = pkg.get_install_list.find { |i| !i.path.nil? }
        refute_nil inst, "nothing was installed"
        assert (inst.path / "install" / "bin" / "movey").file?,
               "the built file did not survive the move"

        staging = TC / "staging" / "movey"
        refute staging.directory?,
               "the staging tree outlived a successful install"
      end
    end
  end

  # --- failure --------------------------------------------------------

  # A build that dies partway has already written files. None of them
  # may appear as an installation: a half-built tree that looks
  # installed is worse than no tree at all, because the next thing to
  # use it fails somewhere unrelated.
  def test_a_failed_build_installs_nothing
    with_fake_tc do
      with_real_commands do
        pkg = FailingPackage.new("boomy")
        pkgmgr.register(pkg)

        refute pkgmgr.install("boomy"), "a failing build reported success"
        pkgmgr.refresh

        installed = pkg.get_install_list.reject { |i| i.path.nil? }
        assert_empty installed.map { |i| i.path.to_s },
                     "a failed build left an installation behind"
      end
    end
  end

  # ...and the mess it made is kept, not deleted: its logs, config.log
  # among them, are what there is to say why. The next attempt removes it.
  def test_a_failed_build_keeps_its_staging_tree
    with_fake_tc do
      with_real_commands do
        pkgmgr.register(FailingPackage.new("boomy"))
        refute pkgmgr.install("boomy")

        half = TC / "staging" / "boomy" / "1.0.0" / "install" / "bin" /
               "half-written"
        assert half.file?,
               "the half-finished build was thrown away, and its logs " \
               "with it"
      end
    end
  end

  # --- the sysroot ----------------------------------------------------

  # The sysroot is a view over what is installed, composed from the
  # fragments each package publishes. Two packages, two fragments,
  # one farm -- and it has to be built from what is on disk rather
  # than from what the plan said would be.
  def test_the_sysroot_is_composed_from_what_is_installed
    with_fake_tc do
      with_real_commands do
        stack = Ver("13.3.0")

        a = RealPackage.new("host_a", on_host: true, host_tier: :stack,
                            arch_list: ALL_HOST_ARCHS.values)
        b = RealPackage.new("host_b", on_host: true, host_tier: :stack,
                            arch_list: ALL_HOST_ARCHS.values)

        for p in [a, b] do
          p.define_singleton_method(:sysroot_fragments) { |gcc_ver = nil|
            inst = find_install(default_ver)
            inst ? [[inst.path / "install" / "bin", "usr/bin"]] : []
          }
        end

        pkgmgr.register(a)
        pkgmgr.register(b)

        with_host_stack(stack) do
          assert pkgmgr.install("host_a")
          assert pkgmgr.install("host_b")
          pkgmgr.refresh
          pkgmgr.compose_stack_sysroot(stack)
        end

        farm = pkgmgr.stack_coords(stack).sysroot / "usr" / "bin"
        assert (farm / "host_a").exist?, "host_a is missing from the sysroot"
        assert (farm / "host_b").exist?, "host_b is missing from the sysroot"
      end
    end
  end
end

# ---------------------------------------------------------------
# A BUILD STARTS FROM ITS SOURCES, whatever is in its staging directory.
#
# Where a build stops, its staging directory stays, for its logs. The next
# build once took that tree for its source, and cleaned it: it patched it
# a second time, or found no source left in it, or no subsources. And
# since the path does not say what the tree was built for, the program in
# it was installed for another architecture, and the check said ok.
#
# The package here does all that a build does to its tree, with the real
# patch(1) and real steps. Each test stops a build of it, by a step that
# fails or an interrupt, and builds again: the state on disk is the one
# that a kill leaves.
# ---------------------------------------------------------------

class TestABuildStartsFromItsSources < Minitest::Test

  include TestHelper

  SUB = SourceRef.new(name: 'sub', url: "https://fake/sub")

  # What is in the archive of each source.
  ARCHIVES = {
    "prog-1.0.0.tgz" => ["main.c", "main\n"],
    "sub-1.0.0.tgz"  => ["sub.c", "sub\n"],
  }.freeze

  PATCH = <<~DIFF
    --- a/main.c
    +++ b/main.c
    @@ -1 +1 @@
    -main
    +main, patched
  DIFF

  # Where a build can stop, in the order in which it gets there.
  STOPS = %i[extracted patched made pruned].freeze

  # The program is made in the source, as make does it: one that is there
  # is not made again. `now` says where a build stops, if it does, and
  # which archive is refused; the copies bound for a build share it.
  class InItsSource < TestHelper::FakePackage

    attr_reader :now

    def initialize(name)
      @now = { stops: nil, refused: nil }
      super
    end

    def expected_files(ver = nil) = [["install/prog", false]]
    def install_impl_internal(dir) = run_build_steps(dir)

    def subsources(ver = default_ver)
      return [Subsource.new(source: SUB, ver: ver, into: "sub")]
    end

    def apply_patches(ver)
      ok = super
      raise Interrupt if now[:stops] == :patched
      return ok
    end

    def stop_at(where) = now[:stops] == where ? [Run(argv: ["false"])] : []

    def build_steps(ver = nil) = [
      Run(argv: ["sh", "-c",
                 "[ -f prog ] || { echo #{default_arch.name}; " \
                 "cat main.c sub/sub.c; } > prog"]),
      *stop_at(:made),
      Mkdir(path: "$INSTALL/install"),
      Copy(from: "prog", to: "$INSTALL/install/prog"),
      Prune(),
      *stop_at(:pruned),
    ]
  end

  # The package, with its patch if it has one, in a toolchain of its own.
  # An archive is not extracted where something is, as the real one would
  # land inside.
  def with_the_package(patch: PATCH)
    reset_pkgmgr!
    pkg = InItsSource.new("prog")
    pkgmgr.register(pkg)
    with_fake_tc do
      with_fake_patches(pkg) do |dir|
        File.write(dir / "0001-main.diff", patch) if patch
        with_real_commands do
          Cache.define_singleton_method(:extract_file) {
            |tarfile, dest = nil, pin: nil|
            file, text = ARCHIVES.fetch(tarfile)
            raise "#{dest} is there" if File.exist?(dest)
            raise Interrupt if file == "sub.c" && pkg.now[:stops] == :extracted
            next false if pkg.now[:refused] == file
            FileUtils.mkdir(dest)
            File.write(File.join(dest, file), text)
            true
          }
          yield pkg
        end
      end
    end
  end

  # A build that goes through, or that stops at `where`.
  def build(pkg, where = nil)
    pkg.now[:stops] = where
    ok = nil
    out = capture_output {
      ok = begin
        pkgmgr.install("prog")
      rescue Interrupt
        false
      end
    }
    assert_equal where.nil?, ok, "stops: #{where.inspect}\n#{out}"
  end

  def left = TC_STAGING / "prog" / "1.0.0"

  # The files of the install, each with what is in it.
  def installed(pkg)
    dir = bound(pkg).install_dir(pkg.default_ver)
    return Dir.glob("**/*", base: dir).select { |f| (dir / f).file? }
              .to_h { |f| [f, File.read(dir / f)] }
  end

  def program(arch, main = "main, patched")
    return { "install/prog" => "#{arch}\n#{main}\nsub\n" }
  end

  def test_a_second_attempt_starts_from_the_sources
    for where in STOPS do
      with_the_package do |pkg|
        build(pkg, where)
        assert left.directory?, "#{where}: nothing was left to start from"
        assert_empty installed(pkg)
        build(pkg)
        assert_equal program("i386"), installed(pkg), "stopped: #{where}"
        refute left.exist?
      end
    end
  end

  # The wrong answer, and not only a build that fails: what is left is
  # complete, and of another architecture. With no patch, since one that
  # is there already stops the build before it can be wrong.
  def test_what_was_left_for_another_arch_is_not_installed
    with_the_package(patch: nil) do |pkg|
      build(pkg, :made)
      assert_match(/\Ai386$/, File.read(left / "prog"))
      with_context(ARCH: ALL_ARCHS["riscv64"], BOARD: "qemu-virt") do
        build(pkg)
        assert_equal program("riscv64", "main"), installed(pkg)
      end
    end
  end

  # An archive that is not what its pin names is not extracted, and the
  # build goes no further, whichever of its sources it is.
  def test_a_source_that_is_not_extracted_is_not_built
    for file in %w[main.c sub.c] do
      with_the_package do |pkg|
        pkg.now[:refused] = file
        capture_output { refute pkgmgr.install("prog"), file }
        refute (left / "prog").exist?, "#{file}: it was built"
        assert_empty installed(pkg)
      end
    end
  end

  # Some sources have files and directories that are read-only.
  def test_what_was_left_goes_whatever_its_modes
    with_the_package do |pkg|
      deep = left / "objects" / "pack"
      FileUtils.mkdir_p(deep)
      File.write(deep / "p.idx", "")
      File.symlink("/nowhere", deep / "link")
      File.chmod(0444, deep / "p.idx")
      File.chmod(0555, deep)
      File.chmod(0000, deep.dirname)
      build(pkg)
      assert_equal program("i386"), installed(pkg)
      refute left.exist?
    ensure
      [deep.dirname, deep].each { |d| File.chmod(0700, d) if d.exist? }
    end
  end

  # What cannot be removed is not built in, nor next to.
  def test_what_was_left_and_cannot_go_stops_the_build
    with_the_package do |pkg|
      FileUtils.mkdir_p(left)
      File.write(left / "theirs", "")
      pkg.define_singleton_method(:remove_tree) { |path|
        raise Errno::EPERM, path.to_s
      }
      out = capture_output { refute pkgmgr.install("prog") }
      assert_match(/left in staging cannot be removed.*#{left}/, out)
      assert_equal ["theirs"], Dir.children(left)
      assert_empty installed(pkg)
    end
  end

  # A signal is an exit like any other, and what it finds under staging
  # stays there. The handler is called, and no signal is sent.
  def test_a_signal_ends_the_build_and_leaves_its_tree
    for sig in %w[INT TERM HUP QUIT] do
      with_the_package do |pkg|
        pkg.define_singleton_method(:install_impl_internal) { |dir|
          FileUtils.mkdir_p(dir / "build")
          Signal.trap(sig, "DEFAULT").call
        }
        _, err = capture_io {
          e = assert_raises(SystemExit) { pkgmgr.install("prog") }
          assert_equal 1, e.status
        }
        assert_match(/Interrupted/, err)
        assert_equal %w[build main.c sub], Dir.children(left).sort
        assert_empty installed(pkg)
      end
    end
  end
end
