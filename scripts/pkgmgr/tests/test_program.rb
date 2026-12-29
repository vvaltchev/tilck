# SPDX-License-Identifier: BSD-2-Clause
#
# A program of a build, from its start to its end (program.rb).
#
# Real programs, all of them sh and what POSIX has: nothing here is
# Linux's, and the file is meant to be run on FreeBSD and macOS too.
#
# SOME OF THESE TESTS SEND A SIGNAL, on the machine of whoever runs them.
# What keeps them from reaching anything else (TestProgramStops#tell):
#
#   * a signal goes through Program, which has no way to be told a pid.
#     Where a test gives it one by force, Process.kill is replaced by a
#     recorder, which proves first that it is there: by a signal 0, which
#     is none, to a child of the test's that has ended
#     (TestProgramSignals#sent). No pid is made up;
#   * it goes to one process alone, that the test itself started: the
#     test checks that its number is one, above 1, and asks the system
#     whether it is a child of ours that runs, just before;
#   * that process (program/worker.rb) signals the group of a program
#     that it started, by Program too;
#   * every program ends by itself in a few seconds, and that process in
#     twenty, whatever happens.
#
# Each test has a directory of its own, so any number of them run at
# once.
#
require_relative 'test_helper'

# Something waited for, with an end to the wait.
module SoonOrNever

  def now = Process.clock_gettime(Process::CLOCK_MONOTONIC)

  def soon(what, secs = 10)
    till = now + secs
    until yield do
      flunk "not in #{secs} s: #{what}" if now > till
      sleep 0.01
    end
  end
end

class TestProgram < Minitest::Test

  include SoonOrNever

  def setup
    @dir = Pathname(Dir.mktmpdir("program-"))
  end

  def teardown
    FileUtils.rm_rf(@dir)
  end

  def sh(text) = ["sh", "-c", text]

  # What the program prints, in the order in which it does.
  def printed(argv, **opts)
    ok = File.open(@dir / "out", "wb") { |f|
      Program.run(argv, out: f, **opts)
    }
    return [ok, File.read(@dir / "out")]
  end

  def test_it_says_how_the_program_ended
    assert_equal true, Program.run(sh("exit 0"))
    assert_equal false, Program.run(sh("exit 3"))
    assert_nil Program.run([(@dir / "nothing").to_s])
  end

  def test_a_log_gets_the_output_and_the_errors
    assert_equal [true, "a\nb\nc\n"],
                 printed(sh("echo a; echo b >&2; echo c"))
  end

  def test_the_environment_is_added_to_and_taken_from
    ENV["PROGRAM_TEST"] = "ours"
    say = sh('echo "$PROGRAM_TEST ${OTHER-none}"')
    assert_equal [true, "ours none\n"], printed(say)
    assert_equal [true, " x\n"],
                 printed(say, env: { "PROGRAM_TEST" => nil, "OTHER" => "x" })
  ensure
    ENV.delete("PROGRAM_TEST")
  end

  def test_the_input_is_a_file
    File.write(@dir / "in", "given\n")
    assert_equal [true, "given\n"], printed(["cat"], input: (@dir / "in").to_s)
  end

  # A command line is never read by a shell: a name with a space in it is
  # a name.
  def test_a_program_alone_is_not_a_shell_s_line
    prog = @dir / "with a space"
    File.write(prog, "#!/bin/sh\necho \"$#\"\n")
    File.chmod(0755, prog)
    assert_equal [true, "0\n"], printed([prog.to_s])
    assert_nil Program.run(["exit 0"])
  end

  def test_what_is_captured
    env = { "A" => "a" }
    dir = File.realpath(@dir)
    assert_equal [3, "a #{dir} in\n", "err\n"],
                 Program.capture(sh('echo "$A $(pwd) $(cat)"; echo err >&2; ' \
                                    'exit 3'),
                                 env: env, dir: dir, input: "in")
    assert_equal [0, "", ""], Program.capture(["cat"])
    assert_raises(Errno::ENOENT) { Program.capture([(@dir / "no").to_s]) }
  end

  # More than what a pipe holds, on both sides.
  def test_a_long_output_is_captured_whole
    st, out, err = Program.capture(
      sh('i=0; while [ $i -lt 5000 ]; do echo "a line of the output"; ' \
         'echo "a line of the errors" >&2; i=$((i + 1)); done')
    )
    assert_equal [0, 5000 * 21, 5000 * 21], [st, out.length, err.length]
  end

  # Its group: its own when it writes to a log, so that all of it can be
  # told at once, and ours when it has the terminal, which is for the group
  # in the foreground. Ruby is what asks, since a host may have no ps.
  def test_whose_group_a_program_is_in
    say = [RbConfig.ruby, "-e", "puts Process.pid, Process.getpgrp"]
    ok, out = printed(say)
    assert ok
    pid, group = out.split.map(&:to_i)
    assert_equal pid, group
    refute_equal Process.getpgrp, group

    _, out, = Program.capture(say)
    assert_equal 1, out.split.uniq.length

    to = (@dir / "to").to_s
    assert Program.run([RbConfig.ruby, "-e",
                        "File.write(ARGV[0], Process.getpgrp)", to])
    assert_equal Process.getpgrp, File.read(to).to_i
  end

  # A script may take the first descriptors for itself, as every configure
  # does: the line is not among them.
  def test_the_line_is_at_a_number_of_its_own
    ask = "p IO.for_fd(#{Program::LINE}, autoclose: false).stat.pipe?"
    assert_equal [true, "true\n"],
                 printed(sh("exec 5> /dev/null 6>&1 7>&1 8>&1 9>&1; " \
                            "exec #{RbConfig.ruby} -e '#{ask}'"))
  end

  # A daemon that is left behind is not waited for, though it has the line.
  def test_a_program_that_leaves_a_daemon_has_ended
    t0 = now
    assert_equal [true, "x\n"], printed(sh("sleep 3 & echo x"))
    assert_operator now - t0, :<, 2
  end

  # The handlers are ours for as long as a program runs, and no longer.
  def test_the_handlers_are_put_back
    mine = proc { }
    all = [*Program::ENDS, "TSTP"]
    before = all.to_h { |s| [s, Signal.trap(s, mine)] }
    there = -> { all.map { |s| Signal.trap(s, mine) } }
    assert Program.run(["true"])
    assert_equal [mine] * 5, there.call
    assert_equal [true, ""], printed(["true"])
    assert_equal [mine] * 5, there.call
    assert_nil Program.run([(@dir / "nothing").to_s])
    assert_equal [mine] * 5, there.call
  ensure
    before.each { |s, h| Signal.trap(s, h) }
  end
