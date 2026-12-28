# SPDX-License-Identifier: BSD-2-Clause
#
# WHAT A BUILD SEES OF THE SHELL THAT STARTED IT.
#
# A CFLAGS, a MAKEFLAGS or a PKG_CONFIG_PATH exported in the shell used to
# reach every build, change what it made, and leave nothing in the record.
# So did the terminal the shell is on, or the lack of one. A build starts
# from BaseEnv now. These tests start real programs, from a shell full of
# such variables and from a terminal, and read what each of them was given;
# that nothing else reads the environment or the standard input is the
# lint's to hold (test_lint_ambient.rb, R5 and R6).
#

require_relative 'test_helper'

class TestBaseEnv < Minitest::Test

  include TestHelper

  # What somebody may have in a shell, and what a build could take for a
  # word of its own.
  HOSTILE = {
    **%w[CFLAGS CXXFLAGS CPPFLAGS LDFLAGS LIBS CPATH C_INCLUDE_PATH
         LIBRARY_PATH LD_LIBRARY_PATH PKG_CONFIG_PATH PKG_CONFIG_LIBDIR
         MAKEFLAGS MAKELEVEL ARCH BOARD CC CXX AR LD NM HOSTCC HOSTCFLAGS
         CROSS_COMPILE KBUILD_OUTPUT DESTDIR PREFIX CONFIG_SITE
         TAR_OPTIONS GZIP POSIXLY_CORRECT PYTHONPATH RUBY_YJIT_ENABLE
         PERL5LIB RUSTFLAGS CARGO_BUILD_TARGET MACOSX_DEPLOYMENT_TARGET
         SDKROOT LANGUAGE LC_MESSAGES GIT_DIR NOBODY_THOUGHT_OF_IT]
      .to_h { |v| [v, "from the shell"] },

    # ...the ones that are let in, or have a value of ours.
    "LANG" => "it_IT.UTF-8", "LC_ALL" => "it_IT.UTF-8",
    "TERM" => "xterm-kitty", "TERMINFO" => "/elsewhere/terminfo",
    "TERMINFO_DIRS" => "/a:/b",
    "GIT_CEILING_DIRECTORIES" => "/elsewhere", "GIT_TERMINAL_PROMPT" => "1",
    "PYTHONNOUSERSITE" => "", "PIP_CONFIG_FILE" => "/elsewhere/pip.conf",
    "PYTHONDONTWRITEBYTECODE" => "",
    "TMPDIR" => "/tmp", "DEVELOPER_DIR" => "/Applications/Xcode",
    "CARGO_HOME" => "/elsewhere/cargo", "RUSTUP_HOME" => "/elsewhere/rustup",
    "https_proxy" => "http://proxy:3128", "NO_PROXY" => "localhost",
    "SSL_CERT_FILE" => "/elsewhere/ca.pem",
  }.freeze

  # What the program that writes its environment down has of its own.
  THE_SHELLS = %w[PWD OLDPWD SHLVL _].freeze

  # The whole of what a build is given, under HOSTILE.
  def expected
    return {
      "PATH" => ENV["PATH"], "HOME" => ENV["HOME"],
      "TMPDIR" => "/tmp", "DEVELOPER_DIR" => "/Applications/Xcode",
      "LANG" => "C.UTF-8", "LC_ALL" => "C.UTF-8", "TERM" => "dumb",
      "GIT_CEILING_DIRECTORIES" => TC.to_s, "GIT_TERMINAL_PROMPT" => "0",
      "PYTHONNOUSERSITE" => "1", "PIP_CONFIG_FILE" => "/dev/null",
      "PYTHONDONTWRITEBYTECODE" => "1",
    }
  end

  # What a program says of its standard input: the name of the terminal, or
  # how much there was to read before the end.
  INPUT = 'if tty -s; then tty; else cat | wc -c | tr -d " "; fi'

  # A package whose build is real programs. Each one writes down what it
  # was given, in a file named for where it was started.
  class Witness < FakePackage

    attr_reader :seen, :config

    def initialize(name, dir, **kw)
      @seen = dir
      super(name, **kw)
    end

    def note(where)
      return ["sh", "-c", "env > #{@seen}/#{where}; " \
                          "{ #{INPUT}; } > #{@seen}/#{where}.input"]
    end

    def install_impl_internal(dir) = run_build_steps(dir)
    def expected_files(ver = nil) = []

    def build_steps(ver = default_ver) = [
      Run(log: "step.log", argv: note("step")),
      Within(env: { "CFLAGS" => "-O2" }, unset: ["HOME"], steps: [
        Run(log: "said.log", argv: note("said")),
      ]),
      Capture(argv: note("capture"), bind: "OUT"),
    ]

    def postconditions(ver = default_ver) = [
      Postcondition::Runs.new(argv: note("check")),
    ]

    def configurable? = true

    # As busybox's and u-boot's: a menu, and the build again.
    def config_impl
      return false if !Program.run(note("configure"))
      File.write(".config", "")
      return rebuild_from_config("a.config") {
        run_command("build.log", note("rebuild"))
      }
    end
  end

  def setup = reset_pkgmgr!

  def in_a_hostile_shell
    before = ENV.to_h
    HOSTILE.each { |k, v| ENV[k] = v }
    return yield
  ensure
    ENV.replace(before)
  end

  # What was written at `where`, less what sh adds to every program.
  def given(pkg, where)
    text = File.read("#{pkg.seen}/#{where}")
    env = text.lines(chomp: true).to_h { |l| l.split("=", 2) }
    return env.reject { |k, _| THE_SHELLS.include?(k) }
  end

  def input_of(pkg, where) = File.read("#{pkg.seen}/#{where}.input").chomp

  # The two things a shell may have there, neither of which is a build's: a
  # terminal, and a file with something in it.
  def from_any_shell
    on_a_terminal { |tty| yield tty }
    Dir.mktmpdir do |d|
      File.write("#{d}/in", "yes\n")
      File.open("#{d}/in") { |f| with_input(f) { yield "4" } }
    end
  end

  def with_witness(**kw)
    Dir.mktmpdir("pkgmgr-seen-") do |d|
      with_fake_tc do
        with_real_commands do
          pkg = Witness.new("witness", d, **kw)
          pkgmgr.register(pkg)
          in_a_hostile_shell { yield pkg }
        end
      end
    end
  end

  # --- a build -----------------------------------------------------------

  def test_no_program_of_a_build_sees_the_shells_variables
    with_witness do |pkg|
      with_fake_patches(pkg) do |patches|
        # `patch` is started by the install flow, and by no step.
        File.write(patches / "a.diff", "")
        bin = "#{pkg.seen}/bin"
        FileUtils.mkdir(bin)
        File.write("#{bin}/patch", "#!/bin/sh\nenv > #{pkg.seen}/patch\n")
        FileUtils.chmod(0755, "#{bin}/patch")
        ENV["PATH"] = "#{bin}:#{ENV["PATH"]}"
        assert_equal 0, run_cli("-s", "witness", "-q")[0]
      end
      assert_equal expected, given(pkg, "patch")
      assert_equal expected, given(pkg, "step")
      assert_equal expected, given(pkg, "capture")
      assert_equal expected, given(pkg, "check")
      assert_equal expected.merge("CFLAGS" => "-O2").except("HOME"),
                   given(pkg, "said")
    end
  end

  # A shell with nothing in it gives a build the same, less what only the
  # shell could say.
  def test_what_the_shell_does_not_have_is_not_there
    with_witness do |pkg|
      home, path = ENV["HOME"], ENV["PATH"]
      before = ENV.to_h
      begin
        ENV.replace({ "PATH" => path })
        assert_equal expected.except("HOME", "TMPDIR", "DEVELOPER_DIR"),
                     BaseEnv.vars
        ENV.replace({ "PATH" => path, "HOME" => home })
        assert_equal 0, run_cli("-s", "witness", "-q")[0]
      ensure
        ENV.replace(before)
      end
      assert_equal expected.except("TMPDIR", "DEVELOPER_DIR"),
                   given(pkg, "step")
    end
  end

  # Nor its terminal, or what else is on its standard input: ncurses'
  # configure asks `tty`, and makes one check more when the answer is no.
  # `patch` has its file there.
  def test_no_program_of_a_build_has_the_shells_input
    from_any_shell do |shells|
      reset_pkgmgr!
      with_witness do |pkg|
        with_fake_patches(pkg) do |patches|
          File.write(patches / "a.diff", "the patch")
          bin = "#{pkg.seen}/bin"
          FileUtils.mkdir(bin)
          File.write("#{bin}/patch", "#!/bin/sh\ncat > #{pkg.seen}/patch\n")
          FileUtils.chmod(0755, "#{bin}/patch")
          ENV["PATH"] = "#{bin}:#{ENV["PATH"]}"
          assert_equal 0, run_cli("-s", "witness", "-q")[0]
        end
        assert_equal "the patch", File.read("#{pkg.seen}/patch")
        for where in %w[step said capture check] do
          assert_equal "0", input_of(pkg, where), where
        end
        assert_equal shells, `#{INPUT}`.chomp, "and it is the shell's, after"
      end
    end
  end

  # The fetch of a source is no part of the build: it has the user's proxy
  # and keys to use, and a pin to answer to.
  def test_a_source_is_fetched_in_the_shells_environment
    with_witness do |pkg|
      seen = input = nil
      Cache.define_singleton_method(:download_file) {
        |url, remote, local = nil, mirrors: [], pin: nil|
        seen, input = ENV.to_h, `#{INPUT}`.chomp
        FileUtils.touch(TC_CACHE / (local || remote))
        true
      }
      shell = ENV.to_h
      on_a_terminal do |tty|
        assert_equal 0, run_cli("-s", "witness", "-q")[0]
        assert_equal tty, input
      end
      assert_equal shell, seen
      assert_equal shell, ENV.to_h, "and it is the shell's again, after"
      assert_equal expected, given(pkg, "step"), "and the build's, inside"
    end
  end

  # An install is recorded by its recipe: the same from any shell.
  def test_the_record_is_the_same_from_any_shell
    records = [false, true].map { |hostile|
      reset_pkgmgr!
      with_witness do |pkg|
        # Both write to the same place, or the recipe would say another.
        pkg.define_singleton_method(:seen) { "/tmp" }
        pkg.define_singleton_method(:note) { |where| ["true", where] }
        run = -> { assert_equal 0, run_cli("-s", "witness", "-q")[0] }
        if hostile then run.call
        else
          shell = ENV.to_h
          HOSTILE.each_key { |k| ENV.delete(k) }
          begin run.call ensure ENV.replace(shell) end
        end
        File.read(pkgmgr.world.of("witness")[0].path / BuildInputs::FILE)
      end
    }
    assert_equal records[0], records[1]
  end

  # --- -C ----------------------------------------------------------------

  # menuconfig draws on the user's terminal, so it has it and is told which
  # one that is; for the rest it is a build.
  def test_configure_has_the_terminal_and_nothing_else
    with_witness do |pkg|
      fake_install(pkg)
      on_a_terminal do |tty|
        assert_equal true, bound(pkg).configure
        assert_equal tty, input_of(pkg, "configure")
        assert_equal tty, `tty`.chomp
      end
      assert_equal expected.merge(
        "TERM" => "xterm-kitty", "TERMINFO" => "/elsewhere/terminfo",
        "TERMINFO_DIRS" => "/a:/b"
      ), given(pkg, "configure")
    end
  end

  # The build that follows the menu is one like any other.
  def test_what_configure_builds_again_does_not_have_the_terminal
    with_witness do |pkg|
      fake_install(pkg)
      on_a_terminal { assert_equal true, bound(pkg).configure }
      assert_equal "0", input_of(pkg, "rebuild")
      assert_equal expected, given(pkg, "rebuild")
      refute BaseEnv.open?
    end
  end

  # --- the doors ---------------------------------------------------------

  # The cross compiler's variables are with_cc's, the whole of them, and
  # over the ones a build starts from.
  def test_a_target_package_gets_the_cross_compiler_and_no_more
    with_fake_tc do
      cc = FakePackage.new("gcc-i386-musl", on_host: true, is_compiler: true,
                           host_tier: :portable, target_arch: FAKE_ARCH)
      cc.define_singleton_method(:default_ver) { FAKE_GCC_VER }
      pkgmgr.register(cc)
      bin = fake_install(cc) / "bin"
      FileUtils.mkdir_p(bin)
      in_a_hostile_shell do
        got = BaseEnv.enter { pkgmgr.with_cc("i386") { ENV.to_h } }
        pre = "#{FAKE_ARCH.gcc_tc}-linux-"
        assert_equal expected.merge(
          "PATH" => "#{bin}:#{ENV["PATH"]}", "CC" => pre + "gcc",
          "CXX" => pre + "g++", "AR" => pre + "ar", "NM" => pre + "nm",
          "RANLIB" => pre + "ranlib", "CROSS_PREFIX" => pre,
          "CROSS_COMPILE" => pre
        ), got
      end
    end
  end

  # cargo fetches while it builds, so the network is let in for it: for it
  # alone, and nothing that says how to compile.
  def test_cargo_gets_the_way_to_the_network
    host = Object.new.extend(CargoBuild)
    host.define_singleton_method(:rust_tools) { ["/r/bin/cargo", "/r/rustc"] }
    host.define_singleton_method(:stack_toolchain_bins) { ["/s/bin", "/b"] }
    in_a_hostile_shell do
      got = BaseEnv.enter { host.with_cargo_env { ENV.to_h } }
      assert_equal expected.merge(
        "PATH" => "/r/bin:#{ENV["PATH"]}",
        "RUSTFLAGS" => "-C linker=/s/bin/gcc",
        "CARGO_HOME" => "/elsewhere/cargo",
        "RUSTUP_HOME" => "/elsewhere/rustup",
        "https_proxy" => "http://proxy:3128", "NO_PROXY" => "localhost",
        "SSL_CERT_FILE" => "/elsewhere/ca.pem"
      ), got
      BaseEnv.enter {
        host.with_cargo_env { }
        assert_equal expected, ENV.to_h, "closed behind it"
      }
    end
  end

  # --- the environment itself --------------------------------------------

  def test_the_shells_environment_comes_back
    in_a_hostile_shell do
      shell = ENV.to_h
      refute BaseEnv.open?
      BaseEnv.enter {
        assert BaseEnv.open?
        ENV["CC"] = "ours"
        assert_equal shell, BaseEnv.leave {
          refute BaseEnv.open?
          ENV.to_h
        }
        assert BaseEnv.open?
        assert_equal expected.merge("CC" => "ours"), ENV.to_h
        assert_equal expected, BaseEnv.vars, "what it started from"
      }
      assert_equal shell, ENV.to_h
      assert_raises(RuntimeError) { BaseEnv.enter { raise "a build failed" } }
      assert_equal shell, ENV.to_h
      refute BaseEnv.open?
      assert_equal shell, BaseEnv.leave { ENV.to_h }, "outside of a build"
    end
  end

  # What the user typed is there for the question that comes next, a build
  # in between or not, and one that failed too.
  def test_the_shells_input_comes_back
    IO.pipe do |r, w|
      w.write("one\ntwo\nthree\n")
      w.close
      with_input(r) do
        assert_equal "one\n", STDIN.gets
        BaseEnv.enter { assert_equal "0", `#{INPUT}`.chomp }
        assert_equal "two\n", STDIN.gets
        assert_raises(RuntimeError) { BaseEnv.enter { raise "it failed" } }
        assert_equal "three\n", STDIN.gets
      end
    end
    on_a_terminal do |tty|
      BaseEnv.enter {
        assert_equal "0", `#{INPUT}`.chomp
        assert_equal tty, BaseEnv.leave { `tty`.chomp }
        assert_equal "0", `#{INPUT}`.chomp
      }
      assert_equal tty, `tty`.chomp
      assert_equal tty, BaseEnv.enter(:terminal) { `tty`.chomp }
    end
  end

  def test_a_build_is_not_started_by_a_build
    e = assert_raises(RuntimeError) { BaseEnv.enter { BaseEnv.enter { } } }
    assert_match(/a build started by a build/, e.message)
    refute BaseEnv.open?
  end

  def test_every_variable_let_in_has_a_reason
    said = [BaseEnv::LET_IN, *BaseEnv::BESIDES.values]
    assert said.all? { |l| l.values.all? { |why| why.length > 10 } }
    names = said.flat_map(&:keys) + BaseEnv::FIXED.keys
    assert_equal ["TERM"], names.tally.select { |_, n| n > 1 }.keys,
                 "one owner each; the terminal's name is ours in a build"
  end

  # What a binary links is asked in one environment, whoever asks: an
  # LD_LIBRARY_PATH in the shell of the check would find other files than
  # the build did, and the install would never be current.
  def test_the_hosts_libraries_are_asked_for_as_a_build_would
    skip "no ldd here" if `which ldd 2>/dev/null`.empty?
    Dir.mktmpdir do |d|
      FileUtils.mkdir_p("#{d}/install")
      FileUtils.cp("/bin/true", "#{d}/install/true")
      ask = -> { SystemLibs.of_install(Pathname("#{d}/install")) }
      libs = ask.call
      libc = libs.keys.find { |f| File.basename(f).start_with?("libc.") }
      FileUtils.cp(libc, "#{d}/libc.so.6")
      with_saved_env(["LD_LIBRARY_PATH"]) do
        ENV["LD_LIBRARY_PATH"] = d
        assert_match(/#{d}/, `ldd #{d}/install/true`, "the shell's answer")
        assert_equal libs, ask.call
        assert_equal libs, BaseEnv.enter { ask.call }
      end
    end
  end
end
