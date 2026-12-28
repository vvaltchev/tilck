# SPDX-License-Identifier: BSD-2-Clause
#
# WHAT SAYS THAT AN INSTALL IS WHOLE.
#
# A run can be killed at any instant, and nothing of it is left then to say
# what it was doing. So an install says of itself that it is whole, with a
# file: the last thing that is written into it, once nothing can refuse it
# any more (Executor.record), and the first that goes when it is changed or
# deleted in its place. One without it is not installed, whatever else is
# there: no build uses it, -s and --rebuild build it again, and
# --check-for-updates says that it has to be.
#
# Which file that is, and who writes it, is said here and nowhere else.
#
require_relative 'early_logic'
require_relative 'build_inputs'

module Whole

  FILE = BuildInputs::FILE

  module_function

  def said?(dir) = (dir / FILE).file?

  # The last write into the install `inst` of `pkg`.
  def say(pkg, inst) = pkg.write_build_inputs(inst)

  def unsay(dir) = FileUtils.rm_f(dir / FILE)

  # The install in `dir` changed where it is, by the block: not whole from
  # before the first change, until all of them are made. The block is given
  # what the file said, and answers with what it is to say now, or with
  # nothing when it could not do its work: the install stays as it is then,
  # and has to be built again. Returns whether it is whole.
  def changing(dir)
    said = File.read(dir / FILE)
    unsay(dir)
    now = yield(said)
    return false if !now
    write_whole(dir / FILE, now)
    return true
  end
end
