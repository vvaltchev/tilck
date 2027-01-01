# SPDX-License-Identifier: BSD-2-Clause

require 'minitest/autorun'

# Object#stub and Minitest::Mock come from minitest/mock, which older
# minitest releases happened to load from autorun and newer ones do not.
# Require it explicitly: relying on the transitive load made the suite
# pass on the local Ruby and fail on every CI distro image.
require 'minitest/mock'
require 'tmpdir'
require 'fileutils'
require 'pathname'
require 'pty'
require 'set'

# Load the pkgmgr modules (this sets up all global constants).
# Tests that need different constant values use `with_context`.
require_relative '../early_logic'
require_relative '../arch'
require_relative '../version'
require_relative '../package'
require_relative '../dep_resolver'
require_relative '../cache'
require_relative '../package_manager'
require_relative '../system_deps'

#
# A TEST MAY NOT READ THE DEVELOPER'S TOOLCHAIN.
#
# Two tests asked the real tree whether host_python was installed.
# They passed here, where it is, and errored on all six CI images at
# once, where it is not -- and neither one was about installation at
# all: one checked a published bin dir, the other a PATH order. A test
# that consults toolchain5/ is not testing the code, it is reporting
# what this machine last built, and it does so silently until the day
# it runs somewhere else.
#
# So the reading is made impossible rather than discouraged.
# get_install_list and get_installable_list are where every such
# question funnels -- find_install, installed?, install_prefix,
# build_env, python_interpreter, refresh, the whole listing -- so the
# guard sits there and names the caller. with_fake_tc builds a world
# to ask about; with_real_tc is the deliberate opt-out, for a test
# whose subject IS the real tree.
#
REAL_TC = TC

# A test class that judges the SOURCES, or the harness itself, rather
# than the package manager's behaviour: the lint, the Ripper tree's
# self-test, the assertion renderer's, the tables held against
# upstream tarballs. No mutation operator changes what they look at,
# so a run that judges a mutant leaves them out (run_all.rb).
module SourceAudit; end

module NoRealToolchainReads

  @@allowed = false

  def self.allowed? = @@allowed
  def self.allow!(v) = @@allowed = v

  def read_install_list(host)
    NoRealToolchainReads.check!("#{name}.read_install_list")
    return super
  end

  def get_installable_list
    NoRealToolchainReads.check!("#{name}.get_installable_list")
    return super
  end

  def self.check!(what)

    return if @@allowed || TC != REAL_TC

    raise "#{what} would read the real toolchain at #{TC}. A test must " \
          "build the world it asks about: wrap it in with_fake_tc, or in " \
          "with_real_tc when the real tree is the subject."
  end
end

Package.prepend(NoRealToolchainReads)

# The other thing a test must never touch: the machine's package
# manager and the installers that download and run code. The stubbed
# world stands on a machine of its own (with_stubbed_externals); the
# real one refuses to run anything inside a test, since a test that
# reaches it has forgotten the stub -- and on CI, where cargo is
# present and cargo-c is not, `cargo install cargo-c` is what it did.
module NoRealInstallers
  def run(argv)
    raise "a test would run `#{argv.join(' ')}` on this machine. Wrap " \
          "it in with_stubbed_externals, which hands SystemDeps a " \
          "machine on which everything is already installed."
  end
end

SystemDeps::Env.prepend(NoRealInstallers)

# --- the outside world, faked --------------------------------------------
#
# SystemDeps::Env is the only thing in system_deps.rb that runs
# commands, reads PATH or talks to a terminal, so replacing it makes
# every decision there testable without a package manager, a network
# or a tty.

class FakeSysBackend

  attr_reader :id, :queried

  # installed: the packages that are, or :all.
  def initialize(id: :apt, installed: [])
    @id = id
    @installed = installed
    @queried = []
  end

  def name = @id.to_s

  def installed?(pkg)
    @queried << pkg
    return @installed == :all || @installed.include?(pkg)
  end

  def full_install_argv(pkgs, assume_yes: false)
    return ["fakepm", "install", *(assume_yes ? ["-y"] : []), *pkgs]
  end
end