end

# The one function that sends a signal, with Process.kill replaced: what
# would be sent is looked at, and nothing is, whatever the function does.
class TestProgramSignals < Minitest::Test

  # The number of a child of ours that has ended, and that we have waited
  # for: nobody's. A number of our choice would be somebody's.
  def setup
    @pid = Process.spawn("true")
    assert_kind_of Integer, @pid
    assert_operator @pid, :>, 1
    assert_equal @pid, Process.wait(@pid)
    assert_raises(Errno::ECHILD) { Process.wait(@pid, Process::WNOHANG) }
  end

  # A Program that holds `pid` as if it had started it.
  def holding(pid, own_group)
    prog = Program.send(:new, ["x"], {}, nil, nil, nil, nil)
    prog.instance_variable_set(:@pid, pid)
    prog.instance_variable_set(:@own_group, own_group)
    return prog
  end

  # What the block sends, with Process.kill replaced by a recorder that ends
  # as `kill` does. Before the block is called the recorder has to have seen
  # a signal 0 to @pid: were the real one still there, it would find nobody,
  # and the test would end here.
  def sent(kill = ->(*) { 1 })
    out = []
    Process.stub(:kill, ->(*args) { out << args; kill.call(*args) }) {
      begin
        Process.kill(0, @pid)
      rescue Errno::ESRCH, Errno::EPERM
        nil                             # what `kill` says, or the real one
      end
      assert_equal [[0, @pid]], out, "Process.kill is not replaced"
      out.clear
      yield
    }
    return out
  end

  def test_with_no_recorder_nothing_is_called
    Process.define_singleton_method(:stub) { |*, &block| block.call }
    called = false
    e = assert_raises(Minitest::Assertion) { sent { called = true } }
    assert_match(/Process.kill is not replaced/, e.message)
    refute called
  ensure
    Process.singleton_class.send(:remove_method, :stub)
  end

  def test_the_program_or_its_group
    assert_equal [["TERM", @pid]],
                 sent { holding(@pid, false).send(:signal, "TERM") }
    assert_equal [["-KILL", @pid]],
                 sent { holding(@pid, true).send(:signal, "KILL") }
  end

  # Whatever is no program of ours: before the start, after the end, and
  # the numbers that mean many processes.
  def test_nobody_else
    for pid in [nil, 1, 0, -1, -@pid, @pid.to_s, @pid.to_f] do
      for own in [true, false] do
        out = sent {
          e = assert_raises(RuntimeError) {
            holding(pid, own).send(:signal, "TERM")
          }
          assert_match(/no program to signal: #{Regexp.escape(pid.inspect)}/,
                       e.message)
        }
        assert_empty out, "#{pid.inspect} #{own}"
      end
    end
  end

  # Nobody is left there: not an error.
  def test_nobody_there
    for e in [Errno::ESRCH, Errno::EPERM] do
      out = sent(->(*) { raise e }) {
        assert_nil holding(@pid, true).send(:signal, "TERM")
      }
      assert_equal [["-TERM", @pid]], out
    end
  end

  # The number is there from the start to the end that we have seen.
  def test_the_number_is_that_of_the_spawn_until_the_program_is_waited_for
    prog = Program.send(:new, ["sleep", "0.2"], {}, nil, nil, nil, nil)
    pid = -> { prog.instance_variable_get(:@pid) }
    assert_nil pid.call
    prog.send(:start)
    assert_equal false, prog.send(:ended?)
    n = pid.call
    assert_nil Process.wait(n, Process::WNOHANG), "not a child that runs"
    sleep 0.01 until prog.send(:ended?)
    assert_nil pid.call
    assert_equal true, prog.send(:ended?)
    assert_raises(Errno::ECHILD) { Process.wait(n, Process::WNOHANG) }
  end

  # What we make of the notes: the one that was ignored before us still is,
  # a Ctrl-Z stops the program, then us, and goes on, and what is to end us
  # is the answer.
  def test_the_notes_are_read_in_their_order
    prog = holding(@pid, true)
    prog.instance_variable_set(:@before, { "HUP" => "IGNORE",
                                           "TSTP" => "SYSTEM_DEFAULT" })
    prog.instance_variable_get(:@noted).push("HUP", "TSTP", "TERM", "INT")
    out = sent { assert_equal "TERM", prog.send(:next_note) }
    assert_equal [["-STOP", @pid], ["TSTP", Process.pid], ["-CONT", @pid]], out
    assert_kind_of Proc, Signal.trap("TSTP", "SYSTEM_DEFAULT")
    assert_empty sent { assert_equal "INT", prog.send(:next_note) }
    assert_empty sent { assert_nil prog.send(:next_note) }
  ensure
    Signal.trap("TSTP", "SYSTEM_DEFAULT")
  end

  # The program has ended already: there is only us to stop, and nothing of
  # ours stays in the way of the next Ctrl-Z.
  def test_a_ctrl_z_that_comes_with_the_end_is_ours_alone
    prog = holding(nil, true)
    prog.instance_variable_set(:@before, { "TSTP" => "SYSTEM_DEFAULT" })
    prog.instance_variable_get(:@noted).push("TSTP")
    out = sent { assert_nil prog.send(:next_note) }
    assert_equal [["TSTP", Process.pid]], out
    assert_equal "SYSTEM_DEFAULT", Signal.trap("TSTP", "SYSTEM_DEFAULT")
  ensure
    Signal.trap("TSTP", "SYSTEM_DEFAULT")
  end

  # ...and so is any other: it is not lost.
  def test_a_signal_that_comes_with_the_end_is_heard
    heard = []
    before = Signal.trap("TERM") { heard << "TERM" }
    prog = Program.send(:new, ["true"], {}, nil, nil, nil, nil)
    prog.define_singleton_method(:ended?) {
      super().tap { |x| @noted << "TERM" if x }
    }
    assert prog.run.success?
    assert_equal ["TERM"], heard
  ensure
    Signal.trap("TERM", before)
  end

  # Nobody can make one by hand, nor give or ask it a pid.
  def test_what_can_be_asked_of_a_program
    assert_equal %i[capture run], Program.singleton_methods(false).sort
    assert_raises(NoMethodError) { Program.new(["x"], {}, nil, nil, nil, nil) }
    assert_equal %i[run], Program.public_instance_methods(false)
    m = Program.instance_method(:signal)
    assert_equal [[:req, :sig]], m.parameters
  end
