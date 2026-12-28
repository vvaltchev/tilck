# SPDX-License-Identifier: BSD-2-Clause
#
# What is done whole, whatever signal comes meanwhile (stops.rb).
#
# No signal is sent here: the handler that is there is called, as Ruby does
# when one comes.
#
require_relative 'test_helper'
require_relative '../stops'

class TestStops < Minitest::Test

  ENDS = Stops::ENDS

  # Each signal as it is when nobody has touched it, whatever the suite was
  # started with, and put back after the test.
  def setup
    @before = ENDS.to_h { |s| [s, Signal.trap(s, "DEFAULT")] }
  end

  def teardown
    @before.each { |s, h| Signal.trap(s, h) }
  end

  # What handles `sig` now.
  def handler(sig)
    h = Signal.trap(sig, "DEFAULT")
    Signal.trap(sig, h)
    return h
  end

  def comes(sig) = handler(sig).call(Signal.list[sig])

  def handlers = ENDS.map { |s| handler(s) }

  def test_without_a_stop_it_is_the_block
    assert_equal 7, Stops.later { 7 }
    assert_equal ["DEFAULT"] * 4, handlers
    assert_raises(ArgumentError) { Stops.later { raise ArgumentError } }
    assert_equal ["DEFAULT"] * 4, handlers
  end

  # Heard after the block, by Ruby's own way where nobody handles it, and
  # only the first of them: the others came for the same.
  def test_a_stop_is_heard_after_the_block
    for sig, how in [["INT", Interrupt], ["TERM", SignalException],
                     ["HUP", SignalException], ["QUIT", SignalException]] do
      done = false
      e = assert_raises(how) {
        Stops.later { comes(sig); comes("TERM"); done = true }
      }
      assert done
      assert_equal Signal.list[sig], e.signo
      assert_equal ["DEFAULT"] * 4, handlers
    end
  end

  # What is on its way out already gives way to it.
  def test_a_stop_in_a_block_that_fails
    assert_raises(Interrupt) { Stops.later { comes("INT"); raise "x" } }
  end

  def test_who_handles_it_hears_it_once
    heard = []
    Signal.trap("TERM") { |n| heard << n }
    assert_equal [], Stops.later { comes("TERM"); comes("TERM"); heard.dup }
    assert_equal [Signal.list["TERM"]], heard
  end

  # nohup, and a & in a shell.
  def test_what_is_ignored_stays_ignored
    Signal.trap("HUP", "IGNORE")
    assert_equal 7, Stops.later { comes("HUP"); 7 }
    assert_equal "IGNORE", handler("HUP")
    assert_raises(Interrupt) { Stops.later { comes("HUP"); comes("INT") } }
  end

  # Whole is what is outermost.
  def test_one_inside_of_another
    done = []
    assert_raises(Interrupt) {
      Stops.later {
        Stops.later { comes("INT"); done << :inner }
        done << :outer
      }
    }
    assert_equal %i[inner outer], done
  end
end