class FakeSysEnv

  attr_accessor :tools, :backend, :answers, :interactive, :ci, :flags,
                :run_result, :on_run
  attr_reader :ran, :asked

  # tools: { "rustc" => { path: "/usr/bin/rustc", ver: "1.66.1" } }
  #        a nil :ver means the binary is there but won't say what it is
  def initialize(tools: {}, backend: nil, answers: [], interactive: true,
                 ci: false, flags: {}, run_result: true)
    @tools = tools
    @backend = backend
    @answers = answers
    @interactive = interactive
    @ci = ci
    @flags = flags
    @run_result = run_result
    @ran = []
    @asked = []
    @on_run = nil
  end

  def which(cmd)
    t = @tools[cmd]
    return t ? t[:path] : nil
  end

  def probe_version(path, flag, re)
    t = @tools.values.find { |v| v[:path] == path }
    return nil if t.nil? || t[:ver].nil?
    return SafeVer(t[:ver])
  end

  def run(argv)
    @ran << argv
    @on_run&.call(argv, self)
    return @run_result
  end

  def ask(q, default: true)
    @asked << q
    return @answers.empty? ? default : @answers.shift
  end

  def interactive? = @interactive
  def in_ci? = @ci
  def env_flag(name) = !!@flags[name]
end


#
# THE REAL PACKAGE SET, AND THE ONLY MOMENT IT IS ALL THERE.
#
# main.rb registers every package as it loads, `require` loads a file
# once, and every test starts with an empty registry (below): after
# the unit lane has run, no later require can put the real packages
# back. So they are taken here, at load, before a single test has had
# the chance to swap in its own -- the same reason test_gcc_prereqs.rb
# and test_no_gating.rb snapshot at load time.
#
require_relative '../main'
REAL_PACKAGES = pkgmgr.all_packages.dup.freeze

#
# EVERY TEST HAS A PACKAGE MANAGER OF ITS OWN.
#
# The process has one, and the order of the tests is another in every run.
# A class had to ask for a new one in its setup, and one that did not ask
# worked with what the test before it had left: one order in about fifty
# failed four tests, and the next run of the same tree passed.
#
# So nobody asks. A new manager is the one that main.rb leaves, with no
# package in it. It is taken and put back whole, and not by a list of what
# to clear, which would have to follow whatever the manager remembers next.
#
module ManagerState

  module_function

  # Everything the manager holds: {instance variable => value}.
  def held
    pm = PackageManager.instance
    return pm.instance_variables.to_h { |v| [v, pm.instance_variable_get(v)] }
  end

  def put(state)
    pm = PackageManager.instance
    for v in pm.instance_variables - state.keys do
      pm.remove_instance_variable(v)
    end
    state.each { |v, value| pm.instance_variable_set(v, value) }
  end

  NEW = held.freeze

  def renew = put(NEW.merge(:@packages => {}))
end

module ANewManagerForEveryTest
  def before_setup
    ManagerState.renew
    super
  end
end

Minitest::Test.prepend(ANewManagerForEveryTest)

require_relative 'laws'
require_relative 'model/bridge'
require 'stringio'

