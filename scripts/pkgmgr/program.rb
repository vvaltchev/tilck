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
# test_lint_ambient.rb (R7) names the few that are started elsewhere,
# each with the reason why it is no program of a build, or one that only
# answers a question.
#
require 'tmpdir'

class Program

  # The program `argv`, waited for: true when it ended with 0, false
  # when it did not, nil when it could not be started.
  #
  # `env` adds to the environment, and a nil in it takes a variable away;
  # `out` is the open file that gets all of what it prints, and without
  # one the program has our own output; `input` is what it reads.
  def self.run(argv, env: {}, out: nil, input: nil)
    return new(argv, env, nil, out, out, input).run.success?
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
      return [st.exitstatus, File.read(out), File.read(err)]
    end
  end

  private_class_method :new

  # [program, name], never a string alone: that one goes through a shell
  # the moment there is a space in it.
  def initialize(argv, env, dir, out, err, input)
    @command = [env, [argv[0], argv[0]], *argv.drop(1)]
    @options = { chdir: dir, out: out, err: err, in: input }.compact
  end

  def run
    Process.wait(Process.spawn(*@command, @options))
    return $?
  end
end
