# SPDX-License-Identifier: BSD-2-Clause
#
# A PROGRAM OF A BUILD, FROM ITS START TO ITS END.
#
# Everything that a build runs is started here: the steps of a recipe,
# patch, git, tar, the menu of -C, the checks of what was built. One
# place, because what has to be true of a program of a build has to be
# true of each of them, and was not when every caller had its own
# Kernel#system.
#
# WHAT WE STARTED ENDS BEFORE WE DO. A signal to the package manager
# alone -- a kill, a closed terminal -- once left its make running, with
# nobody waiting for it, while the build was undone around it and the
# next one began. Here the program is asked to end, killed if it does
# not, and only when nothing of it is left does the signal do what it
# would have done.
#
# No signal raises anything while a program runs: the handlers take a
# note, and one loop reads it. An exception from a handler can land
# anywhere, between the end of a program and our knowing of it too, and
# then we would signal a number that is somebody else's by now.
#
# A PROGRAM HAS THE TERMINAL, OR A PROCESS GROUP OF ITS OWN. One that
# writes to a log is in a group of its own, so that all that it started
# can be told at once: a shell that is told alone leaves its make
# behind. One that writes where we do is for the user -- the menu of -C,
# a git that asks for a passphrase -- and stays in our group, the one in
# the foreground: a program in another is stopped when it reads the
# terminal. What the terminal tells that group -- Ctrl-C, Ctrl-Z -- we
# pass on to a program that is not in it.
#
# THE LINE is how we know that nothing of it is left: a pipe that all of
# its processes inherit, and nobody writes to. Its end is the end of the
# last of them, on every system and without asking for a single pid.
#
# A SIGKILL is the one signal that we do not hear, and nothing is ended.
# So the programs of a build hold its lock with us (Lock), and who comes
# next waits for them.
#
# test_lint_ambient.rb (R7) names the few that are started elsewhere,
# each with the reason why it is no program of a build, or one that only
# answers a question.
#
require 'tmpdir'
require_relative 'lock'