module TestHelper

  # The pin that names `body`, as other/pkg_hashes would spell it.
  def pin_of(body)
    SourcePins.parse_pin("sha256:" + Digest::SHA256.hexdigest(body))
  end

  # Cache's network backoff, replaced until unstub_net_waits by a
  # record of the waits it asked for, which is returned: a download
  # suite that really waited would sleep through the backoff of every
  # failure it exercises. A test that cares how often a download was
  # attempted asserts the record.
  def stub_net_waits
    waits = []
    @saved_net_wait = Cache::Impl.method(:wait_before_retry)
    Cache::Impl.define_singleton_method(:wait_before_retry) { |s|
      waits << s
    }
    return waits
  end

  def unstub_net_waits
    Cache::Impl.define_singleton_method(:wait_before_retry, @saved_net_wait)
  end

  # What the block printed to stdout, where every message goes.
  def capture_output
    out, = capture_io { yield }
    return out
  end

  # Run one command line through Main.main and return [rc, stdout].
  #
  # A command line can exit rather than return, and a test process
  # must survive that: without the rescue, one `exit 1` deep inside an
  # argument check takes the whole suite down with no output at all.
  #
  # The laws (tests/laws.rb) are checked around every run made inside
  # a fake toolchain -- there is no world to read outside one. A test
  # that must switch them off says why: `laws: false, because: "..."`.
  #
  # Nobody is at the terminal, whoever runs the suite and from where; or
  # somebody who says `answer` (Request#answer) to the question of -u.
  def run_cli(*argv, laws: :auto, because: nil, answer: nil)

    argv = argv.flatten.map(&:to_s)
    checking = laws == true || (laws == :auto && TC != REAL_TC)

    if laws == false && because.nil?
      raise ArgumentError, "run_cli(laws: false) needs a because:"
    end

    require_relative '../main'
    before = checking ? Bridge.snapshot : nil

    old = $stdout
    $stdout = StringIO.new

    # A copy: parse_options consumes argv in place, and the laws need
    # the line as it was typed.
    begin
      rc = with_answer(answer) { Main.main(argv.dup) }
    rescue SystemExit => e
      rc = e.status
    ensure
      out = $stdout.string
      $stdout = old
    end

    if checking
      after = Bridge.snapshot
      broken = Laws.check(argv, before, after, answer: answer)
      assert broken.empty?,
             "the command line broke a law:\n" +
             broken.map(&:to_s).join("\n\n") +
             "\n\nit exited with #{rc} and said:\n#{out}"
    end

    return [rc, out]
  end

  # The block with a user at the terminal who types that, or with none.
  def with_answer(answer)
    was = Term.method(:interactive?)
    Term.define_singleton_method(:interactive?) { !answer.nil? }
    typed = "#{Main::ANSWERS.key(answer)}\n"
    with_context(STDIN: StringIO.new(typed)) { yield }
  ensure
    Term.define_singleton_method(:interactive?, was)
  end

  # For a test whose subject really is the installed tree.
  def with_real_tc
    prev = NoRealToolchainReads.allowed?
    NoRealToolchainReads.allow!(true)

    begin
      yield
    ensure
      NoRealToolchainReads.allow!(prev)
    end
  end

  # The real package set registered for the block, and the manager as it
  # was put back after it: the packages, and with them what it had
  # computed from them, the dependency graph for one. Only what is
  # installed is read again, since the block may have changed the tree.
  def with_real_registry
    held = ManagerState.held
    reset_pkgmgr!
    REAL_PACKAGES.each { |p| pkgmgr.register(p) }
    yield
  ensure
    ManagerState.put(held)
    pkgmgr.installs_changed!
  end

  # For the lane whose subject is the installed tree from end to end.
  #
  # The system tests run in this process, after the unit lane, and the
  # world it leaves behind is the one it needed: a registry holding
  # whatever fakes its last test registered, and the guard above,
  # armed. Both are wrong for a lane that uninstalls real packages and
  # installs them again -- one of them raises, and the other, when the
  # registry is merely empty, is worse: host_world_names computes []
  # from it, and the wipe that meant to keep the host world takes it.
  #
  # So the real package set goes back and the guard comes off. Not
  # scoped to a block, unlike with_real_tc: from here on, the real
  # tree is the subject and there is no unit test left to protect.
  def real_world!
    reset_pkgmgr!
    REAL_PACKAGES.each { |p| pkgmgr.register(p) }
    NoRealToolchainReads.allow!(true)
  end

  # Temporarily override top-level constants for the duration of a block.
  # Example: with_context(ARCH: ALL_ARCHS["riscv64"], BOARD: "qemu-virt")
  def with_context(**overrides)
    saved = {}
    old_verbose = $VERBOSE
    $VERBOSE = nil

    overrides.each do |name, value|
      saved[name] = Object.const_get(name)
      Object.send(:remove_const, name)
      Object.const_set(name, value)
    end

    $VERBOSE = old_verbose
    yield
  ensure
    $VERBOSE = nil
    saved.each do |name, value|
      Object.send(:remove_const, name) if Object.const_defined?(name)
      Object.const_set(name, value)
    end
    $VERBOSE = old_verbose
  end

  # A new manager in the middle of a test. At its start there is one
  # already (ANewManagerForEveryTest).
  def reset_pkgmgr! = ManagerState.renew

  # Create a temp toolchain directory tree and run the block with TC
  # and related constants pointing at it. Cleans up on exit.
  # Fixed architecture and GCC version for all tests, so results are
  # deterministic regardless of the user's ARCH= environment variable.
  FAKE_ARCH = ALL_ARCHS["i386"]
  FAKE_GCC_VER = Ver("13.3.0")

  # ...and a fixed host, for the same reason: the one where every package
  # runs, the host stacks too. On any other there is no stack, and no ABI
  # to ask about (host_abi.rb), so a test with a stack in its world would
  # fail there for what the machine is. The distro and the compiler are only
  # names in a path: they stay the machine's.
  FAKE_HOST = {
    HOST_OS: "linux",
    HOST_ARCH: ALL_HOST_ARCHS["x86_64"],
    HOST_OS_ARCH: "linux-x86_64",
  }.freeze

  def with_fake_host = with_context(**FAKE_HOST) { yield }

  # For a class that has no fake toolchain, and asks about the stack.
  module OnTheFakeHost
    def run = with_fake_host { super }
  end

  # The pkgs/ directory of a tier, named the way tests used to name
  # the old HOST_DIR* constants. Everything derives from TC now, so
  # these are conveniences rather than configuration.
  def portable_pkgs = Coords.new(HOST_OS_ARCH, nil, nil).pkgs_dir
  def distro_pkgs   = Coords.new(HOST_OS_ARCH, HOST_DISTRO, nil).pkgs_dir
  def hostcc_pkgs   = Coords.new(HOST_OS_ARCH, HOST_DISTRO, HOST_CC).pkgs_dir
  def stack_pkgs(v) = Coords.new(HOST_OS_ARCH, nil, "gcc-#{v}").pkgs_dir
  def stack_pkgs_at(id) = Coords.new(HOST_OS_ARCH, nil, id.to_s).pkgs_dir

  # Target and noarch package dirs. Tests used to spell these out as
  # tc/"gcc-<ver>"/<arch>/..., which is why a layout change broke
  # forty of them at once.
  def target_pkgs(arch = ARCH, gcc = nil, board = :default)
    gcc ||= arch.gcc_ver
    board = arch.default_board if board == :default
    return Coords.new("tilck-#{arch.name}", board, "gcc-#{gcc}").pkgs_dir
  end

  def noarch_pkgs = Coords.new("noarch", nil, nil).pkgs_dir

  # The directory `dir` as an install, whole, with nothing more said of it:
  # for a test that is about where one is.
  def planted(dir)
    FileUtils.mkdir_p(dir)
    FileUtils.touch(dir / Whole::FILE)
    return dir
  end

  # An installation of `pkg` in the world the test is building.
  #
  # Everything expected_files names is created, because that list is
  # what decides `broken`, and a broken install is invisible to
  # find_install -- so a directory alone answers "not installed" and
  # the test looks like a bug in the code it is exercising.
  #
  #   at:      explicit coordinates (another board, another stack);
  #            default: where the package puts `ver` in this scope
  #   record:  :ok (a record matching the recipe), :changed (one that
  #            does not), :broken (nothing says that it is whole)
  #   origin:  :default or :pinned, what .install says under origin
  #
  def fake_install(pkg, ver = nil, at: nil, record: :ok, origin: :default,
                   mark: :manual, against: {})

    b = bound(pkg)
    ver ||= b.default_ver
    dir = at ? b.pkg_dir_at(at) / b.ver_dirname(ver) : b.install_dir(ver)
    FileUtils.mkdir_p(dir)

    for name, is_dir in b.expected_files(ver) do
      path = dir / name

      if is_dir
        FileUtils.mkdir_p(path)
      else
        FileUtils.mkdir_p(path.dirname)
        FileUtils.touch(path)
        FileUtils.chmod(0755, path)
      end
    end

    InstallRecord.write(dir, name: pkg.name, ver: ver,
                        coords: at || b.coords(ver),
                        default_install: origin == :default,
                        manual: mark == :manual, host: Host.env, stack: nil,
                        against: against)
    pkgmgr.installs_changed!
    pkgmgr.refresh

    case record
    when :ok
      inst = pkgmgr.world.of(pkg.name).find { |i| i.path == dir }
      raise "fake_install: #{dir} is not seen by #{pkg.name}" if inst.nil?
      bound(pkg).write_build_inputs(inst)
    when :changed
      # A record of the CURRENT format naming other sources: changed,
      # not merely from an older scheme.
      Record.write(dir / BuildInputs::FILE,
                   [["format", BuildInputs::FORMAT],
                    ["recipe", "sha256:not-what-it-was-built-from"]])
    when :broken
      nil
    else
      raise ArgumentError, "record: #{record.inspect}"
    end

    pkgmgr.refresh
    return dir
  end

  # A patch directory for `pkg`, in a temporary tree.
  #
  # Tests used to mkdir under the REAL scripts/patches/ and remove the
  # version directory afterwards, which left the package directory
  # behind: an empty scripts/patches/foo/ sat in the source tree, and
  # would have been applied to the next package that took the name.
  # A test has no business writing there at all.
  def with_fake_patches(pkg, ver = "1.0.0")
    Dir.mktmpdir("pkgmgr-patches-") do |root|
      r = Pathname.new(root)
      pkg.define_singleton_method(:patch_root) { r }
      dir = pkg.patch_base(Ver(ver))
      FileUtils.mkdir_p(dir)
      yield dir
    end
  end

  # The environment's scope, as Main would build it with no flags:
  # the shell's ARCH and BOARD (which with_context swaps), and the
  # stack the configuration names (which with_host_stack swaps).
  def scope = pkgmgr.env_scope

  # A package bound to that scope: what a test asking a package about
  # itself means, unless it says another. The world is the manager's,
  # read when asked and not before.
  def bound(pkg) = pkg.at(scope)

  # What HOST_VER_GCC says, for the block: the stack the environment's
  # scope names. Configuration, swapped the way with_context swaps the
  # constants.
  def with_host_stack(ver)
    prev = pkgmgr.instance_variable_get(:@default_stack)
    pkgmgr.default_stack = ver
    yield
  ensure
    pkgmgr.default_stack = prev
  end

  def with_fake_tc
    Dir.mktmpdir("pkgmgr-test-") do |dir|
      tc = Pathname.new(dir)
      FileUtils.mkdir_p(tc / "cache")
      FileUtils.mkdir_p(tc / "staging")

      # Set gcc_ver for all architectures (normally done by main.rb's
      # read_gcc_ver_defaults, which tests don't call).
      saved_gcc_vers = ALL_ARCHS.map { |name, arch| [name, arch.gcc_ver] }
      ALL_ARCHS.each_value { |arch| arch.gcc_ver = FAKE_GCC_VER }

      # Only TC and its two non-install directories need overriding:
      # every install location is derived from TC through Coords, so
      # redirecting the root redirects all of them. Under toolchain4
      # this block had to name five separate path constants, and the
      # day one of them was missed the tests deleted the developer's
      # real sysroot.
      with_context(
        ARCH: FAKE_ARCH,
        BOARD: FAKE_ARCH.default_board,
        DEFAULT_BOARD: FAKE_ARCH.default_board,
        TC: tc,
        TC_CACHE: tc / "cache",
        TC_STAGING: tc / "staging",
        **FAKE_HOST,
      ) do
        yield tc
      end
    ensure
      saved_gcc_vers.each { |name, ver| ALL_ARCHS[name].gcc_ver = ver }
    end
  end

  # The suite's own standard input is `io` for the block: what a user has
  # there, whatever the suite was started with.
  def with_input(io)
    before = STDIN.dup
    STDIN.reopen(io)
    return yield
  ensure
    STDIN.reopen(before)
    before.close
  end

  # ...a terminal. Yields its name, as `tty` says it.
  def on_a_terminal
    PTY.open { |_, tty| with_input(tty) { yield tty.path } }
  end

  # Stub the external I/O boundaries (Cache, run_command, system) so
  # tests can exercise real Package/PackageManager logic without
  # network access or real builds.
  #
  # Cache::download_file / download_git_repo → return true (skip download)
  # Cache::extract_file → create the target directory, return true
  # run_command → return true (or false if in fail_commands set)
  # Like with_stubbed_externals, but run_command is NOT stubbed.
  #
  # Downloads and extraction stay faked -- no network, no tarballs --
  # while everything after them is the real thing: real subprocesses,
  # real exit codes, the real staging directory, the real atomic move.
  # That is the half of an install no unit test reaches, because the
  # ordinary harness answers "did it build?" with a boolean before any
  # of it runs.
  def with_real_commands(&block)
    originals = {
      download_file: Cache.method(:download_file),
      download_git_repo: Cache.method(:download_git_repo),
      extract_file: Cache.method(:extract_file),
    }

    Cache.define_singleton_method(:download_file) {
      |url, remote, local = nil, mirrors: [], pin: nil|
      FileUtils.touch(TC_CACHE / (local || remote))
      true
    }

    Cache.define_singleton_method(:download_git_repo) {
      |url, tarname, tag = nil, dir_name = nil, pin: nil|
      FileUtils.touch(TC_CACHE / tarname)
      true
    }

    Cache.define_singleton_method(:extract_file) {
      |tarfile, newDirName = nil, pin: nil|
      FileUtils.mkdir_p(newDirName || "extracted")
      true
    }

    pm = PackageManager.instance
    originals[:with_cc] = pm.method(:with_cc)
    pm.define_singleton_method(:with_cc) { |arch_name = nil, &blk|
      arch = arch_name ? ALL_ARCHS[arch_name] : ARCH
      dir = Coords.new("tilck-#{arch.name}", arch.default_board,
                       "gcc-#{FAKE_GCC_VER}").pkgs_dir
      FileUtils.mkdir_p(dir)
      blk.call(dir)
    }

    block.call
  ensure
    Cache.define_singleton_method(:download_file, originals[:download_file])
    Cache.define_singleton_method(:download_git_repo,
                                  originals[:download_git_repo])
    Cache.define_singleton_method(:extract_file, originals[:extract_file])
    PackageManager.instance.define_singleton_method(:with_cc,
                                                    originals[:with_cc])
  end

  def with_stubbed_externals(fail_commands: Set.new)
    originals = {}

    # Save originals
    originals[:download_file] = Cache.method(:download_file)
    originals[:download_git_repo] = Cache.method(:download_git_repo)
    originals[:extract_file] = Cache.method(:extract_file)
    originals[:run_command] = method(:run_command)

    # Stub Cache::download_file — pretend the file exists in cache
    Cache.define_singleton_method(:download_file) {
      |url, remote, local = nil, mirrors: [], pin: nil|
      local ||= remote
      FileUtils.touch(TC_CACHE / local)
      true
    }

    # Stub Cache::download_git_repo — same
    Cache.define_singleton_method(:download_git_repo) {
      |url, tarname, tag = nil, dir_name = nil, pin: nil|
      FileUtils.touch(TC_CACHE / tarname)
      true
    }

    # Stub Cache::extract_file — create the version directory
    Cache.define_singleton_method(:extract_file) {
      |tarfile, newDirName = nil, pin: nil|
      newDirName ||= "extracted"
      FileUtils.mkdir_p(newDirName)
      true
    }

    # Stub run_command (top-level method = private method on Object)
    # The same signature as the real one, env: included. A stub that
    # takes fewer arguments than what it replaces passes every test
    # and breaks the moment production uses the argument it does not
    # know about -- which is what a stub is supposed to prevent.
    # A command line that builds does it in the environment of a build
    # (BaseEnv), so every one the suite drives is a check of that.
    Object.send(:define_method, :run_command) { |out, argv, env: nil|
      raise "`#{cmd_to_s(argv)}` in the shell's environment" if !BaseEnv.open?
      cmd = argv.first.to_s
      !fail_commands.include?(cmd)
    }

    # The machine: every tool present at a version nothing asks
    # beyond, every package installed, and nothing ever run. What a
    # plan needs from the host is the host's business, not the
    # stubbed world's.
    originals[:sys_env] = SystemDeps.env
    SystemDeps.env = satisfied_sys_env

    # Stub PackageManager#with_cc — yield the arch dir without
    # requiring a real compiler to be installed.
    pm = PackageManager.instance
    originals[:with_cc] = pm.method(:with_cc)
    pm.define_singleton_method(:with_cc) { |arch_name = nil, &block|
      arch = arch_name ? ALL_ARCHS[arch_name] : ARCH
      arch_dir = Coords.new("tilck-#{arch.name}", arch.default_board,
                            "gcc-#{FAKE_GCC_VER}").pkgs_dir
      FileUtils.mkdir_p(arch_dir)
      block.call(arch_dir)
    }

    yield

  ensure
    # Restore originals
    Cache.define_singleton_method(:download_file, originals[:download_file])
    Cache.define_singleton_method(:download_git_repo,
                                  originals[:download_git_repo])
    Cache.define_singleton_method(:extract_file, originals[:extract_file])
    Object.send(:define_method, :run_command, originals[:run_command])
    SystemDeps.env = originals[:sys_env] if originals.key?(:sys_env)
    pm = PackageManager.instance
    pm.define_singleton_method(:with_cc, originals[:with_cc]) if
      originals[:with_cc]
  end

  # The Tilck stack of the fake world's arch and board, as the real
  # meta-package: what the no-mode run installs, with the fake
  # packages declared default as its members.
  def register_tilck_stack!
    require_relative '../tilck_stack'
    stack = TilckStackPackage.new(FAKE_ARCH, FAKE_ARCH.default_board)
    pkgmgr.register(stack)
    return stack
  end

  def satisfied_sys_env
    tools = Hash.new { |h, cmd|
      h[cmd] = { path: "/stub/bin/#{cmd}", ver: "999.0.0" }
    }
    return FakeSysEnv.new(tools: tools,
                          backend: FakeSysBackend.new(installed: :all),
                          interactive: false, ci: false)
  end

  # A minimal Package subclass for testing. The only overrides are:
  #   - install_impl_internal: creates expected_files (no real build)
  #   - expected_files: configurable list
  #   - default_ver: stable fake version (not in pkg_versions)
  #
  # Everything else (install_impl, get_install_list, installed?,
  # default?, needs_upgrade?) runs the real base class code.
  class FakePackage < Package

    include FileShortcuts
    include FileUtilsShortcuts

    # Class-level install log — records the order of successful installs.
    @@install_log = []
    def self.install_log = @@install_log
    def self.clear_log! = @@install_log.clear

    def initialize(name, dep_list: [], arch_list: ALL_ARCHS.values,
                   on_host: false, is_compiler: false,
                   default: false, board_list: nil,
                   host_os_list: nil, host_arch_list: nil,
                   host_tier: :compiler, source: :default,
                   target_arch: nil, libc: nil, versions: nil,
                   world_root: false, needed_by_tilck: false)
      # versions: the choice the fake DECLARES (installable_versions),
      # for a fake that offers more than its default -- a cross
      # compiler with two GCCs.
      @fake_versions = (versions || []).map { |v| Ver(v.to_s) }
      # world_root: a root of the host world, as host_qemu is: what
      # only it needs is the world, and ALL stops at its edge.
      @fake_world_root = world_root
      # target_arch: makes this fake a CROSS COMPILER, the way
      # GccPackage is one -- its installs carry the target metadata,
      # which is what the listing reads to tell a toolchain from an
      # ordinary package. Without it a fake with is_compiler: true
      # still produces plain installs, so it cannot stand in for one.
      @fake_target_arch = target_arch
      @fake_libc = libc
      # source: :default -> auto-build a fake SourceRef from the name.
      # source: nil      -> explicit no source (for testing vendor/blob-
      #                     style packages with a custom install_impl).
      # source: <ref>    -> caller-provided SourceRef (e.g. to test
      #                     shared sources across packages).
      if source == :default
        source = SourceRef.new(name: name, url: "https://fake/#{name}")
      end
      super(
        name: name,
        source: source,
        on_host: on_host,
        is_compiler: is_compiler,
        host_tier: host_tier,
        arch_list: arch_list,
        dep_list: dep_list,
        host_os_list: host_os_list,
        host_arch_list: host_arch_list,
        default: default,
        board_list: board_list,
        needed_by_tilck: needed_by_tilck,
      )
    end

    def expected_files(ver = nil) = []
    def default_ver = Ver("1.0.0")
    def installable_versions = @fake_versions
    def host_world_root? = @fake_world_root

    # The patches of the repository are for the real packages. A fake
    # that has the name of one, host_gcc, and is built at a version of
    # it, has an empty tree to apply them to. with_fake_patches gives it
    # some.
    def patch_root = Pathname("/nonexistent/patches")

    # The shape every real recipe has: the declared flags reach a
    # command. Only a step can move the digest, so a fixture that
    # varies build_flags to make an install read stale needs one
    # that carries them -- as meson_stack_steps does for real.
    def build_steps(ver = default_ver)
      return [Run(log: "build.log", argv: ["fake-build", *build_flags(ver)])]
    end

    # The same annotation GccPackage applies, for the same reason: an
    # install of a cross compiler has to say what it targets.
    def read_install_list(host) = super.map { |i| annotate_install(i) }

    def annotate_install(i)
      return i if @fake_target_arch.nil?
      return i.with(target_arch: @fake_target_arch, libc: @fake_libc)
    end

    # Match the pattern of real packages: noarch → nil, target → the
    # scope's arch. Host packages defer to the base, where the tier decides
    # between the system compiler and the stack's own.
    def default_cc
      return super if on_host
      return nil if arch_list.nil?
      return scope.arch.gcc_ver
    end

    def install_impl_internal(install_dir)
      @@install_log << name
      true
    end
  end
end
