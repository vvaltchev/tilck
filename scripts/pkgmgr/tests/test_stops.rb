# SPDX-License-Identifier: BSD-2-Clause
#
# A stop, from where it comes to the end of the run (stops.rb): what is done
# whole meanwhile, and what is seen of it from outside.
#
# No signal is sent here: the handler that is there is called, as Ruby does
# when one comes. The processes of these tests are the package manager and
# Ruby; they end by themselves, and nothing here is Linux's.
#
require 'socket'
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

  # Who has a list of things to do can ask between two of them.
  def test_whether_one_has_come
    Signal.trap("HUP", "IGNORE")
    seen = []
    assert_raises(Interrupt) {
      Stops.later { |stop|
        seen << stop.came?
        comes("HUP")
        seen << stop.came?
        Stops.later { comes("INT") }
        seen << stop.came?
      }
    }
    assert_equal [false, false, true], seen
  end

  # Only a stop has a last word, and it goes on as it came.
  def test_the_last_word
    said = []
    word = -> { said << :word }
    assert_equal 7, Stops.with_last_word(word) { 7 }
    assert_raises(ArgumentError) {
      Stops.with_last_word(word) { raise ArgumentError }
    }
    assert_raises(SystemExit) { Stops.with_last_word(word) { exit 1 } }
    assert_empty said

    for stop in [Stops::Stop.new, Interrupt.new, SignalException.new("HUP")] do
      e = assert_raises(stop.class) {
        Stops.with_last_word(word) { raise stop }
      }
      assert_same stop, e
    end
    assert_equal [:word] * 3, said
  end

  # A stop is an exit to whoever sees it, and a class of its own.
  def test_a_stop_is_an_exit
    e = assert_raises(Stops::Stop) { raise Stops::Stop }
    assert_kind_of SystemExit, e
    assert_equal 1, e.status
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

