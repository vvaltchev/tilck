# SPDX-License-Identifier: BSD-2-Clause
#
# An install's record is judged as the model says, in every way the
# record can have come to be: see tests/exhaustive/records.rb.
#

require_relative 'test_helper'
require_relative 'exhaustive/runner'

class TestRecordLane < Minitest::Test

  RECORDS = Exhaustive::Records

  def test_every_record_is_judged_as_the_model_says
    bad = RECORDS.problems
    assert_empty bad, "#{bad.length} of #{RECORDS.cases.length} records are " \
                      "judged otherwise:\n\n" + bad.first(5).join("\n\n")
  end

  # The enumeration can tell: in every format there are installs that
  # are current and installs that are not, asked with the compiler
  # that built them and with another.
  def test_every_format_has_both_answers_from_both_askers
    seen = RECORDS.cases.map { |c|
      then_, now = [[c.steps, c.patch, c.then_cc],
                    [:same, :same, c.now_cc]].map { |x| RECORDS.inputs(*x) }
      [c.format, c.then_cc == c.now_cc, Model.judge(then_, now)]
    }.uniq
    want = RECORDS::FORMATS.product([true, false], [:ok, :changed])
    assert_equal want.sort_by(&:to_s), seen.sort_by(&:to_s)
  end
end
