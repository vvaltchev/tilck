# SPDX-License-Identifier: BSD-2-Clause
#
# Tests for resumable downloads. Uses the test HTTP server with
# Range request support to verify all resume scenarios.
#

require 'net/http'
require_relative 'test_helper'
require_relative 'test_http_server'

class TestResumeDownload < Minitest::Test
  include TestHelper

  BODY = "A" * 1000 + "B" * 1000 + "C" * 1000  # 3000 bytes

  def setup
    @server = TestHTTPServer.new
    @waits = stub_net_waits
  end

  def teardown
    @server.stop
    unstub_net_waits
  end

  # Helper: set up a server route that supports Range requests.
  def serve_with_range(path, body)
    @server.route(path) { |req|
      range = req[:headers]["range"]

      if range && range =~ /\Abytes=(\d+)-/
        offset = $1.to_i

        if offset >= body.bytesize
          # Range not satisfiable
          { status: 416, body: "Range Not Satisfiable" }
        else
          slice = body[offset..]
          {
            status: 206,
            body: slice,
            content_type: "application/octet-stream",
            headers: {
              "Content-Range" =>
                "bytes #{offset}-#{body.bytesize - 1}/#{body.bytesize}",
            }
          }
        end
      else
        # No Range header → full download
        {
          status: 200,
          body: body,
          content_type: "application/octet-stream"
        }
      end
    }
    @server.start
  end

  # --- Fresh download (no partial file) ---

  def test_fresh_download_creates_partial_then_moves
    serve_with_range("/file.tar.gz", BODY)

    with_fake_tc do |tc|
      ok = Cache.download_file(@server.url, "file.tar.gz", pin: pin_of(BODY))
      assert ok

      # Final file should exist
      assert (tc / "cache" / "file.tar.gz").file?
      assert_equal BODY, File.read(tc / "cache" / "file.tar.gz")

      # Partial file should be gone (moved to final)
      refute (tc / "cache" / "partial" / "file.tar.gz").exist?
    end
  end

  # --- Resume after partial download ---

  def test_resume_from_partial_file
    serve_with_range("/file.tar.gz", BODY)

    with_fake_tc do |tc|
      # Pre-create a partial file with the first 1000 bytes
      partial_dir = tc / "cache" / "partial"
      FileUtils.mkdir_p(partial_dir)
      File.write(partial_dir / "file.tar.gz", BODY[0, 1000])

      ok = Cache.download_file(@server.url, "file.tar.gz", pin: pin_of(BODY))
      assert ok

      # Final file should have the complete content
      final = File.read(tc / "cache" / "file.tar.gz")
      assert_equal BODY, final
      assert_equal BODY.bytesize, final.bytesize

      # Partial should be cleaned up
      refute (partial_dir / "file.tar.gz").exist?
    end
  end

  # --- Server doesn't support resume (returns 200 instead of 206) ---

  def test_no_resume_support_restarts_download
    # Server always returns 200, ignoring Range header
    @server.route("/file.tar.gz") { |req|
      { status: 200, body: BODY, content_type: "application/octet-stream" }
    }
    @server.start

    with_fake_tc do |tc|
      # Pre-create partial file
      partial_dir = tc / "cache" / "partial"
      FileUtils.mkdir_p(partial_dir)
      File.write(partial_dir / "file.tar.gz", "old partial data")

      ok = Cache.download_file(@server.url, "file.tar.gz", pin: pin_of(BODY))
      assert ok

      # Should have the complete fresh download
      assert_equal BODY, File.read(tc / "cache" / "file.tar.gz")
    end
  end

  # --- Resume with redirect ---

  def test_resume_through_redirect
    @server.route("/old.tar.gz") { |req|
      { status: 302, headers: { "Location" => "/new.tar.gz" } }
    }
    serve_with_range("/new.tar.gz", BODY)

    with_fake_tc do |tc|
      # Partial file for old.tar.gz
      partial_dir = tc / "cache" / "partial"
      FileUtils.mkdir_p(partial_dir)
      File.write(partial_dir / "old.tar.gz", BODY[0, 500])

      ok = Cache.download_file(@server.url, "old.tar.gz", pin: pin_of(BODY))
      assert ok
      assert_equal BODY, File.read(tc / "cache" / "old.tar.gz")
    end
  end

  # --- Range not satisfiable (416) — corrupt partial, restart ---

  def test_416_restarts_download
    serve_with_range("/file.tar.gz", BODY)

    with_fake_tc do |tc|
      # Partial file is LARGER than the remote — triggers 416
      partial_dir = tc / "cache" / "partial"
      FileUtils.mkdir_p(partial_dir)
      File.write(partial_dir / "file.tar.gz", "x" * (BODY.bytesize + 100))

      ok = Cache.download_file(@server.url, "file.tar.gz", pin: pin_of(BODY))
      assert ok
      assert_equal BODY, File.read(tc / "cache" / "file.tar.gz")
    end
  end

  # --- Connection drop mid-download, then resume ---

  def test_drop_then_resume
    call_count = 0
    offsets = []

    @server.route("/file.tar.gz") { |req|
      call_count += 1
      range = req[:headers]["range"]
      offset = 0

      if range && range =~ /\Abytes=(\d+)-/
        offset = $1.to_i
      end

      offsets << offset

      if call_count == 1 && offset == 0
        # First request: send only 500 bytes then drop
        {
          raw_handler: ->(client) {
            client.print "HTTP/1.1 200 OK\r\n"
            client.print "Content-Length: #{BODY.bytesize}\r\n"
            client.print "Accept-Ranges: bytes\r\n"
            client.print "Content-Type: application/octet-stream\r\n"
            client.print "Connection: close\r\n"
            client.print "\r\n"
            client.print BODY[0, 500]
            # Close — simulates connection drop
          }
        }
      else
        # Subsequent request: serve from offset
        if offset > 0 && offset < BODY.bytesize
          slice = BODY[offset..]
          {
            status: 206,
            body: slice,
            content_type: "application/octet-stream",
            headers: {
              "Content-Range" =>
                "bytes #{offset}-#{BODY.bytesize - 1}/#{BODY.bytesize}",
            }
          }
        else
          { status: 200, body: BODY,
            content_type: "application/octet-stream" }
        end
      end
    }
    @server.start

    with_fake_tc do |tc|
      # The first request gets 500 bytes and is cut off. The partial
      # file stays, and the retry asks for the rest of it: the one
      # call ends with the whole file.
      ok = Cache.download_file(@server.url, "file.tar.gz", pin: pin_of(BODY))
      assert ok
      assert_equal [0, 500], offsets
      assert_equal [Cache::Impl::NET_RETRY_DELAYS.first], @waits

      # Complete file
      assert_equal BODY, File.read(tc / "cache" / "file.tar.gz")
      refute (tc / "cache" / "partial" / "file.tar.gz").exist?
    end
  end

  # --- Stopped in the middle, then resumed by the next run ---

  # A progress bar that a Ctrl-C comes after, once `n` bytes have come: they
  # have been written by then.
  class StoppedAfter
    def initialize(n) = @n = n
    def update(total) = total >= @n ? raise(Interrupt) : nil
    def finish = nil
  end

  # The file from a server that sends its first 1000 bytes, and all that is
  # asked for from the second time on. Returns what was asked for.
  def serve_a_part_first
    asked = []
    @server.route("/file.tar.gz") { |req|
      asked << req[:headers]["range"]
      from = asked.last.to_s[/\Abytes=(\d+)-\z/, 1].to_i
      if asked.length == 1
        next { raw_handler: ->(client) {
          client.print "HTTP/1.1 200 OK\r\nConnection: close\r\n"
          client.print "Content-Length: #{BODY.bytesize}\r\n\r\n"
          client.print BODY[0, 1000]
        } }
      end
      if from >= BODY.bytesize
        next { status: 416, body: "",
               headers: { "Content-Range" => "bytes */#{BODY.bytesize}" } }
      end
      { status: 206, body: BODY[from..],
        headers: { "Content-Range" =>
                     "bytes #{from}-#{BODY.bytesize - 1}/#{BODY.bytesize}" } }
    }
    @server.start
    return asked
  end

  def fetch
    return Cache.download_file(@server.url, "file.tar.gz", pin: pin_of(BODY))
  end

  # What is kept is what had come, said in one line, which is no failure;
  # and the next run asks for the rest.
  def test_a_stop_keeps_what_had_come_and_the_next_run_asks_for_the_rest
    asked = serve_a_part_first
    with_fake_tc do |tc|
      partial = tc / "cache" / "partial" / "file.tar.gz"
      out = capture_output {
        ProgressReporter.stub(:new, StoppedAfter.new(1000)) {
          assert_raises(Interrupt) { fetch }
        }
      }
      assert_equal BODY[0, 1000], File.read(partial)
      assert_equal ["INFO: Download interrupted: file.tar.gz. The next run " \
                    "resumes it after the 1000 bytes that are kept\n"],
                   out.lines.grep(/interrupted/i)
      refute_match(/ERROR|failed/i, out)

      capture_output { assert fetch }
      assert_equal [nil, "bytes=1000-"], asked
      assert_equal BODY, File.read(tc / "cache" / "file.tar.gz")
      refute partial.exist?
    end
  end

  # Before the first byte there is nothing to keep, and that is said.
  def test_a_stop_before_the_first_byte
    @server.start
    with_fake_tc do
      out = capture_output {
        Net::HTTP.stub(:start, ->(*, **) { raise Interrupt }) {
          assert_raises(Interrupt) { fetch }
        }
      }
      assert_match(/interrupted: file\.tar\.gz\. Nothing of it had come yet$/,
                   out)
    end
  end

  # A stop can come after the last byte too, before the file has its name. The
  # next run is told that there is nothing more, and has it all.
  def test_a_partial_file_that_is_whole_is_not_asked_for_again
    asked = serve_a_part_first
    asked << "one before"
    with_fake_tc do |tc|
      partial = tc / "cache" / "partial" / "file.tar.gz"
      FileUtils.mkdir_p(partial.dirname)
      File.write(partial, BODY)
      out = capture_output { assert fetch }
      assert_equal ["one before", "bytes=#{BODY.bytesize}-"], asked
      refute_match(/restarting/, out)
      assert_equal BODY, File.read(tc / "cache" / "file.tar.gz")
      refute partial.exist?
    end
  end

  # As long as the right one, and another: the pin says so.
  def test_a_partial_file_as_long_as_the_right_one_is_held_to_the_pin
    asked = serve_a_part_first
    asked << "one before"
    with_fake_tc do |tc|
      partial = tc / "cache" / "partial" / "file.tar.gz"
      FileUtils.mkdir_p(partial.dirname)
      File.write(partial, "x" * BODY.bytesize)
      capture_output { refute fetch }
      refute (tc / "cache" / "file.tar.gz").exist?
      refute partial.exist?
      assert (tc / "cache" / "rejected" / "file.tar.gz").exist?
    end
  end

  # --- Skips download if final file already exists ---

  # The server answers, and counts: a cached file is not asked for.
  def test_skip_if_already_cached
    requests = 0
    @server.route("/file.tar.gz") { |req|
      requests += 1
      { status: 200, body: BODY, content_type: "application/gzip" }
    }
    @server.start

    with_fake_tc do |tc|
      File.write(tc / "cache" / "file.tar.gz", BODY)

      ok = Cache.download_file(@server.url, "file.tar.gz", pin: pin_of(BODY))
      assert ok
      assert_equal 0, requests, "a cached file is not downloaded again"
    end
  end

  # --- Distinct local name with resume ---

  def test_resume_with_distinct_local_name
    serve_with_range("/remote.tar.gz", BODY)

    with_fake_tc do |tc|
      # Partial file uses the LOCAL name
      partial_dir = tc / "cache" / "partial"
      FileUtils.mkdir_p(partial_dir)
      File.write(partial_dir / "local.tar.gz", BODY[0, 1500])

      ok = Cache.download_file(@server.url, "remote.tar.gz", "local.tar.gz",
                               pin: pin_of(BODY))
      assert ok

      assert_equal BODY, File.read(tc / "cache" / "local.tar.gz")
      refute (partial_dir / "local.tar.gz").exist?
    end
  end
end