class Program

  # The signals that end us.
  ENDS = %w[INT TERM HUP QUIT].freeze

  # How long a program has to end when it is asked to, in seconds.
  GRACE = 5

  # The descriptors at which a program finds the line and, from the second
  # on, the locks that we hold (Lock). Not the first free ones: a script of
  # autoconf takes 5 and 6 for itself, and what it had there is closed.
  LINE = 99
  LOCKS = 100

  # The program `argv`, waited for: true when it ended with 0, false
  # when it did not, nil when it could not be started.
  #
  # `env` adds to the environment, and a nil in it takes a variable away;
  # `out` is the open file that gets all of what it prints, and without
  # one the program has our own output; `input` is what it reads.
  def self.run(argv, env: {}, out: nil, input: nil)
    return new(argv, env, nil, out, out, input).run&.success?
  rescue SystemCallError
    return nil
  end

  # The same, and what it printed: its exit status, its output, its
  # errors. `input` is a text. Raises when it cannot be started.
  def self.capture(argv, env: {}, dir: nil, input: "")
    Dir.mktmpdir("pkgmgr-") do |tmp|
      out, err, given = %w[out err in].map { |n| File.join(tmp, n) }
      File.write(given, input)
      st = new(argv, env, dir, out, err, given).run
      return [st&.exitstatus, File.read(out), File.read(err)]
    end
  end

  private_class_method :new

  # [program, name], never a string alone: that one goes through a shell
  # the moment there is a space in it.
  def initialize(argv, env, dir, out, err, input)
    @name = File.basename(argv[0])
    @command = [env, [argv[0], argv[0]], *argv.drop(1)]
    @options = { chdir: dir, out: out, err: err, in: input }.compact
    @options[:pgroup] = true if out
    @noted = []
    @before = {}
  end

  def run
    begin
      ENDS.each { |s| note(s) }
      note("TSTP") if @options.key?(:pgroup)
      start
      until ended? do
        break if (sig = next_note)
        look_again_soon
      end
      stop if sig
    ensure
      @before.each_key { |s| put_back(s) }
      @line&.close
    end

    # One that came while the program ended by itself is still there.
    sig ||= next_note
    hand_over(sig) if sig
    return @status                  # nil if it is still there, killed
  end

  private

  def note(sig)
    @before[sig] = Signal.trap(sig) { @noted << sig }
  end

  def put_back(sig) = Signal.trap(sig, @before[sig])

  # Whether there is a group to signal is what the spawn was told.
  def start
    @line, theirs = IO.pipe
    given = { LINE => theirs }
    Lock.files.each_with_index { |f, i| given[LOCKS + i] = f }
    @pid = Process.spawn(*@command, @options.merge(given))
    @own_group = @options.key?(:pgroup)
  ensure
    theirs&.close
  end

  #
  # THE ONE PLACE THAT SENDS A SIGNAL. Which process it goes to is not for
  # the caller to say: it is the program that the spawn above gave us, or
  # its group, until we have waited for it. Until then no other process
  # can have its number. A 0, a 1 or anything below would be our own group,
  # or everybody.
  #
  def signal(sig)
    if !@pid.is_a?(Integer) || @pid <= 1
      raise "INTERNAL ERROR (a bug in the package manager): no program " \
            "to signal: #{@pid.inspect}"
    end
    Process.kill(@own_group ? "-#{sig}" : sig, @pid)
  rescue Errno::ESRCH, Errno::EPERM
    nil                             # nobody is left there to get it
  end

  # Has the program itself ended? The one place that waits for it, and
  # its number is forgotten there.
  def ended?
    return true if @pid.nil?
    return false if Process.wait(@pid, Process::WNOHANG).nil?
    @status = $?
    @pid = nil
    return true
  end

  # Until the last of its processes ends, or a tenth of a second: what we
  # wait for can also be a note, or a program that leaves a daemon behind.
  def look_again_soon
    return sleep(0.01) if @line.closed?
    @line.close if IO.select([@line], nil, nil, 0.1)
  end

  # The next signal that is to end us, if any was noted. One that was
  # ignored before us still is, as whoever runs us with nohup wants, and
  # after a Ctrl-Z there may be another.
  def next_note
    while (s = @noted.shift) do
      next if @before[s] == "IGNORE"
      # mutation: excluded -- a TERM would stop the tests' worker, not end it
      return s if s != "TSTP"
      pause
    end
    return nil
  end

  # Ctrl-Z: the program stops before us, and goes on after us. We stop as
  # anybody does, by the signal and not by a SIGSTOP: where nobody could
  # wake us up, a session without job control, the system drops it, and
  # the program goes on at once.
  def pause
    signal("STOP") if @pid
    put_back("TSTP")
    Process.kill("TSTP", Process.pid)
    return if @pid.nil?
    note("TSTP")
    signal("CONT")
  end

  def stop
    $stderr.puts "\n*** Stopping #{@name} ***"
    signal("TERM")
    return if gone_in?(GRACE)
    $stderr.puts "*** #{@name} does not end: killed ***"
    signal("KILL")
    gone_in?(1)
  end

  # Is all of it gone, by then? Another signal is a user who does not want
  # to wait. The program is waited for after the line has ended and not
  # before: as long as something is left, its number is still ours.
  def gone_in?(secs)
    deadline = now + secs
    until @line.closed? && ended? do
      return false if next_note
      return false if (deadline - now).negative?
      look_again_soon
    end
    return true
  end

  def now = Process.clock_gettime(Process::CLOCK_MONOTONIC)

  # What the signal would have done, had no program been there.
  def hand_over(sig)
    handler = @before[sig]
    return handler.call(Signal.list[sig]) if handler.respond_to?(:call)
    raise sig == "INT" ? Interrupt.new("") : SignalException.new("SIG#{sig}")
  end
end
