# SPDX-License-Identifier: BSD-2-Clause
#
# WHICH TESTS ENTER THE METHOD THAT A MUTANT IS IN, and what each test costs.
#
# The clean run, which has to pass before anything can be judged, finds it out:
# it has a trace on each of the methods that have mutants, and on no other, so
# that it costs nothing (Recorder). From that the driver has an order of the
# tests for each mutant (Reach#order).
#
# Nothing rests on it but the time. What it does not know of -- a method that is
# entered in a process that a test starts, or a value that one test computed and
# the next one finds -- is a test later in the order, and not one less.
#

require 'json'

class Reach

  # Of the clean run: [name, seconds, [the methods it enters]] of each part, a
  # method being "file:line", from the root of the repository.
  def self.read(path)
    return new(JSON.parse(File.read(path)))
  end

  def initialize(parts)
    @parts = parts.sort_by { |_, secs, _| secs }
  end

  # The names in the order to run them for a mutant of `method`: those that
  # enter it, the cheapest first, and then the others, in the same way. One
  # outside of any method, or in one that nothing was seen to enter, is any
  # test's.
  def order(method)
    near, far = @parts.partition { |_, _, enters| enters.include?(method) }
    return (near + far).map(&:first)
  end

  # What is known of `methods`, in a line: with nothing the orders are all the
  # same, and only the time would say so.
  def summary(methods)
    n = methods.map { |m| @parts.count { |_, _, enters| enters.include?(m) } }
    return "mutation: #{methods.length} methods, #{n.count(0)} that no test " \
           "enters itself; at the median #{n.sort[n.length / 2]} of " \
           "#{@parts.length} tests do"
  end

  # The other side: in the process that runs the tests.
  class Recorder

    ROOT = File.expand_path("../../../..", __dir__) + "/"

    # `path`: a file with the methods to look at, one "file:line" per line.
    def initialize(path)
      @entered = {}
      @parts = []
      wanted = File.readlines(path, chomp: true).to_h { |m| [m, true] }
      # A block per method, and not a `for`: its variable is one for all.
      methods_at(wanted).each { |where, method|
        TracePoint.new(:call) { @entered[where] = true }
                  .enable(target: method)
      }
    end

    # The block, and its value.
    def during(name)
      @entered.clear
      t0 = Process.clock_gettime(Process::CLOCK_MONOTONIC)
      return yield
    ensure
      secs = Process.clock_gettime(Process::CLOCK_MONOTONIC) - t0
      @parts << [name, secs.round(5), @entered.keys]
    end

    def write(path) = File.write(path, JSON.generate(@parts))

    private

    def methods_at(wanted)
      found = {}
      ObjectSpace.each_object(Module) { |m|
        own = (m.instance_methods(false) + m.private_instance_methods(false))
              .map { |n| m.instance_method(n) }
        own += m.singleton_methods(false).map { |n| m.method(n) }
        for x in own do
          file, line = x.source_location
          next if file.nil?
          where = "#{file.delete_prefix(ROOT)}:#{line}"
          found[where] ||= x if wanted.key?(where)
        end
      }
      return found
    end
  end
end
