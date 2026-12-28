# SPDX-License-Identifier: BSD-2-Clause
#
# WHAT THE SUITE MAY COST.
#
# The suite runs on every change, and once more, in part, for each mutant of the
# logic core, and the lane beside it judges millions of cases. In one round of
# work 180 good tests made it two and a half times slower, and a self-test that
# took two seconds more was paid by 1251 mutants: the mutation job on CI went
# from 35 minutes to more than two hours. Nobody had looked, and nothing here
# had said a word.
#
# So the limits are written down, and a run of the whole suite that is over one
# of them fails, and says by what. A limit is not raised because a test is over
# it. First comes where its time goes: a test that waits should wait for what it
# waits for, not for a number of seconds; one that works should not do the same
# thing twice. If it is still over, then it is worth that, and the number is
# changed here, with the reason.
#
# THE SECONDS are those of one machine: the one where they were measured, with
# four CPUs. Any other, and that one when it is busy, does the same work in more
# or less time, so a small job of the same kind, always the same, runs between
# the tests now and then (tick). How long it takes says how fast the machine is
# meanwhile, and the time of the tests is divided by that.
#
# On CI and on systems other than Linux it only says what it finds: whether the
# small job is a fair measure there has not been seen.
#

require 'fileutils'
require 'tmpdir'

module Budget

  # All of the tests together. They took 22 when this was written, and at most
  # 28 with eight suites at a time on the four CPUs: the measure is not better
  # than that.
  SUITE = 33.0

  # One test. The slowest, a rebuild that is killed at every instant, took 2;
  # and 6 there, as one test can get much less of a CPU than the small job
  # before it.
  TEST = 8.0

  # The run that judges a mutant, from its start to its first test: 0.2, and
  # 1251 mutants wait for it.
  START = 0.8

  # The cases of the exhaustive lane: 6.7 million, 0.13 ms each. That is three
  # and a half minutes with four workers, and three times as much on CI. What
  # makes a shape smaller, without what it is about, is in NARROW and `worlds`
  # (exhaustive/domain.rb).
  CASES = 7_500_000

  # What the small job took there.
  REFERENCE = 0.0043

  module_function

  def now = Process.clock_gettime(Process::CLOCK_MONOTONIC)

  # The small job: some Ruby, and some files.
  def job
    Dir.mktmpdir("budget-") do |dir|
      words = (1..1500).map { |i| "pkg-#{i % 97}.#{i % 13}.#{i}" }
      words.map { |w| w.split(/[-.]/).map(&:to_s) }.sort.group_by(&:first)
           .transform_values { |l| l.map { |x| x.join("/") }.uniq.length }
      40.times { |i|
        d = File.join(dir, "d#{i}")
        Dir.mkdir(d)
        File.write(File.join(d, "a"), words[i])
        File.rename(File.join(d, "a"), File.join(d, "b"))
        File.read(File.join(d, "b"))
        Dir.children(d)
      }
    end
  end

  # Do it once, if the last one was a while ago.
  def tick(every: 1.0)
    @ticks ||= []
    return if @last && now - @last < every
    t0 = now
    job
    @last = now
    @ticks << @last - t0
  end

  # How much slower than there it is here and now. The mean of the ticks, since
  # the time of the tests is a sum too: on a busy machine a tick is as it would
  # be alone, or very slow.
  def slowness
    tick(every: 0) if @ticks.nil?
    return @ticks.sum / @ticks.length / REFERENCE
  end

  # What is over its limit, as words. `times`: {the name of a test => seconds}.
  def over(times, slow: slowness)
    all = times.values.sum / slow
    long = times.select { |_, s| s / slow > TEST }.sort_by { |_, s| -s }
    out = long.map { |name, s|
      format("%s takes %.1f s, and one test may take %.1f", name, s / slow,
             TEST)
    }
    if all > SUITE
      out << format("the tests take %.1f s, and all may take %.1f", all, SUITE)
      times.sort_by { |_, s| -s }.first(8).each { |name, s|
        out << format("  %5.1f s  %s", s / slow, name)
      }
    end
    return out
  end

  def binding_here?
    return RbConfig::CONFIG["host_os"].include?("linux") &&
           ENV["RUNNING_IN_CI"].to_s.empty? && ENV["CI"].to_s.empty?
  end
end
