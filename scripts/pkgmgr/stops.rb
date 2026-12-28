# SPDX-License-Identifier: BSD-2-Clause
#
# A STOP: A SIGNAL THAT ENDS US, FROM WHERE IT COMES TO THE END OF THE RUN.
#
# It is an exit, wherever it comes (end_the_run): what is open is closed on
# the way out, by the ensure of whoever opened it, and the run ends with one
# line and with 1. Nobody else makes anything of it. It is no failure of
# what was being done, and is not said to be one.
#
# A STOP IS A NOTE, WHERE SOMETHING IS TO BE DONE WHOLE.
#
# A signal is heard by a handler, which Ruby calls between any two steps of
# what we do, and what the handler raises comes out there. That is right for
# a run that is to end where it is. It is wrong in the middle of what has to
# be whole: a program that is being waited for, and an old install that is
# being put back. There the handler writes the signal down and nothing else.
# Who is at work reads the notes when it suits (Program), or hears them when
# it is done (Stops.later); and then the signal does what it would have done.
#
# test_lint_ambient.rb (R8) keeps it so: no other file handles a signal, or
# rescues what ends us.
#
module Stops

  # The signals that end us.
  ENDS = %w[INT TERM HUP QUIT].freeze

  # What a stop is raised as. An exit, so that Ruby says nothing of it where
  # nobody rescues it, and one of its own, so that it is known at the end.
  class Stop < SystemExit
    def initialize = super(1, "interrupted")
  end

  #
  # HOW A STOP ENDS THE RUN. Called once, by the program itself and before
  # it loads anything else (main.rb), so that there is no moment at which it
  # is not so.
  #
  # The line is the last thing that is done: when it is there the programs
  # have ended, the old install is back and the locks are free. And it is
  # there once, however often Ctrl-C was pressed. A signal that is ignored
  # stays so: by nohup, or by a shell for a command with a &.
  #
  def self.end_the_run
    at_exit {
      next if !$!.is_a?(Stop)
      $stdout.flush
      $stderr.puts "\n*** Interrupted ***"
    }
    ENDS.each { |sig|
      before = Signal.trap(sig) { raise Stop }
      Signal.trap(sig, before) if before == "IGNORE"
    }
  end

  # The block, in the middle of which no stop comes: one that does is heard
  # right after it. The block gets what knows if one has come (came?), for a
  # list of things of which each is to be whole, and not the list.
  def self.later(&block) = Later.new.run(&block)

  # The block; and if a stop ends it, `last_word` on its way out, for what is
  # good to know then. The stop goes on as it came.
  def self.with_last_word(last_word)
    return yield
  rescue Stop, SignalException
    last_word.call
    raise
  end

  private

  # From here on `sig` is written down in @noted. What handled it is kept.
  def note(sig)
    @before[sig] = Signal.trap(sig) { @noted << sig }
  end

  def put_back(sig) = Signal.trap(sig, @before[sig])

  # What the signal would have done, had nobody taken notes.
  def hand_over(sig)
    handler = @before[sig]
    return handler.call(Signal.list[sig]) if handler.respond_to?(:call)
    raise sig == "INT" ? Interrupt.new("") : SignalException.new("SIG#{sig}")
  end

  class Later

    include Stops

    def initialize
      @noted = []
      @before = {}
    end

    def run
      ENDS.each { |s| note(s) }
      return yield(self)
    ensure
      @before.each_key { |s| put_back(s) }
      hand_over(first) if came?
    end

    def came? = !first.nil?

    private

    # One that was ignored before still is, as for whoever runs us with
    # nohup.
    def first = @noted.find { |s| @before[s] != "IGNORE" }
  end

  private_constant :Later
end
