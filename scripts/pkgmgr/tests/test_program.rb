# SPDX-License-Identifier: BSD-2-Clause
#
# A program of a build, from its start to its end (program.rb).
#
# Real programs, all of them sh and what POSIX has: nothing here is
# Linux's, and the file is meant to be run on FreeBSD and macOS too.
#
require_relative 'test_helper'

class TestProgram < Minitest::Test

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
end
