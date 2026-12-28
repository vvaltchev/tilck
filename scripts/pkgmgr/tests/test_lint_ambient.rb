# SPDX-License-Identifier: BSD-2-Clause
#
# The package manager reads its inputs through their owners, and
# nowhere else. See tests/lint/ambient.rb for what is checked and why.
#
# Seven lists live here, on purpose, where a reviewer sees them:
#
#   ALLOW   the R1 readers that are supposed to exist, each with the
#           reason. An entry must still name a real method, or the
#           test fails -- an allowlist that outlives its subject is a
#           hole nobody remembers opening.
#
#   R4_ALLOW  the same for R4, the values of the machine.
#
#   R5_ALLOW  the same for R5, the environment of the process.
#
#   R6_ALLOW  the same for R6, its standard input.
#
#   R7_ALLOW  the same for R7, the programs started and the signals sent
#           outside of Program, each as the source spells it: the reason
#           is about that one, and not about the next in the same method.
#
#   R8_ALLOW  the same for R8, who may see a stop on its way.
#
#   R2_PINNED  the partial-key comparisons the tree still has. This
#           list SHRINKS: the identity migration behind InstallSelector
#           converts them, and the pin is what stops a new one from
#           appearing while it does. When it is empty, the pin goes
#           and R2 becomes a plain "none".
#

require_relative 'test_helper'
require_relative 'lint/ambient'

