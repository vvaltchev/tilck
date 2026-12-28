# SPDX-License-Identifier: BSD-2-Clause
#
# The limits of budget.rb: that they see what is over them, and the two that
# are about something that is done many times.
#

require_relative 'test_helper'
require_relative 'budget'
require_relative 'exhaustive/runner'
require_relative 'test_version'

class TestBudget < Minitest::Test

  include TestHelper
  include SourceAudit

  def test_what_is_over_is_named
    fine = { "A#a" => 1.0, "B#b" => 2.0 }
    assert_empty Budget.over(fine, slow: 1.0)

    # One test, and it alone.
    long = fine.merge("C#c" => Budget::TEST + 1)
    assert_equal ["C#c takes #{Budget::TEST + 1} s, and one test may take " \
                  "#{Budget::TEST}"], Budget.over(long, slow: 1.0)

    # All of them, none of which is too long; the slowest are said.
    many = (1..20).to_h { |i| ["D##{i}", 1.7 + i / 100.0] }
    out = Budget.over(many, slow: 1.0)
    assert_match(/\Athe tests take 36\.1 s, and all may take 33\.0\z/, out[0])
    assert_equal ["1.9 s  D#20", "1.9 s  D#19"], out[1, 2].map(&:strip)

    # On a machine that takes twice as long for anything, nothing is.
    assert_empty Budget.over(long, slow: 2.0)
    assert_empty Budget.over(many, slow: 2.0)
  end

  # The machine is measured now and then, and not after each test.
  def test_the_ticks
    done = 0
    held = Budget.instance_variables.to_h { |v|
      [v, Budget.instance_variable_get(v)]
    }
    Budget.instance_variable_set(:@ticks, nil)
    Budget.instance_variable_set(:@last, nil)
    Budget.stub(:job, -> { done += 1 }) do
      5.times { Budget.tick(every: 100) }
      assert_equal 1, done
      3.times { Budget.tick(every: 0) }
      assert_equal 4, done
      n = Budget::REFERENCE
      Budget.instance_variable_set(:@ticks, [n, n, n, n * 5])
      assert_in_delta 2.0, Budget.slowness
    end
  ensure
    held.each { |v, x| Budget.instance_variable_set(v, x) }
  end

  # Each mutant waits for this: Ruby, the package manager, and all the files of
  # the tests. The best of three, since something else may have run meanwhile.
  def test_the_start_of_a_run_that_judges_a_mutant
    Dir.mktmpdir do |dir|
      names = File.join(dir, "order")
      cheap = "TestVersionClass##{TestVersionClass.instance_methods(false)
                                             .grep(/\Atest_/).min}"
      File.write(names, cheap)
      env = { "MUTATION_RUN" => "1", "MUTATION_ORDER" => names,
              "MUTATION_LAST" => cheap }
      secs = 3.times.map {
        t0 = Budget.now
        out = IO.popen([env, RbConfig.ruby, File.join(__dir__, "run_all.rb"),
                        in: File::NULL, err: [:child, :out]], &:read)
        assert_predicate $?, :success?, out
        assert_equal 1, out.scan(/^    -> /).length, out
        Budget.now - t0
      }.min / Budget.slowness
      assert_operator secs, :<, Budget::START,
                      "#{format("%.2f", secs)} s before the first test"
    end
  end

  def test_the_cases_of_the_lane
    n = Exhaustive::SHAPES.keys.sum { |s| Exhaustive.count(s) }
    assert_operator n, :<, Budget::CASES,
                    "the lane has #{n} cases: see Budget::CASES"
  end
end
