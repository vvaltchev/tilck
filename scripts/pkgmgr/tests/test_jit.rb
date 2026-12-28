# SPDX-License-Identifier: BSD-2-Clause
#
# RUBY'S JIT IS FOR THE FULL LANE AND FOR NOTHING ELSE: all the rest is slower
# with it (docs/package_manager.md). That it is on in the lane and in its parts,
# and that the variable that turns it on is nowhere else, is seen here from
# inside the real processes (exhaustive/jit_probe.rb): run_all.rb with its two
# flags, and a worker of the mutation run.
#
# That a build does not have the variable, though a user's shell may, is in
# test_base_env.rb, with the others.
#

require_relative 'test_helper'
require_relative 'mutation/driver'

class TestJit < Minitest::Test

  include TestHelper
  include SourceAudit

  RUN_ALL = File.join(__dir__, "run_all.rb")
  PROBE = File.join(__dir__, "exhaustive", "jit_probe.rb")

  # On a Ruby without it the lane runs all the same.
  WHERE_IT_IS_FOR = defined?(RubyVM::YJIT) ? "on" : "off"

  # In the place of the host's compiler: it says what it was given, and is the
  # real one then.
  COMPILER = <<~SH
    #!/bin/sh
    echo "$JIT_PROBE_SCRIPT, the host's compiler: ${RUBY_YJIT_ENABLE-unset}" \\
      >> "$JIT_PROBE"
    exec "$REAL_CC" "$@"
  SH

  # What is said while the block runs, each thing once. The variable is not
  # there at first, whatever the shell of whoever runs the suite has.
  def seen
    Dir.mktmpdir("jit-") do |dir|
      said = File.join(dir, "said")
      cc = File.join(dir, File.basename(HOST_CC_CMD))
      File.write(said, "")
      File.write(cc, COMPILER)
      File.chmod(0755, cc)
      env = {
        "JIT_PROBE" => said, "RUBYOPT" => "-r#{PROBE}", "CC" => cc,
        "REAL_CC" => HOST_CC_CMD, "CXX" => HOST_CXX_CMD,
        "RUBY_YJIT_ENABLE" => nil,
      }
      with_saved_env(env.keys) do
        ENV.update(env)
        yield
      end
      return File.readlines(said, chomp: true).uniq.sort
    end
  end

  # The suite with the lane's sample, then the full lane, and then the mutation
  # run, whose driver is in the suite's process and comes after the lane.
  def test_the_lane_has_it_and_the_suite_does_not
    got = seen {
      out = IO.popen([RbConfig.ruby, RUN_ALL, "--filter", "sample_of_every",
                      "--exhaustive", "--mutation", "--jobs", "4",
                      in: File::NULL, err: [:child, :out]], &:read)
      assert_predicate $?, :success?, out
    }
    assert_equal ["run.rb, a part of the lane: unset, #{WHERE_IT_IS_FOR}",
                  "run.rb, the host's compiler: unset",
                  "run.rb, the lane: unset, #{WHERE_IT_IS_FOR}",
                  "run_all.rb, the host's compiler: unset",
                  "run_all.rb, the lane's sample: unset, off",
                  "run_all.rb, the mutation driver: unset, off"], got
  end

  # The run that judges a mutant, with the part of the lane's sample that is in
  # it: short, and there are 1251 of them.
  def test_the_run_of_a_mutant_does_not
    part = "the lane: noarch"
    got = seen {
      worker = Mutation::Worker.new("jit", ruby: RbConfig.ruby)
      begin
        status, tail = worker.run_control([part], part, timeout: 60)
        assert_equal :survived, status, tail
        assert_equal part, worker.last_part
      ensure
        worker.remove
      end
    }
    assert_equal ["run_all.rb, the host's compiler: unset",
                  "run_all.rb, the lane's sample: unset, off"], got
  end
end