end

# The locks that we hold are of what we started too, for as long as we have
# not said that we are done.
class TestProgramHoldsTheLocks < Minitest::Test

  include SoonOrNever

  def setup
    @dir = Dir.mktmpdir("program-")
  end

  def teardown
    FileUtils.rm_rf(@dir)
  end

  # Would another process get the lock now? Asked through a file of its
  # own, which is what makes another holder of us.
  def free?(name)
    File.open(File.join(@dir, "#{name}.lock"), "w") { |f|
      return f.flock(File::LOCK_EX | File::LOCK_NB) == 0
    }
  end

  # A program that ends at once and leaves a daemon, which goes when the file
  # does (end_the_daemon, and in any case the teardown), or in ten seconds.
  def leave_a_daemon
    here = File.join(@dir, "here")
    FileUtils.touch(here)
    text = "( i=0; while [ -e #{here} ] && [ $i -lt 500 ]; do " \
           "sleep 0.02; i=$((i + 1)); done ) & true"
    assert Program.run(["sh", "-c", text], input: File::NULL)
  end

  def end_the_daemon = File.delete(File.join(@dir, "here"))

  def test_done_is_done_whatever_was_left_behind
    assert_equal 7, Lock.held(@dir, "a") { leave_a_daemon; 7 }
    assert free?("a")
    assert_raises(RuntimeError) {
      Lock.held(@dir, "b") { leave_a_daemon; raise "it failed" }
    }
    assert free?("b")
  end

  # A lock taken inside of another: both. And not the one that is no
  # longer held.
  def test_interrupted_it_is_of_whoever_is_left
    for e in [SystemExit, Interrupt] do
      Lock.held(@dir, "before") { }
      assert_raises(e) {
        Lock.held(@dir, "a") {
          Lock.held(@dir, "b", shared: true) { leave_a_daemon; raise e }
        }
      }
      assert_equal [false, false, true], %w[a b before].map { |n| free?(n) }
      assert_empty Lock.files
      end_the_daemon
      soon("the end of the daemon") { free?("a") && free?("b") }
    end
  end

  # Where a program finds them, whatever its scripts do with the first
  # descriptors.
  def test_the_locks_are_at_numbers_of_their_own
    ask = "p [#{Program::LOCKS}, #{Program::LOCKS + 1}].map { |n| " \
          "IO.for_fd(n, autoclose: false).stat.ino }"
    _, out, = Lock.held(@dir, "a") {
      Lock.held(@dir, "b") {
        Program.capture(["sh", "-c",
                         "exec 5> /dev/null 6>&1 7>&1 8>&1 9>&1; " \
                         "exec #{RbConfig.ruby} -e '#{ask}'"])
      }
    }
    inos = %w[a b].map { |n| File.stat(File.join(@dir, "#{n}.lock")).ino }
    assert_equal "#{inos}\n", out
  end
