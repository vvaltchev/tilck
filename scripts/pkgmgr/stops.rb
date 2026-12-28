# SPDX-License-Identifier: BSD-2-Clause
#
# A STOP IS A NOTE, WHERE SOMETHING IS TO BE DONE WHOLE.
#
# A signal that ends us is heard by a handler, which Ruby calls between any
# two steps of what we do, and what the handler raises comes out there. That
# is right for a run that is to end where it is. It is wrong in the middle
# of what has to be whole: a program that is being waited for, and an old
# install that is being put back. There the handler writes the signal down
# and nothing else. Who is at work reads the notes when it suits (Program),
# or hears them when it is done (Stops.later); and then the signal does what
# it would have done.
#
module Stops

  # The signals that end us.
  ENDS = %w[INT TERM HUP QUIT].freeze

  # The block, in the middle of which no stop comes: one that does is heard
  # right after it.
  def self.later(&block) = Later.new.run(&block)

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

    # One that was ignored before still is, as for whoever runs us with
    # nohup.
    def run
      ENDS.each { |s| note(s) }
      return yield
    ensure
      @before.each_key { |s| put_back(s) }
      sig = @noted.find { |s| @before[s] != "IGNORE" }
      hand_over(sig) if sig
    end
  end

  private_constant :Later
end
