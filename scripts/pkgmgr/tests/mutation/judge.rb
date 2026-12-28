# SPDX-License-Identifier: BSD-2-Clause
#
# THE RUN THAT JUDGES A MUTANT: every test, and the sampled lane, until the
# first that fails.
#
# A mutant is dead at its first failure, so what it costs is what runs before
# that one. In the order of the files, or in a random one, that is a third of
# the suite, and most of the time goes to a few tests that wait for programs
# and know nothing of the mutant. So the driver says the order (reach.rb): the
# tests that enter the mutated method, the cheapest first, and after them all
# the others. The order is all that it says. Whatever is not named in it runs
# too, at the end: a mutant survives when nothing at all has failed.
#
# The lane's sample is a part per shape, and each part is in the order as a
# test is. The audits of the sources (SourceAudit in test_helper.rb), which no
# operator can fail, are left out.
#
# What the driver sets, beside MUTATION_RUN:
#
#   MUTATION_ORDER    the file with the names, one per line, in the order
#   MUTATION_LAST     the control's: the name to stop after, if all is well
#   MUTATION_METHODS  the clean run's: the methods that have mutants, one
#   MUTATION_REACH    per line; and the file to write, with what each part
#                     costs and which of the methods it enters
#

require_relative 'reach'
require_relative '../exhaustive/runner'
require_relative '../test_exhaustive'

module Judge

  # One question to the code: `ask` runs it, and gives nil or what failed.
  Part = Struct.new(:name, :ask)

  module_function

  def parts
    return lane + tests
  end

  def lane
    n = TestExhaustive::SAMPLE
    seed = TestExhaustive::DEFAULT_SEED
    cases = Exhaustive::SHAPES.keys.map { |s|
      Part.new("the lane: #{s}", -> {
        Exhaustive.sample_problems(n, seed: seed, shapes: [s])
      })
    }
    all = [Part.new("the lane's self-test", -> { Exhaustive.self_test })] +
          cases
    return all.map { |p|
      Part.new(p.name, -> { p.ask.call.first(3).join("\n").then { |t|
        t.empty? ? nil : t
      } })
    }
  end

  def tests
    classes = Minitest::Runnable.runnables.reject { |k|
      k.include?(SourceAudit) || k == TestExhaustive
    }
    return classes.flat_map { |k|
      k.public_instance_methods.grep(/\Atest_/).sort.map { |m|
        Part.new("#{k}##{m}", -> {
          r = k.new(m.to_s).run
          r.passed? || r.skipped? ? nil : r
        })
      }
    }
  end

  # The parts in the order of the driver, and those that it does not name.
  def in_order(parts, names)
    at = names.each_with_index.to_h
    return parts.sort_by.with_index { |p, i| [at[p.name] || at.length, i] }
  end

  # Whether all is well. `reporter` says what failed.
  def run(reporter)

    order = ENV["MUTATION_ORDER"]
    names = order ? File.readlines(order, chomp: true) : []
    reach = Reach::Recorder.new(ENV["MUTATION_METHODS"]) \
      if ENV["MUTATION_REACH"]

    for part in in_order(parts, names) do
      # The last one named is the one that failed, or that hangs.
      puts "    -> #{part.name}"
      failed = reach ? reach.during(part.name, &part.ask) : part.ask.call
      if !failed.nil?
        failed.is_a?(String) ? puts(failed) : reporter.record(failed)
        return false
      end
      break if part.name == ENV["MUTATION_LAST"]
    end

    reach&.write(ENV["MUTATION_REACH"])
    return true
  end
end