end

# A signal to a package manager alone, while a program of it runs.
class TestProgramStops < Minitest::Test

  include SoonOrNever

  WORKER = File.join(__dir__, "program", "worker.rb")

  def setup
    @dir = Pathname(Dir.mktmpdir("program-"))
    @told = []
  end

  def teardown
    @told.each { |w| over(w) }
    FileUtils.rm_rf(@dir)
  end

  # A line every 0.02 seconds: so many that they last for 4 seconds and more,
  # and no test needs so long. One that waits for the end of its program has
  # it write a few, for a quarter of a second at least, in which it is told
  # what it is to be told.
  MANY = 200
  FEW = 15

  def beat(times = MANY)
    return "i=0; while [ $i -lt #{times} ]; do echo >> beat; sleep 0.02; " \
           "i=$((i + 1)); done"
  end

  # The same from `n` processes, none of which is the program itself.
  def beats(n, times = MANY) = "( #{beat(times)} ) & " * n + "wait; true"

  def argv(dir, command, handlers: "ours", grace: 5, log: "log")
    return [RbConfig.ruby, WORKER, dir.to_s, handlers, grace.to_s, log, command]
  end

  # The worker, started, its program running. A Program itself: it has our
  # output, which it does not use, and so no group of its own.
  def worker(command, dir: @dir, out: nil, **opts)
    w = Program.send(:new, argv(dir, command, **opts), {}, nil, out, out, nil)
    w.send(:start)
    @told << w
    soon("the first line of the program") { (dir / "beat").exist? }
    return w
  end

  # A signal to the worker alone, once we know that it is what we think.
  def tell(w, sig, own_group: false)
    pid = w.instance_variable_get(:@pid)
    assert_kind_of Integer, pid
    assert_operator pid, :>, 1
    assert_nil Process.wait(pid, Process::WNOHANG), "not a child that runs"
    assert_equal own_group, w.instance_variable_get(:@own_group)
    w.send(:signal, sig)
  end

  # It ends by itself, with its program; waited for, so that nothing of a
  # test is there after it.
  def over(w)
    soon("the end of the worker") { w.send(:ended?) }
    return w.instance_variable_get(:@status)
  end

  def said(dir = @dir) = File.read(dir / "said")

  # Did the program write anything once it was over for the worker? And was
  # it ended, or did it come to its own end, with MANY from each process?
  def assert_nothing_left(dir = @dir)
    first, later = File.read(dir / "after").split.map(&:to_i)
    assert_includes 1...MANY, first
    assert_equal first, later, "something of the program still writes"
  end

  def test_all_of_it_ends_and_then_the_signal_is_heard
    all = Program::ENDS.map { |sig|
      Dir.mkdir(@dir / sig)
      [sig, worker(beats(3), dir: @dir / sig)]
    }
    all.each { |sig, w| tell(w, sig) }
    for sig, w in all do
      assert_equal 1, over(w).exitstatus
      assert_equal "\n*** Stopping sh ***\nhandler: #{sig}\n", said(@dir / sig)
      assert_nothing_left(@dir / sig)
    end
  end

  def test_what_does_not_end_is_killed
    w = worker("trap '' TERM; #{beats(3)}", grace: 0.2)
    t0 = now
    tell(w, "TERM")
    assert_equal 1, over(w).exitstatus
    assert_includes 0.2..3, now - t0
    assert_equal "\n*** Stopping sh ***\n*** sh does not end: killed ***\n" \
                 "handler: TERM\n", said
    assert_nothing_left
  end

  # The program ends at once and leaves behind what it had started: that is
  # of the program too, whoever its parent is by now.
  def test_what_the_program_left_behind_is_killed_too
    w = worker("( trap '' TERM; #{beats(2)} ) & #{beats(1)}", grace: 0.2)
    tell(w, "TERM")
    assert_equal 1, over(w).exitstatus
    assert_match(/killed/, said)
    assert_nothing_left
  end

  # The end of the line is not all: this program closed it, and goes on.
  def test_a_program_that_closed_the_line_is_killed_too
    text = "IO.for_fd(#{Program::LINE}).close; trap(:TERM, :IGNORE); " \
           "#{MANY}.times { File.write(%(beat), %(.), mode: %(a)); " \
           "sleep 0.02 }"
    w = worker("exec #{RbConfig.ruby} -e '#{text}'", grace: 0.2)
    tell(w, "TERM")
    assert_equal 1, over(w).exitstatus
    assert_match(/killed/, said)
    assert_nothing_left
  end

  def test_a_second_signal_does_not_wait
    w = worker("trap '' TERM; #{beats(2)}", grace: 60)
    tell(w, "INT")
    soon("the stop") { said.include?("Stopping") }
    tell(w, "TERM")
    assert_equal 1, over(w).exitstatus
    assert_match(/killed \*\*\*\nhandler: INT\n\z/, said)
    assert_nothing_left
  end

  # Nobody handles it: the worker dies of it, after its program.
  def test_a_signal_that_nobody_handles_is_still_what_ends_us
    all = %w[TERM INT].map { |sig|
      Dir.mkdir(@dir / sig)
      [sig, worker(beats(2), dir: @dir / sig, handlers: "none")]
    }
    all.each { |sig, w| tell(w, sig) }
    for sig, w in all do
      assert_equal Signal.list[sig], over(w).termsig
      assert_match(/Stopping sh/, said(@dir / sig))
      assert_nothing_left(@dir / sig)
    end
  end

  # nohup, and what a shell does to INT and QUIT for a command with a &.
  def test_a_signal_that_was_ignored_is
    w = worker(beat(FEW), handlers: "ignored")
    Program::ENDS.each { |s| tell(w, s) }
    assert_equal 0, over(w).exitstatus
    assert_equal "ended: true\n", said
  end

  # It has the terminal, so it is in our group, which is not ours alone to
  # signal: the program is told by its number.
  def test_a_program_on_the_terminal_ends_too
    w = worker(beat, log: "-")
    tell(w, "TERM")
    assert_equal 1, over(w).exitstatus
    assert_equal "\n*** Stopping sh ***\nhandler: TERM\n", said
    assert_nothing_left
  end

  # Nobody hears a SIGKILL, and the program goes on. Whoever wants the lock
  # is told what it waits for, and gets it when nothing writes any more.
  def test_a_killed_one_leaves_its_lock_to_what_still_runs
    w = worker(beats(2, FEW))
    tell(w, "KILL")
    assert_equal Signal.list["KILL"], over(w).termsig
    assert_empty said

    waited, first = nil
    out, = capture_io {
      Lock.held(@dir.to_s, "build", what: "the build") { |x|
        waited = x
        first = (@dir / "beat").size
        sleep 0.1
      }
    }
    assert waited
    assert_equal 2 * FEW, first
    assert_equal 2 * FEW, (@dir / "beat").size
    assert_match(/Waiting for another package manager: the build$/, out)
    assert_match(/a program of an earlier build still runs .* `lsof #{@dir}/,
                 out)
  end

  # Ctrl-Z, as the shell sees it: the worker is a job, a group of its own in
  # our session, with nobody else in it. It stops, and its program with it;
  # both go on when the job does.
  def test_the_program_stops_and_goes_on_with_us
    w = worker(beats(2, FEW), out: File::NULL)
    pid = w.instance_variable_get(:@pid)
    stopped = nil
    tell(w, "TSTP", own_group: true)
    soon("the worker stops") {
      stopped = Process.wait2(pid, Process::WNOHANG | Process::WUNTRACED)
    }
    assert stopped.last.stopped?
    first = (@dir / "beat").size
    assert_operator first, :<, 2 * FEW
    sleep 0.1
    assert_equal first, (@dir / "beat").size

    tell(w, "CONT", own_group: true)
    assert_equal 0, over(w).exitstatus
    assert_equal 2 * FEW, (@dir / "beat").size
    assert_equal "ended: true\n", said
  ensure
    tell(w, "CONT", own_group: true) if w&.instance_variable_get(:@pid)
  end

  # What is typed at a terminal reaches the group in the foreground, where a
  # program with a log is not. The terminal is one of the test's, with
  # nobody on it but the worker.
  def typed(keys, command)
    ended = nil
    r, w, pid = PTY.spawn(*argv(@dir, command))
    soon("the first line of the program") { (@dir / "beat").exist? }
    w.write(keys)
    soon("its end") { ended = Process.wait2(pid, Process::WNOHANG) }
    return ended.last.exitstatus
  ensure
    [r, w].compact.each(&:close)
  end

  def test_ctrl_c_reaches_what_is_not_in_the_foreground
    assert_equal 1, typed("\x03", beats(3))
    assert_equal "\n*** Stopping sh ***\nhandler: INT\n", said
    assert_nothing_left
  end

  # On this terminal there is no shell to wake up what is stopped: Ctrl-Z
  # changes nothing, and above all does not hang the build.
  def test_ctrl_z_does_not_stop_what_nobody_would_wake_up
    assert_equal 0, typed("\x1a", beats(2, FEW))
    assert_equal "ended: true\n", said
    assert_equal 2 * FEW, (@dir / "beat").size
  end
end
