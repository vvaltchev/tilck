# SPDX-License-Identifier: BSD-2-Clause
#
# THE FULL LANE, IN A PROCESS OF ITS OWN: `-t --exhaustive` starts it when the
# suite has passed (run_all.rb). A part of the lane is a fork of this one, and
# the garbage collector of each goes through all that this one holds, again and
# again: of the suite's own process that was all the tests and what they had
# left, and the lane took twice as long there.
#
# usage: run.rb [<how many parts at a time>]
#

# What turned Ruby's JIT on for this process (run_all.rb). Ruby has read it by
# now, and the parts are forks: it is on in them too. Nothing else that is
# started from here is to have it, and the first is the host's compiler, which
# is asked for its version while the files are loaded.
ENV.delete("RUBY_YJIT_ENABLE")

require_relative 'runner'

ok = Exhaustive.run_all(jobs: ARGV[0]&.to_i)

# Not through the at_exit of minitest, which has nothing to run here.
$stdout.flush
exit!(ok ? 0 : 1)
