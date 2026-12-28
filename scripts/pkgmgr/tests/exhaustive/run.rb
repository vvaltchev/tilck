# SPDX-License-Identifier: BSD-2-Clause
#
# THE FULL LANE, IN A PROCESS OF ITS OWN: `-t --exhaustive` starts it when the
# suite has passed (run_all.rb). Each part of the lane is a fork of this one, and
# the garbage collector of each goes through all that this one holds, again and
# again: of the suite's own process that was all the tests and what they had
# left, and the lane took twice as long there.
#
# usage: run.rb [<how many parts at a time>]
#
require_relative 'runner'

ok = Exhaustive.run_all(jobs: ARGV[0]&.to_i)

# Not through the at_exit of minitest, which has nothing to run here.
$stdout.flush
exit!(ok ? 0 : 1)
