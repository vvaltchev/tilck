# SPDX-License-Identifier: BSD-2-Clause
#
# WHO HAS RUBY'S JIT: loaded into every Ruby that test_jit.rb starts (RUBYOPT),
# it writes a line into the file $JIT_PROBE from each of the places that the
# test is about: which one, what the variable that turns the JIT on is there,
# and whether the JIT is on.
#
# It stands in for the work done at these places and for nothing else: who
# starts whom, with which environment, and who is a fork of whom, is the real
# thing.
#

module JitProbe

  module_function

  # The script of this process, as the lines name it.
  def script = File.basename($PROGRAM_NAME)

  def say(place)
    on = defined?(RubyVM::YJIT) && RubyVM::YJIT.enabled?
    File.write(ENV.fetch("JIT_PROBE"),
               "#{script}, #{place}: " \
               "#{ENV.fetch("RUBY_YJIT_ENABLE", "unset")}, " \
               "#{on ? "on" : "off"}\n", mode: "a")
  end

  # Run in the place of `name`: say where we are, and give `value`.
  def instead(mod, name, place, value)
    mod.define_singleton_method(name) { |*args, **|
      JitProbe.say(place) if place
      value.respond_to?(:call) ? value.call(*args) : value
    }
  end

  def in_the_lane
    part = ->(shape) { [Exhaustive::Summary.new(shape, 1, 0, 0.0), []] }
    instead(Exhaustive, :self_test, "the lane", [])
    instead(Exhaustive::Records, :problems, nil, [])
    instead(Exhaustive, :run_shape, "a part of the lane", part)
    instead(Exhaustive, :sample_problems, "the lane's sample", [])
  end

  def in_the_mutation_run
    instead(Mutation, :all_mutants, nil, [])
    instead(Mutation, :certify, "the mutation driver", true)
  end
end

# What the host's compiler, or what the test has in its place, is started from.
ENV["JIT_PROBE_SCRIPT"] = JitProbe.script

# As soon as each of the two modules is there.
TracePoint.new(:end) { |t|
  case [t.self.name, t.path[%r{[^/]+/[^/]+\z}]]
  when ["Exhaustive", "exhaustive/runner.rb"] then JitProbe.in_the_lane
  when ["Mutation", "mutation/driver.rb"] then JitProbe.in_the_mutation_run
  end
}.enable
