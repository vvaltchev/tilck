# SPDX-License-Identifier: BSD-2-Clause
#
# A CTRL-C AFTER ANY STEP of what a test runs. The step is a method of a
# module, which is replaced by one that does the same and then calls what
# handles an INT, as Ruby does when one comes. No signal is sent.
#
# For a class that includes TestHelper too.
#
module CtrlC

  # The block, which a Ctrl-C may end: with what it ended, or nil if it went
  # to its end, and what it said. Ruby's own handler is there to begin with,
  # whatever the suite was started with: a shell ignores INT for a command
  # with a &.
  def until_stopped
    before = Signal.trap("INT", "DEFAULT")
    stop = nil
    out = capture_output {
      begin
        @running = true
        yield
      rescue Interrupt, SystemExit => e
        stop = e
      ensure
        @running = false
      end
    }
    return [stop, out]
  ensure
    Signal.trap("INT", before)
  end

  # A Ctrl-C at this very point.
  def ctrl_c
    handler = Signal.trap("INT", "DEFAULT")
    Signal.trap("INT", handler)
    raise Interrupt if !handler.respond_to?(:call)
    handler.call(Signal.list["INT"])
  end

  # The block, with a Ctrl-C right after the call number `n` of of.name while
  # `from` says so. Returns whether that many came.
  def with_ctrl_c_after(of, name, n, from: -> { @running })
    really = of.method(name)
    came = false
    calls = 0
    of.stub(name, ->(*args, **kw, &blk) {
      answer = really.call(*args, **kw, &blk)
      if !came && from.call && (calls += 1) > n
        came = true
        ctrl_c
      end
      answer
    }) { yield }
    return came
  end

  # The block, with one as each call of of.name begins: what the step is to
  # do is not done yet.
  def with_ctrl_c_at_every(of, name)
    really = of.method(name)
    of.stub(name, ->(*args, **kw, &blk) {
      ctrl_c if @running
      really.call(*args, **kw, &blk)
    }) { yield }
  end
end