# How a stop ends a run, for whoever sees it from outside: with one line and
# with 1, whatever the run was doing.
class TestAStopEndsTheRun < Minitest::Test

  MAIN    = File.join(__dir__, "..", "main.rb")
  STOPS   = File.join(__dir__, "..", "stops.rb")
  PROGRAM = File.join(__dir__, "..", "program.rb")
  AT      = File.join(__dir__, "stops", "at.rb")
  LINE    = "\n*** Interrupted ***\n"

  def setup
    @dir = Dir.mktmpdir("stops-")
    FileUtils.mkdir_p(File.join(@dir, TC.basename, "cache"))
  end

  def teardown
    FileUtils.rm_rf(@dir)
  end

  # A process, begun: what it is given, and the files that get what it says.
  def begun(*argv, **env)
    n = Dir.children(@dir).length
    out, err = %w[out err].map { |f| File.join(@dir, "#{n}.#{f}") }
    pid = Process.spawn(env.transform_keys(&:to_s), *argv,
                        in: File::NULL, out: out, err: err)
    return [pid, out, err]
  end

  # ...and at its end: its exit status, nil if a signal killed it, and that.
  def ended(process)
    pid, out, err = process
    _, status = Process.wait2(pid)
    return [status.exitstatus, File.read(out), File.read(err)]
  end

  # The package manager itself, on a toolchain of its own with nothing in it,
  # stopped at `at`. If it is not, it gets to no network and to no program: it
  # ends there with NOT_STOPPED (stops/at.rb).
  def package_manager(at, *argv, **env)
    return begun(RbConfig.ruby, "-r", AT, MAIN, "-q", *argv,
                 STOP_AT: at, ARCH: "i386", TCROOT_PARENT: @dir,
                 TCROOT: File.join(@dir, TC.basename), **env)
  end

  NOT_STOPPED = 99

  # All of them at once: each is a third of a second of loading.
  def test_wherever_it_comes_it_is_one_line_and_1
    all = [
      ["load zstd.rb", "-l"],
      ["call parse_options", "-l"],
      ["call print_vars", "--print-layout"],
      ["call show_status_all", "-l"],
      ["call judged", "--check-for-updates"],
      ["call show_plan", "-s", "lua", "-d"],
      ["call write_missing_records", "-s", "lua"],
      ["call download", "-s", "lua"],
    ].map { |at, *argv| [at, package_manager(at, *argv)] }

    for at, process in all do
      rc, out, err = ended(process)
      refute_equal NOT_STOPPED, rc, err
      assert_equal [1, LINE], [rc, err], "#{at}\n#{out}"
      refute_match(/ERROR|Could not/, out, at)
    end
  end

  # A stop at a method that nobody has: the package manager goes on to the
  # first thing that it needs for a lua, which is a compiler from the network,
  # and is ended before it asks. Whoever asks is seen, since all that is asked
  # for goes to a proxy, which is a server of ours that hangs up.
  def test_without_its_stop_it_asks_the_network_for_nothing
    asked = 0
    server = TCPServer.new("127.0.0.1", 0)
    hangs_up = Thread.new {
      loop { client = server.accept; asked += 1; client.close }
    }
    proxy = "http://127.0.0.1:#{server.addr[1]}"
    env = { http_proxy: proxy, https_proxy: proxy, no_proxy: "" }

    # An address that is nobody's (RFC 5737), and no name to look up.
    ended(begun(RbConfig.ruby, "-r", "net/http", "-e",
                "Net::HTTP.start('192.0.2.1', 443, use_ssl: true)", **env))
    assert_equal 1, asked, "who asks is not seen"

    rc, out, err = ended(package_manager("call nobody_has_this_name",
                                         "-s", "lua", **env))
    assert_equal 1, asked, "something was asked for\n#{out}"
    assert_equal NOT_STOPPED, rc, "#{out}\n#{err}"
    assert_equal "STOP_AT \"call nobody_has_this_name\" was never reached: " \
                 "the run came to the network, by Net::HTTP#start, and is " \
                 "ended there\n", err
  ensure
    hangs_up&.kill
    server&.close
  end

  # Nor does it start a program, ours or the installer of a system package;
  # and no more so after a stop that somebody made nothing of.
  def test_without_its_stop_it_starts_no_program
    made = File.join(@dir, "made")
    touch = ["touch", made].inspect
    swallowed = "Signal.trap('INT') { }; def here = 1; here; "
    for text, says in {
      "Program.run(#{touch})" =>
        "never reached: the run came to a program, by Process.spawn",
      "system(*#{touch})" =>
        "never reached: the run came to a program, by Kernel#system",
      "#{swallowed}Program.run(#{touch})" =>
        "reached, and nobody stopped: the run came to a program, by Process",
    } do
      rc, _, err = ended(begun(RbConfig.ruby, "-r", AT, "-r", PROGRAM, "-e",
                               text, STOP_AT: "call here"))
      assert_equal NOT_STOPPED, rc, err
      assert_includes err, "STOP_AT \"call here\" was #{says}"
      refute File.exist?(made), text
    end
  end

  # A program that has only what main.rb has of this, for what no command
  # line gets to.
  def program(text, *before)
    return ended(begun(*before, RbConfig.ruby, "-r", STOPS, "-e",
                       <<~RUBY + text))
      Stops.end_the_run
      def comes(sig)
        handler = Signal.trap(sig, "DEFAULT")
        Signal.trap(sig, handler)
        handler.respond_to?(:call) ? handler.call(0) : puts(handler)
      end
    RUBY
  end

  def test_each_of_the_signals
    for sig in Stops::ENDS do
      assert_equal [1, "", LINE], program("comes(#{sig.inspect})"), sig
    end
  end

  # What is done on the way out comes before the line, another stop there
  # changes nothing, and no rescue of a failure is for it.
  def test_the_line_is_the_last_thing
    text = "begin; comes('INT'); rescue => e; puts 'a failure'\n" \
           "ensure; begin; puts 'closed'; comes('TERM'); " \
           "ensure; $stderr.puts 'all of it'; end; end"
    assert_equal [1, "closed\n", "all of it\n#{LINE}"], program(text)
  end

  # Another end is as it was.
  def test_what_is_no_stop
    assert_equal [0, "x\n", ""], program("puts 'x'")
    assert_equal [3, "", ""], program("exit 3")
    rc, _, err = program("raise 'a bug'")
    assert_equal 1, rc
    assert_match(/a bug \(RuntimeError\)/, err)
    refute_match(/Interrupted/, err)
  end

  # Begun by a shell with INT and HUP ignored, as with a & and with nohup.
  def test_what_was_ignored_before_us_stays_so
    rc, out, err = program("%w[INT HUP TERM].each { |s| comes(s) }",
                           "sh", "-c", 'trap "" INT HUP; exec "$@"', "sh")
    assert_equal [1, "IGNORE\nIGNORE\n", LINE], [rc, out, err]
  end
end
