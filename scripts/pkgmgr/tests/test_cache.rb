# SPDX-License-Identifier: BSD-2-Clause
#
# Tests for the Cache module: download_file, extract_file, and the
# HTTP download internals. Uses a real in-process HTTP server and
# real temp directories — no mocking of the cache code itself.
#

require_relative 'test_helper'
require_relative 'test_http_server'
require_relative 'stops/ctrl_c'

class TestCacheDownloadFile < Minitest::Test
  include TestHelper

  def setup
    @server = TestHTTPServer.new
    @body = "fake tarball content for testing"
    @waits = stub_net_waits
  end

  def teardown
    @server.stop
    unstub_net_waits
  end

  def test_download_success
    @server.route("/pkg-1.0.tar.gz") { |req|
      { status: 200, body: @body, content_type: "application/gzip" }
    }
    @server.start

    with_fake_tc do |tc|
      ok = Cache.download_file(@server.url, "pkg-1.0.tar.gz",
                               pin: pin_of(@body))
      assert ok
      assert (tc / "cache" / "pkg-1.0.tar.gz").file?
      assert_equal @body, File.read(tc / "cache" / "pkg-1.0.tar.gz")
    end
  end

  def test_download_with_distinct_local_name
    @server.route("/remote.tar.gz") { |req|
      { status: 200, body: @body, content_type: "application/gzip" }
    }
    @server.start

    with_fake_tc do |tc|
      ok = Cache.download_file(@server.url, "remote.tar.gz", "local.tar.gz",
                               pin: pin_of(@body))
      assert ok
      assert (tc / "cache" / "local.tar.gz").file?
      refute (tc / "cache" / "remote.tar.gz").exist?
    end
  end

  # The server answers, and counts: a server never started still holds
  # its listening socket, so a download attempted against it would hang
  # on a reply that never comes instead of failing.
  def test_download_skips_if_cached
    requests = 0
    @server.route("/pkg-1.0.tar.gz") { |req|
      requests += 1
      { status: 200, body: @body, content_type: "application/gzip" }
    }
    @server.start

    with_fake_tc do |tc|
      # Pre-create the file in cache, as the pin names it
      File.write(tc / "cache" / "pkg-1.0.tar.gz", @body)

      ok = Cache.download_file(@server.url, "pkg-1.0.tar.gz",
                               pin: pin_of(@body))
      assert ok
      assert_equal 0, requests, "a cached file is not downloaded again"
      # ...and the cache now records what it checked.
      assert_equal pin_of(@body).to_s, Cache::Hashes.of("pkg-1.0.tar.gz")
    end
  end

  def test_a_cached_file_that_is_not_what_the_pin_names_is_fetched_again
    @server.route("/pkg-1.0.tar.gz") { |req|
      { status: 200, body: @body, content_type: "application/gzip" }
    }
    @server.start

    with_fake_tc do |tc|
      File.write(tc / "cache" / "pkg-1.0.tar.gz", "something else")
      out = capture_output {
        assert Cache.download_file(@server.url, "pkg-1.0.tar.gz",
                                   pin: pin_of(@body))
      }
      assert_equal @body, File.read(tc / "cache" / "pkg-1.0.tar.gz")
      assert_equal "something else",
                   File.read(tc / "cache" / "rejected" / "pkg-1.0.tar.gz")
      assert_match(/set aside as rejected\/pkg-1.0.tar.gz: not what/, out)
    end
  end

  def test_a_cached_file_whose_bytes_moved_is_damaged_and_fetched_again
    @server.route("/pkg-1.0.tar.gz") { |req|
      { status: 200, body: @body, content_type: "application/gzip" }
    }
    @server.start

    with_fake_tc do |tc|
      File.write(tc / "cache" / "pkg-1.0.tar.gz", @body)
      Cache::Hashes.record("pkg-1.0.tar.gz", pin_of(@body))
      File.write(tc / "cache" / "pkg-1.0.tar.gz", "bit rot")
      out = capture_output {
        assert Cache.download_file(@server.url, "pkg-1.0.tar.gz",
                                   pin: pin_of(@body))
      }
      assert_match(/its bytes moved since it was placed/, out)
      assert_equal @body, File.read(tc / "cache" / "pkg-1.0.tar.gz")
      assert_equal pin_of(@body).to_s, Cache::Hashes.of("pkg-1.0.tar.gz")
    end
  end

  # Deleted by hand, and the pin moved on meanwhile -- the upstream
  # re-rolled the file: the next download is the file the pin names
  # now, and the record of the one that is gone does not call it
  # damaged. It is recorded in that one's place.
  def test_a_file_deleted_by_hand_is_fetched_by_its_pin_and_recorded_afresh
    body = @body
    @server.route("/pkg-1.0.tar.gz") { |req|
      { status: 200, body: body, content_type: "application/gzip" }
    }
    @server.start

    with_fake_tc do |tc|
      assert Cache.download_file(@server.url, "pkg-1.0.tar.gz",
                                 pin: pin_of(@body))
      FileUtils.rm(tc / "cache" / "pkg-1.0.tar.gz")
      body = "re-rolled"

      out = capture_output {
        assert Cache.download_file(@server.url, "pkg-1.0.tar.gz",
                                   pin: pin_of(body))
      }
      refute_match(/damaged/, out)
      assert_equal body, File.read(tc / "cache" / "pkg-1.0.tar.gz")
      assert_equal pin_of(body).to_s, Cache::Hashes.of("pkg-1.0.tar.gz")
    end
  end

  def test_a_download_that_is_not_what_the_pin_names_is_refused
    @server.route("/pkg-1.0.tar.gz") { |req|
      { status: 200, body: "tampered", content_type: "application/gzip" }
    }
    @server.start

    with_fake_tc do |tc|
      out = capture_output {
        refute Cache.download_file(@server.url, "pkg-1.0.tar.gz",
                                   pin: pin_of(@body))
      }
      refute (tc / "cache" / "pkg-1.0.tar.gz").exist?
      assert (tc / "cache" / "rejected" / "pkg-1.0.tar.gz").file?
      assert_match(/not what other\/pkg_hashes names/, out)
      assert_match(/pinned: #{pin_of(@body)}/, out)
      assert_match(/cached: #{pin_of("tampered")}/, out)
      assert_nil Cache::Hashes.of("pkg-1.0.tar.gz")
    end
  end

  def test_an_unpinned_download_is_kept_unrecorded_and_the_line_printed
    @server.route("/pkg-1.0.tar.gz") { |req|
      { status: 200, body: @body, content_type: "application/gzip" }
    }
    @server.start

    with_fake_tc do |tc|
      out = capture_output {
        refute Cache.download_file(@server.url, "pkg-1.0.tar.gz", pin: nil)
      }
      assert_match(/no pin for pkg-1.0.tar.gz in other\/pkg_hashes/, out)
      assert_match(/ pkg-1.0.tar.gz: #{pin_of(@body)}$/, out)
      assert_equal @body, File.read(tc / "cache" / "pkg-1.0.tar.gz")
      assert_nil Cache::Hashes.of("pkg-1.0.tar.gz")

      # Pinned afterwards: no download, the file stands and is recorded.
      @server.stop
      assert Cache.download_file(@server.url, "pkg-1.0.tar.gz",
                                 pin: pin_of(@body))
      assert_equal pin_of(@body).to_s, Cache::Hashes.of("pkg-1.0.tar.gz")
    end
  end

  # A download pinned by a commit is refused before the server is
  # asked anything; the server answers, and counts.
  def test_a_downloaded_file_takes_only_a_sha256_pin
    requests = 0
    @server.route("/pkg-1.0.tar.gz") { |req|
      requests += 1
      { status: 200, body: @body, content_type: "application/gzip" }
    }
    @server.start

    with_fake_tc do |tc|
      out = capture_output {
        refute Cache.download_file(@server.url, "pkg-1.0.tar.gz",
                                   pin: SourcePins.commit("c" * 40))
      }
      assert_match(/its pin must be a sha256/, out)
      assert_equal 0, requests, "refused before the download"
    end
  end

  def test_download_follows_redirect
    @server.route("/old-path.tar.gz") { |req|
      { status: 302, headers: { "Location" => "/new-path.tar.gz" } }
    }
    @server.route("/new-path.tar.gz") { |req|
      { status: 200, body: @body, content_type: "application/gzip" }
    }
    @server.start

    with_fake_tc do |tc|
      ok = Cache.download_file(@server.url, "old-path.tar.gz",
                               pin: pin_of(@body))
      assert ok
      assert_equal @body, File.read(tc / "cache" / "old-path.tar.gz")
    end
  end

  def test_download_follows_multiple_redirects
    @server.route("/r1.tar.gz") { |req|
      { status: 301, headers: { "Location" => "/r2.tar.gz" } }
    }
    @server.route("/r2.tar.gz") { |req|
      { status: 302, headers: { "Location" => "/final.tar.gz" } }
    }
    @server.route("/final.tar.gz") { |req|
      { status: 200, body: @body, content_type: "application/gzip" }
    }
    @server.start

    with_fake_tc do |tc|
      ok = Cache.download_file(@server.url, "r1.tar.gz",
                               pin: pin_of(@body))
      assert ok
      assert_equal @body, File.read(tc / "cache" / "r1.tar.gz")
    end
  end

  def test_download_404_fails
    @server.route("/missing.tar.gz") { |req|
      { status: 404, body: "Not Found" }
    }
    @server.start

    with_fake_tc do |tc|
      ok = Cache.download_file(@server.url, "missing.tar.gz",
                               pin: pin_of(@body))
      refute ok
      refute (tc / "cache" / "missing.tar.gz").exist?
    end
  end

  def test_download_500_fails
    @server.route("/error.tar.gz") { |req|
      { status: 500, body: "Internal Server Error" }
    }
    @server.start

    with_fake_tc do |tc|
      ok = Cache.download_file(@server.url, "error.tar.gz",
                               pin: pin_of(@body))
      refute ok
    end
  end

  def test_redirect_with_empty_location_fails
    @server.route("/bad-redirect.tar.gz") { |req|
      { status: 302, headers: {} }  # no Location header
    }
    @server.start

    with_fake_tc do |tc|
      ok = Cache.download_file(@server.url, "bad-redirect.tar.gz",
                               pin: pin_of(@body))
      refute ok
    end
  end
end

class TestCacheDownloadEdgeCases < Minitest::Test
  include TestHelper

  def setup
    @server = TestHTTPServer.new
    @waits = stub_net_waits
  end

  def teardown
    @server.stop
    unstub_net_waits
  end

  def test_content_length_mismatch_fails
    body = "short"
    @server.route("/mismatch.tar.gz") { |req|
      # Advertise 10000 bytes but only send 5
      {
        status: 200,
        body: body,
        content_type: "application/gzip",
        headers: { "Content-Length" => "10000" }
      }
    }
    @server.start

    with_fake_tc do |tc|
      ok = Cache.download_file(@server.url, "mismatch.tar.gz",
                               pin: pin_of(body))
      refute ok
    end
  end

  def test_no_content_length_succeeds
    body = "data without content-length header"
    @server.route("/nolen.tar.gz") { |req|
      # Send data with Content-Length: 0 so Net::HTTP treats it as
      # unknown length. Actually, to get no Content-Length at all,
      # we use raw_handler.
      {
        raw_handler: ->(client) {
          client.print "HTTP/1.1 200 OK\r\n"
          client.print "Content-Type: application/gzip\r\n"
          client.print "Connection: close\r\n"
          client.print "\r\n"
          client.print body
        }
      }
    }
    @server.start

    with_fake_tc do |tc|
      ok = Cache.download_file(@server.url, "nolen.tar.gz",
                               pin: pin_of(body))
      assert ok
      assert_equal body, File.read(tc / "cache" / "nolen.tar.gz")
    end
  end

  def test_redirect_loop_fails
    # Create a redirect that points to itself
    @server.route("/loop.tar.gz") { |req|
      { status: 302, headers: { "Location" => "/loop.tar.gz" } }
    }
    @server.start

    with_fake_tc do |tc|
      ok = Cache.download_file(@server.url, "loop.tar.gz",
                               pin: pin_of(""))
      refute ok
    end
  end

  def test_redirect_chain_exceeds_limit
    # Create a chain of 12 redirects (limit is 10)
    (1..12).each do |i|
      next_path = i < 12 ? "/hop#{i+1}.tar.gz" : "/final.tar.gz"
      @server.route("/hop#{i}.tar.gz") { |req|
        { status: 302, headers: { "Location" => next_path } }
      }
    end
    @server.route("/final.tar.gz") { |req|
      { status: 200, body: "arrived", content_type: "application/gzip" }
    }
    @server.start

    with_fake_tc do |tc|
      ok = Cache.download_file(@server.url, "hop1.tar.gz",
                               pin: pin_of(""))
      refute ok
    end
  end

  def test_connection_drop_mid_transfer
    @server.route("/drop.tar.gz") { |req|
      {
        raw_handler: ->(client) {
          # Send headers claiming 10000 bytes, then only send 100
          # and close the connection.
          client.print "HTTP/1.1 200 OK\r\n"
          client.print "Content-Length: 10000\r\n"
          client.print "Content-Type: application/gzip\r\n"
          client.print "Connection: close\r\n"
          client.print "\r\n"
          client.print("x" * 100)
          # Socket closes here — client sees truncated transfer
        }
      }
    }
    @server.start

    with_fake_tc do |tc|
      ok = Cache.download_file(@server.url, "drop.tar.gz",
                               pin: pin_of(""))
      refute ok
      # Partial file should NOT be left in cache
      refute (tc / "cache" / "drop.tar.gz").exist?
    end
  end

  def test_empty_200_response
    @server.route("/empty.tar.gz") { |req|
      { status: 200, body: "" }
    }
    @server.start

    with_fake_tc do |tc|
      ok = Cache.download_file(@server.url, "empty.tar.gz",
                               pin: pin_of(""))
      # Empty body with 200 — download_url returns true (no
      # content-length mismatch since both are 0), but the file
      # won't be useful. The download itself should succeed.
      assert ok
    end
  end

  def test_large_file_chunked_download
    # Create a ~500KB body to exercise the ProgressReporter
    body = "A" * (500 * 1024)
    @server.route("/large.tar.gz") { |req|
      { status: 200, body: body, content_type: "application/gzip" }
    }
    @server.start

    with_fake_tc do |tc|
      ok = Cache.download_file(@server.url, "large.tar.gz",
                               pin: pin_of(body))
      assert ok
      assert_equal body.bytesize,
                   File.size(tc / "cache" / "large.tar.gz")
    end
  end

  def test_redirect_to_absolute_url
    body = "redirected content"
    @server.route("/abs-redir.tar.gz") { |req|
      # Redirect to an absolute URL on the same server
      {
        status: 302,
        headers: {
          "Location" => "http://127.0.0.1:#{@server.port}/target.tar.gz"
        }
      }
    }
    @server.route("/target.tar.gz") { |req|
      { status: 200, body: body, content_type: "application/gzip" }
    }
    @server.start

    with_fake_tc do |tc|
      ok = Cache.download_file(@server.url, "abs-redir.tar.gz",
                               pin: pin_of(body))
      assert ok
      assert_equal body, File.read(tc / "cache" / "abs-redir.tar.gz")
    end
  end
end

# A download is asked of every place that publishes the file, more
# than once: an upstream host that does not answer is the commonest
# way for a toolchain build to fail, and it fails all of a build.
class TestCacheDownloadMirrorsAndRetries < Minitest::Test
  include TestHelper

  def setup
    @server = TestHTTPServer.new
    @mirror = TestHTTPServer.new
    @body = "the same release file, wherever it is published"
    @waits = stub_net_waits
  end

  def teardown
    @server.stop
    @mirror.stop
    unstub_net_waits
  end

  # A route that serves the file and counts the requests.
  def serving(server, asked)
    server.route("/pkg-1.0.tar.gz") { |req|
      asked << server
      { status: 200, body: @body, content_type: "application/gzip" }
    }
    server.start
  end

  # A route that fails every request, and counts them.
  def failing(server, asked)
    server.route("/pkg-1.0.tar.gz") { |req|
      asked << server
      { status: 500, body: "Internal Server Error" }
    }
    server.start
  end

  # The url is not started, so it refuses the connection: a host that
  # does not answer. The mirror is asked in the same attempt.
  def test_a_file_its_url_does_not_serve_comes_from_a_mirror
    asked = []
    serving(@mirror, asked)

    with_fake_tc do |tc|
      ok = Cache.download_file(@server.url, "pkg-1.0.tar.gz",
                               mirrors: [@mirror.url], pin: pin_of(@body))
      assert ok
      assert_equal @body, File.read(tc / "cache" / "pkg-1.0.tar.gz")
      assert_equal [@mirror], asked
      assert_empty @waits
    end
  end

  def test_the_url_is_asked_before_its_mirrors
    asked = []
    serving(@server, asked)
    serving(@mirror, asked)

    with_fake_tc do |tc|
      assert Cache.download_file(@server.url, "pkg-1.0.tar.gz",
                                 mirrors: [@mirror.url], pin: pin_of(@body))
      assert_equal [@server], asked
    end
  end

  # A mirror is trusted for nothing: what it serves is the file the
  # pin names, or it is set aside like any other.
  def test_what_a_mirror_serves_is_held_to_the_pin
    asked = []
    serving(@mirror, asked)

    with_fake_tc do |tc|
      capture_output {
        refute Cache.download_file(@server.url, "pkg-1.0.tar.gz",
                                   mirrors: [@mirror.url],
                                   pin: pin_of("another file"))
      }
      refute (tc / "cache" / "pkg-1.0.tar.gz").exist?
    end
  end

  def test_a_failed_download_is_attempted_again
    requests = 0
    @server.route("/pkg-1.0.tar.gz") { |req|
      requests += 1
      if requests == 1
        { status: 503, body: "Busy" }
      else
        { status: 200, body: @body, content_type: "application/gzip" }
      end
    }
    @server.start

    with_fake_tc do |tc|
      assert Cache.download_file(@server.url, "pkg-1.0.tar.gz",
                                 pin: pin_of(@body))
      assert_equal 2, requests
      assert_equal [Cache::Impl::NET_RETRY_DELAYS.first], @waits
    end
  end

  # Each attempt asks the url and then every mirror, in order; the
  # backoff comes between attempts, never between the places asked.
  def test_each_attempt_asks_every_place_in_order
    asked = []
    failing(@server, asked)
    failing(@mirror, asked)

    with_fake_tc do |tc|
      capture_output {
        refute Cache.download_file(@server.url, "pkg-1.0.tar.gz",
                                   mirrors: [@mirror.url],
                                   pin: pin_of(@body))
      }
      attempts = Cache::Impl::NET_RETRY_DELAYS.length + 1
      assert_equal [@server, @mirror] * attempts, asked
      assert_equal Cache::Impl::NET_RETRY_DELAYS, @waits
      refute (tc / "cache" / "pkg-1.0.tar.gz").exist?
    end
  end

  # A stop is the user's answer, not the network's: nothing is asked after
  # it, neither a mirror nor another attempt, and it is no failure.
  def test_a_stopped_download_is_not_asked_again
    calls = []
    stopped = ->(uri, *, **) { calls << uri.to_s; raise Stops::Stop }

    with_fake_tc do |tc|
      out = capture_output {
        Cache::Impl.stub(:do_download_uri, stopped) {
          assert_raises(Stops::Stop) {
            Cache.download_file(@server.url, "pkg-1.0.tar.gz",
                                mirrors: [@mirror.url], pin: pin_of(@body))
          }
        }
      }
      assert_equal [@server.url("/pkg-1.0.tar.gz")], calls
      assert_empty @waits
      refute_match(/ERROR|failed/, out)
    end
  end
end

class TestCacheExtractFile < Minitest::Test
  include TestHelper
  include CtrlC

  # Create a real .tar.gz containing a single directory with a file,
  # and answer the pin that names it.
  def make_test_tarball(tc, tarname, inner_dir, filename = "hello.txt")
    Dir.mktmpdir do |staging|
      dir = File.join(staging, inner_dir)
      FileUtils.mkdir_p(dir)
      File.write(File.join(dir, filename), "test content")
      system("tar", "cfz", (tc / "cache" / tarname).to_s,
             "-C", staging, inner_dir)
    end
    return SourcePins.digest_of(tc / "cache" / tarname)
  end

  def test_extract_success
    with_fake_tc do |tc|
      pin = make_test_tarball(tc, "pkg-1.0.tgz", "pkg-1.0")

      gcc = FAKE_GCC_VER.to_s
      dest = target_pkgs(ARCH, gcc) / "mypkg"
      FileUtils.mkdir_p(dest)

      FileUtils.cd(dest) do
        ok = Cache.extract_file("pkg-1.0.tgz", "1.0.0", pin: pin)
        assert ok
        assert (dest / "1.0.0" / "hello.txt").file?
      end
    end
  end

  # What is extracted is there whole or not at all, and nothing is left where
  # it was unpacked: after a stop, and after a second one.
  def test_a_stop_leaves_no_part_of_what_is_extracted
    for of, name, twice in [[Program, :run, false], [Program, :run, true],
                            [FileUtils, :mv, false], [FileUtils, :mv, true]] do
      with_fake_tc do |tc|
        pin = make_test_tarball(tc, "pkg-1.0.tgz", "pkg-1.0")
        dest = noarch_pkgs / "mypkg"
        FileUtils.mkdir_p(dest)
        extract = -> {
          FileUtils.cd(dest) {
            Cache.extract_file("pkg-1.0.tgz", "1.0.0", pin: pin)
          }
        }
        stop = nil
        run = -> { stop, = until_stopped(&extract) }
        assert with_ctrl_c_after(of, name, 0) {
          next run.call if !twice
          with_ctrl_c_at_every(FileUtils, :rm_rf, &run)
        }
        assert stop
        there = name == :mv ? ["1.0.0/hello.txt"] : []
        assert_equal there, Dir.glob("*/*", base: dest), name
        assert_empty Dir.glob("#{tc}/cache/tmp*"), "#{name} #{twice}"
      end
    end
  end

  def test_extract_renames_inner_dir
    with_fake_tc do |tc|
      # Tarball has "upstream-name-1.0/" but we want "1.0.0/"
      pin = make_test_tarball(tc, "pkg-1.0.tgz", "upstream-name-1.0")

      dest = noarch_pkgs / "mypkg"
      FileUtils.mkdir_p(dest)

      FileUtils.cd(dest) do
        ok = Cache.extract_file("pkg-1.0.tgz", "1.0.0", pin: pin)
        assert ok
        assert (dest / "1.0.0" / "hello.txt").file?
        refute (dest / "upstream-name-1.0").exist?
      end
    end
  end

  def test_extract_default_dir_name
    with_fake_tc do |tc|
      pin = make_test_tarball(tc, "pkg-1.0.tgz", "pkg-1.0")

      dest = noarch_pkgs / "mypkg"
      FileUtils.mkdir_p(dest)

      FileUtils.cd(dest) do
        ok = Cache.extract_file("pkg-1.0.tgz", pin: pin)  # no newDirName
        assert ok
        assert (dest / "pkg-1.0" / "hello.txt").file?
      end
    end
  end

  def test_extract_cleans_stale_tmp
    with_fake_tc do |tc|
      pin = make_test_tarball(tc, "pkg-1.0.tgz", "pkg-1.0")

      # Create a stale tmp dir in cache
      FileUtils.mkdir_p(tc / "cache" / "tmp")
      File.write(tc / "cache" / "tmp" / "stale", "old")

      dest = noarch_pkgs / "mypkg"
      FileUtils.mkdir_p(dest)

      FileUtils.cd(dest) do
        ok = Cache.extract_file("pkg-1.0.tgz", "1.0.0", pin: pin)
        assert ok
        # Stale tmp should be cleaned up
        refute (tc / "cache" / "tmp").exist?
      end
    end
  end

  def test_extract_outside_toolchain_fails
    with_fake_tc do |tc|
      pin = make_test_tarball(tc, "pkg-1.0.tgz", "pkg-1.0")

      # Try to extract from a directory NOT under TC
      Dir.mktmpdir do |outside|
        FileUtils.cd(outside) do
          ok = Cache.extract_file("pkg-1.0.tgz", "1.0.0", pin: pin)
          refute ok
        end
      end
    end
  end
end

class TestCacheDownloadAndExtractIntegration < Minitest::Test
  include TestHelper

  def setup
    @server = TestHTTPServer.new
    @waits = stub_net_waits
  end

  def teardown
    @server.stop
    unstub_net_waits
  end

  # Create a real tarball in memory and serve it via HTTP.
  def make_tarball_bytes(inner_dir, filename = "deliverable")
    Dir.mktmpdir do |staging|
      dir = File.join(staging, inner_dir)
      FileUtils.mkdir_p(dir)
      File.write(File.join(dir, filename), "built output")

      tarpath = File.join(staging, "archive.tar.gz")
      system("tar", "cfz", tarpath, "-C", staging, inner_dir)
      return File.binread(tarpath)
    end
  end

  def test_download_then_extract
    tarball = make_tarball_bytes("upstream-1.0", "built_binary")

    @server.route("/upstream-1.0.tar.gz") { |req|
      { status: 200, body: tarball, content_type: "application/gzip" }
    }
    @server.start

    with_fake_tc do |tc|
      # Download
      ok = Cache.download_file(@server.url, "upstream-1.0.tar.gz",
                               "mypkg-1.0.tar.gz", pin: pin_of(tarball))
      assert ok
      assert (tc / "cache" / "mypkg-1.0.tar.gz").file?

      # Extract
      dest = noarch_pkgs / "mypkg"
      FileUtils.mkdir_p(dest)

      FileUtils.cd(dest) do
        ok = Cache.extract_file("mypkg-1.0.tar.gz", "1.0.0",
                                pin: pin_of(tarball))
        assert ok
        assert (dest / "1.0.0" / "built_binary").file?
        assert_equal "built output",
                     File.read(dest / "1.0.0" / "built_binary")
      end
    end
  end

  def test_download_redirect_then_extract
    tarball = make_tarball_bytes("src-2.0")

    @server.route("/old.tar.gz") { |req|
      { status: 302, headers: { "Location" => "/new.tar.gz" } }
    }
    @server.route("/new.tar.gz") { |req|
      { status: 200, body: tarball, content_type: "application/gzip" }
    }
    @server.start

    with_fake_tc do |tc|
      ok = Cache.download_file(@server.url, "old.tar.gz", pin: pin_of(tarball))
      assert ok

      dest = noarch_pkgs / "pkg"
      FileUtils.mkdir_p(dest)

      FileUtils.cd(dest) do
        ok = Cache.extract_file("old.tar.gz", "2.0.0", pin: pin_of(tarball))
        assert ok
        assert (dest / "2.0.0").directory?
      end
    end
  end
end