class TestLintAmbient < Minitest::Test

  include SourceAudit

  PKGMGR = Pathname(__dir__).parent

  ALLOW = {
    "early_logic.rb" =>
      "defines ARCH, BOARD and DEFAULT_BOARD; board_bsp there is the " \
      "global pair for the startup check, by design",
    "main.rb#set_gcc_tc_ver" =>
      "the CLI boundary: turns GCC_TC_VER and ARCH into gcc_ver",
    "main.rb#early_checks" =>
      "validates the invocation's BOARD against the BSP tree",

    "scope.rb#self.env" =>
      "builds the environment's Scope from ARCH and BOARD: the one " \
      "place the constants become a value",
    "host.rb#self.env" =>
      "builds the environment's Host from HOST_OS_ARCH, HOST_DISTRO " \
      "and HOST_CC: the one place those constants become a value",
    "layout.rb#vars" =>
      "REPORTS the invocation's ARCH/BOARD to CMake, which compares " \
      "them against its own",
  }.freeze

  # A recipe on this list gives another digest on another kind of
  # machine, which is right where the machine is in the coordinates of
  # the install, or where the build is another one.
  R4_ALLOW = {
    "early_logic.rb" =>
      "defines them, and finds the host's compiler",
    "host.rb#self.env" =>
      "builds the environment's Host: the one place they become a value",
    "package.rb#build_tokens" =>
      "what $HOST_CC and $HOST_CXX stand for while a build runs",

    "cache.rb#extract_verified" =>
      "how this host's tar is called: no step",
    "gcc.rb#<top>" =>
      "the versions upstream has for this host: a source, not a step",
    "gcc.rb#get_installable_list" =>
      "a listing: the arch an installable cross compiler would run on",
    "gcc.rb#self.build_tarname" =>
      "the name of the upstream's file for this host: a source, not a step",
    "host_python.rb#python_triple" =>
      "the name of the upstream's file for this host: a source, not a step",
    "host_python.rb#python_asset" =>
      "the refusal, when upstream has no file for this host",
    "system_deps.rb#extra_bin_dirs" =>
      "where this host's installers put commands: a check, not a step",
    "system_pkgs.rb#detect" =>
      "which package manager this host has: a check, not a step",

    "cargo_build.rb#cargo_triple" =>
      "Rust's name of the machine a :stack package runs on, which is " \
      "the first of its coordinates",
    "ncurses.rb#build_steps" =>
      "--build, the kind of machine a cross build runs on: one tree's " \
      "packages are built on one kind",
    "vim.rb#build_steps" =>
      "--build, as for ncurses; and what a build on macOS has to be told",
    "mtools.rb#build_steps" =>
      "a build on FreeBSD or macOS is another one, and a :distro package " \
      "has the machine in its coordinates",
    "micropython.rb#build_steps" =>
      "a build on macOS is another one, and its steps say so",
    "tcc.rb#build_steps" =>
      "a build on macOS is another one, and its steps say so",
  }.freeze

  # Who may look at the environment of the process, or change it. A new
  # entry is either a question asked of the user before anything is built,
  # or another door into the environment of a build (base_env.rb); a recipe
  # is neither.
  R5_ALLOW = {
    # what is asked, read once, when the package manager starts
    "early_logic.rb#getenv" =>
      "how such a variable is read: an empty one is none",
    "early_logic.rb#<top>" =>
      "ARCH, BOARD and BUILD_PAR, each made a constant",
    "early_logic.rb#get_tc_root" =>
      "TCROOT and TCROOT_PARENT: which toolchain",
    "early_logic.rb#get_host_cc" =>
      "CC and CXX: which compiler of the host $HOST_CC stands for",
    "early_logic.rb#canonical_cmd" =>
      "PATH: where that compiler is",
    "main.rb#set_gcc_tc_ver" => "GCC_TC_VER: which cross compiler",
    "main.rb#main" => "QUIET: what is printed",
    "main.rb#dump_context" => "prints them, for the user to see",
    "main.rb#<top>" => "COVERAGE_DIR: the tests' own",
    "coverage_reporter.rb#branch_list_limit" =>
      "BRANCH_LIST: how long a list of the coverage report is",
    "system_pkgs.rb#which" => "PATH: is a command there",
    "system_pkgs.rb#in_ci?" => "CI: is there anybody to ask",

    # what a build starts from
    "base_env.rb#self.enter" => "takes the shell's away",
    "base_env.rb#self.swapped" => "puts one in the place of the other",
    "base_env.rb#self.from_shell" => "lets in what is on its lists",

    # the doors
    "early_logic.rb#with_saved_env" => "closes each of them",
    "early_logic.rb#prepend_to_global_path" => "PATH, for all of them",
    "package_manager.rb#with_cc" =>
      "the cross compiler, for the packages of a target",
    "package.rb#with_stack_toolchain" =>
      "the stack's compiler, for the packages of a stack",
    "cargo_build.rb#with_cargo_env" => "cargo, for those that use it",
    "build_env.rb#env" =>
      "what the dependencies publish, in front of what is there",
    "cache.rb#<top>" =>
      "how git behaves when it fetches a source: not in a build",
  }.freeze

  # Who may use the standard input, or open a door of BaseEnv. A new entry
  # is a question to the user, or a program for the user; a build has
  # nothing there.
  R6_ALLOW = {
    # what the user is asked
    "term.rb#ask_yes_no" =>
      "a question before anything is built: what the host is missing",
    "term.rb#choose" => "a question before anything is removed",
    "term.rb#interactive?" => "is there anybody to ask",
    "busybox.rb#config_impl" => "-C: the question after the menu",
    "uboot.rb#config_impl" => "-C: the question after the menu",

    # what a program is given
    "program.rb#initialize" => "what its caller says",
    "package.rb#apply_patches" => "patch reads the patch there",
    "recipe.rb#run_argv" => "a text of the recipe's, or an empty one",

    # the doors
    "executor.rb#build" => "a build, all of it",
    "package.rb#configure" => "the menu of -C, on the user's terminal",
    "package.rb#rebuild_from_config" =>
      "a build after the menu: out of the one, and into the other",
    "source_ref.rb#download" => "the fetch of a source, which is no build",
  }.freeze

  # Who may start a program, or send a signal, by itself. What a build runs
  # to do something is Program's. A new entry is a program that no build
  # runs, or one that is asked a question and is gone at once: it writes
  # nothing, so that nothing is lost if it outlives us.
  R7_ALLOW = {
    "program.rb#start" =>
      [["Process.spawn(*@command, @options.merge(given))"], "the place"],
    "program.rb#signal" =>
      [["Process.kill(@own_group ? \"-\#{sig}\" : sig, @pid)"],
       "the place: to what the spawn above gave, and to nothing else"],
    "program.rb#pause" =>
      [["Process.kill(\"TSTP\", Process.pid)"],
       "to ourselves: the Ctrl-Z that we kept until the program had it"],

    # when no build runs
    "early_logic.rb#get_host_distro" =>
      [["`sw_vers -productVersion 2>/dev/null`",
        "`uname -r 2>/dev/null`"],
       "which host this is, asked when the package manager starts"],
    "early_logic.rb#detect_cc_info" =>
      [["`\#{Shellwords.escape(cc)} -v 2>&1`"],
       "which compiler the host has, asked when it starts"],
    "early_logic.rb#total_ram" =>
      [["`sysctl -n hw.memsize 2>/dev/null`",
        "`sysctl -n hw.physmem 2>/dev/null`"],
       "how much memory the host has, asked when it starts"],
    "main.rb#main" =>
      [["exec(RbConfig.ruby, *args)"],
       "-t: the package manager becomes its own test suite"],
    "system_deps.rb#run" =>
      [["system(*argv.map(&:to_s))"],
       "the installer of a system package, before any build"],
    "system_pkgs.rb#run_quiet" =>
      [["system(*argv.map(&:to_s), out: File::NULL, err: File::NULL)"],
       "is a system package there, before any build"],
    "system_pkgs.rb#run_capture" =>
      [["IO.popen([*argv.map(&:to_s), err: File::NULL], &:read)"],
       "which version of it, before any build"],

    # a question
    "cache.rb#capture_git" =>
      [["Open3.capture2(\"git\", *args)"], "the commit of a clone"],
    "cache.rb#process_alive?" =>
      [["Process.kill(0, pid)"],
       "signal 0: is there such a process? None is sent to it"],
    "portability.rb#read_refs" =>
      [["`\#{readelf} -lWd \#{path.to_s.shellescape} 2>/dev/null`"],
       "what an ELF file declares"],
    "portability.rb#resolve_libs" =>
      [["`\#{cmd} 2>/dev/null`"],
       "the loader, told by LD_TRACE_LOADED_OBJECTS to start nothing"],
    "system_libs.rb#resolved_by" =>
      [["IO.popen(BaseEnv.vars, \"ldd "],
       "the libraries that an ELF file finds"],
  }.freeze

  # Who may handle a signal, or rescue a stop. A new entry passes it on, as it
  # was: test_a_stop_is_passed_on.
  R8_ALLOW = {
    "stops.rb" => "the owner",
    "lock.rb#held" =>
      "whose the lock is after a stop: it is not let go, and the stop goes on",
  }.freeze

  R2_PINNED = [].freeze

  # Not identity: the listing GROUPS what it shows by the compiler that
  # built it, and an installable candidate has no coordinates yet (its
  # stack names a cross compiler that may not exist), so the group has
  # to be read off the compiler field. Nothing is selected for action.
  R2_ALLOW = {
    "package_manager.rb#show_status_all" =>
      "display grouping by compiler; candidates carry no coordinates",
    "request.rb#every_arch?" =>
      "a Request's -a, which is a scope or a filter, not an " \
      "installation's arch",
  }.freeze

  # Parsed once for the class, not once per test: 80 files through
  # the parser is a few hundred milliseconds, and eight tests re-doing
  # it was most of the suite's runtime.
  def violations
    @@violations ||= AmbientLint.scan_dir(PKGMGR)
  end

  def of(rule) = violations.select { |v| v.rule == rule }

  def report(list)
    return list.map { |v| "  #{v}" }.join("\n")
  end

  # --- R1 ---------------------------------------------------------------

  def test_r1_ambient_state_is_read_only_by_its_owners
    left = AmbientLint.apply_allowlist(of(:R1), ALLOW)

    assert_empty left,
                 "these read ARCH/BOARD/HOST_VER_GCC directly. Ask " \
                 "scope.arch / board_for / current_host_stack, " \
                 "or add an ALLOW entry with a reason:\n#{report(left)}"
  end

  # --- R4 ---------------------------------------------------------------

  def test_r4_the_machine_is_read_only_by_its_owners
    left = AmbientLint.apply_allowlist(of(:R4), R4_ALLOW)

    assert_empty left,
                 "these read a value of this machine. A recipe names it " \
                 "by a token ($HOST_CC, Package#build_tokens); anything " \
                 "else asks scope.host, or has an R4_ALLOW entry with a " \
                 "reason:\n#{report(left)}"
  end

  # Every entry is still needed: a recipe that reads the machine no
  # more is held to that.
  def test_the_r4_allowlist_shrinks
    seen = of(:R4).flat_map { |v| [v.file, v.where] }
    assert_empty R4_ALLOW.keys - seen, "these read nothing of the machine " \
                                       "any more: remove them"
  end

  # --- R5 ---------------------------------------------------------------

  def test_r5_the_environment_is_used_only_by_its_owners
    left = AmbientLint.apply_allowlist(of(:R5), R5_ALLOW)

    assert_empty left,
                 "these look at the environment of the process. A build " \
                 "starts from BaseEnv's, and what else it needs is said by " \
                 "its recipe (env:) or published by a dependency " \
                 "(build_env); anything else has an R5_ALLOW entry with a " \
                 "reason:\n#{report(left)}"
  end

  def test_the_r5_allowlist_shrinks
    assert_empty R5_ALLOW.keys - of(:R5).map(&:where),
                 "these do not look at the environment any more: remove them"
  end

  # --- R6 ---------------------------------------------------------------

  def test_r6_the_standard_input_is_used_only_by_its_owners
    left = AmbientLint.apply_allowlist(of(:R6), R6_ALLOW)

    assert_empty left,
                 "these use the standard input of the process, or say " \
                 "which one a build has. A program of a build has nothing " \
                 "there (BaseEnv), and what it needs to read is a file " \
                 "that its recipe names; anything else has an R6_ALLOW " \
                 "entry with a reason:\n#{report(left)}"
  end

  def test_the_r6_allowlist_shrinks
    assert_empty R6_ALLOW.keys - of(:R6).map(&:where),
                 "these do not use the standard input any more: remove them"
  end

  # --- R7 ---------------------------------------------------------------

  def test_r7_a_program_is_started_and_signalled_only_by_its_owner
    left = AmbientLint.apply_allowlist(of(:R7), R7_ALLOW)

    assert_empty left,
                 "these start a program, or signal one, by themselves. What " \
                 "a build runs is Program's (Program.run, run_command, a " \
                 "Run step); anything else has an R7_ALLOW entry with a " \
                 "reason:\n#{report(left)}"
  end

  # Each entry is about what it names, all of it and nothing besides: a
  # second program in the same method needs a reason of its own.
  def test_the_r7_allowlist_says_what_is_started
    by = of(:R7).group_by(&:where)
    for key, (starts, _) in R7_ALLOW do
      found = by.fetch(key, []).map(&:text)
      assert_equal starts.length, found.length, "#{key}: #{found}"
      starts.zip(found).each { |s, f| assert_includes f, s, key }
    end
  end

  # "Before any build" is what makes the reasons of system_*.rb good: what
  # a build asks of them is where a command is, and that starts nothing.
  def test_no_build_runs_what_is_for_the_system_s_packages
    runs = /\brun_quiet\b|\brun_capture\b|\benv\.run\b|\bSystemDeps\.\w+/
    asked = AmbientLint.sources(PKGMGR).flat_map { |f|
      next [] if %w[system_deps.rb system_pkgs.rb].include?(f.basename.to_s)
      f.readlines.grep_v(/^\s*#/).flat_map { |l|
        l.scan(runs).map { |what| [f.basename.to_s, what] }
      }
    }
    assert_equal [["cargo_build.rb", "SystemDeps.env"],
                  ["main.rb", "SystemDeps.check_plan"],
                  ["package.rb", "SystemDeps.env"]], asked
  end

  # A test that sends a signal does it through Program, which cannot be told
  # a pid: these run on the machine of whoever runs the suite. The one call
  # of their own is the signal 0 by which a recorder shows that it is there.
  def test_the_tests_of_program_send_no_signal_by_themselves
    sent = %w[test_program.rb program/worker.rb].flat_map { |f|
      AmbientLint.scan_file(PKGMGR / "tests" / f)
                 .select { |v| v.rule == :R7 && v.text =~ /\bkill\b/ }
    }
    assert_equal ["Process.kill(0, @pid)"], sent.map(&:text), report(sent)
  end

  # What the loader is told not to do, it is told in the same method.
  def test_the_loader_is_asked_and_starts_nothing
    src = (PKGMGR / "portability.rb").read
    body = src[/^  def resolve_libs.*?^  end/m]
    assert_match(/^    env = "LD_TRACE_LOADED_OBJECTS=1 "$/, body)
    assert_match(/^    cmd = "\#\{env\}/, body)
  end

  # --- R8 ---------------------------------------------------------------

  def test_r8_a_stop_goes_to_the_end_of_the_run
    left = AmbientLint.apply_allowlist(of(:R8), R8_ALLOW)

    assert_empty left,
                 "these handle a signal, or rescue a stop. It is an exit, " \
                 "and ends the run by itself (Stops.end_the_run): what is " \
                 "to be done on its way out is done in an ensure, and what " \
                 "is to be done whole in Stops.later:\n#{report(left)}"
  end

  def test_the_r8_allowlist_shrinks
    seen = of(:R8).flat_map { |v| [v.file, v.where] }
    assert_empty R8_ALLOW.keys - seen, "these see no stop any more"
  end

  # The one rescue that there is ends by raising what it got.
  def test_a_stop_is_passed_on
    body = (PKGMGR / "lock.rb").read[/^  def held.*?^  end/m]
    assert_equal ["rescue SystemExit, SignalException",
                  "interrupted = true", "raise", "ensure"],
                 body[/rescue.*?ensure/m].lines.map(&:strip)
  end

  # Before anything else is loaded, but for what checks Ruby's version: its
  # text is all that an older one can read.
  def test_a_stop_is_heard_from_the_start
    code = (PKGMGR / "main.rb").readlines.map(&:strip)
                               .reject { |l| l.empty? || l.start_with?("#") }
    assert_equal ["require_relative 'version_check'",
                  "require_relative 'stops'",
                  "Stops.end_the_run if __FILE__ == $0"], code.first(3)
  end

  # --- the lists ----------------------------------------------------------

  def test_the_allowlist_names_things_that_exist
    for key, reason in [*ALLOW, *R2_ALLOW, *R4_ALLOW, *R5_ALLOW,
                        *R6_ALLOW, *R7_ALLOW.transform_values(&:last),
                        *R8_ALLOW] do
      file, meth = key.split("#", 2)
      path = PKGMGR / file

      assert path.file?, "ALLOW names #{file}, which is gone"
      refute reason.to_s.strip.empty?, "ALLOW[#{key}] has no reason"
      next if meth.nil? || meth == "<top>"

      assert_includes AmbientLint.methods_of(path), meth,
                      "ALLOW names #{key}, which no longer exists"
    end
  end

  # --- R2 ---------------------------------------------------------------

  def test_r2_partial_key_comparisons_only_where_pinned
    sites = of(:R2).map(&:where).uniq.sort - R2_ALLOW.keys
    new_ones = sites - R2_PINNED

    assert_empty new_ones,
                 "a NEW comparison on part of a coordinate. Identity is " \
                 "Coords; select installs through it:\n" +
                 report(of(:R2).select { |v| new_ones.include?(v.where) })
  end

  def test_r2_pin_shrinks_but_never_lies
    sites = of(:R2).map(&:where).uniq.sort
    stale = (R2_PINNED + R2_ALLOW.keys) - sites

    assert_empty stale,
                 "these were converted; remove them from R2_PINNED: " \
                 "#{stale.join(', ')}"
  end

  # --- the instrument itself --------------------------------------------

  # A lint that cannot see a planted violation reports nothing, and
  # "nothing" would then read as "clean".
  def test_the_lint_sees_planted_violations
    src = <<~RUBY
      class Thing
        def a(x)
          return BOARD if x == ARCH
        end
        def b(list, cc)
          list.select { |e| e.compiler == cc }
        end
        FLAGS = ["CXX=\#{HOST_CXX_CMD}"]
        def c = ["CC=\#{HOST_CC_CMD}", OS]
        def d = [Write(path: "x", text: ENV["LDFLAGS"]), getenv("CFLAGS", "")]
        def e(base = ENV) = ENV["PATH"] = base["PATH"]
        def f = [@x.run("make", "menuconfig", in: $stdin), Process.wait(x)]
        def g = [STDIN.gets, gets, @file.gets, for x in list do x end]
        def k = Program.run(["a"], env: @x.y(input: 1), input: "b")
        def h = BaseEnv.leave { @door.enter { BaseEnv.enter(:terminal) } }
        def i = [system("a"), `b \#{c}`, %x(d), @x.system("e"), spawn]
        def j(pid)
          exec "a"
          IO.popen(["b"], &:read)
          Open3.capture2e "c"
          ::Process.kill(:TERM, pid)
          Kernel.fork { PTY.spawn("d") }
        end
        def l
          trap("INT") { }
          Signal.trap("TERM", @x.trap)
          yield
        rescue Interrupt
        rescue IOError, SignalException => e
        rescue Stops::Stop, ::SystemExit
        rescue Exception
        rescue SystemCallError, InterruptedByNobody
        rescue => e
        end
      end
    RUBY

    found = AmbientLint.scan_source(src, file: "planted.rb")
    rules = found.map(&:rule).sort

    assert_equal [*[:R1] * 2, :R2, *[:R4] * 3, *[:R5] * 4, *[:R6] * 7,
                  *[:R7] * 10, *[:R8] * 7],
                 rules, found.map(&:to_s).join("\n")
    assert_equal ["planted.rb#a", "planted.rb#a", "planted.rb#b",
                  "planted.rb#<top>", "planted.rb#c", "planted.rb#c",
                  "planted.rb#d", "planted.rb#d", "planted.rb#e",
                  "planted.rb#e", *%w[f g h].flat_map { |m|
                    ["planted.rb##{m}"] * 2
                  }.insert(4, "planted.rb#k"), *["planted.rb#i"] * 4,
                  *["planted.rb#j"] * 6, *["planted.rb#l"] * 7],
                 found.map(&:where)
  end

  # A string is not a read, and a comment is not a read. A grep would
  # flag both; "ARCH=x86" is what linux_headers passes to make.
  def test_strings_and_comments_are_not_reads
    src = "def m\n  # BOARD is not read here\n  [\"ARCH=x86\"]\nend\n"
    assert_empty AmbientLint.scan_source(src)
  end
end
