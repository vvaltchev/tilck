# SPDX-License-Identifier: BSD-2-Clause
#
# THE ORDER OF THE TESTS FOR A MUTANT (mutation/reach.rb, judge.rb): that it is
# an order and leaves nothing out, that what it goes by is true, and that a
# kill in it is one.
#

require_relative 'test_helper'
require_relative 'mutation/driver'
require_relative 'mutation/judge'

class TestMutationOrder < Minitest::Test

  include TestHelper
  include SourceAudit

  # Methods to be entered, or not: each kind that the package manager has.
  class Subject
    def several(x)
      return one(x)
    end

    def one(x) = x + 1
    def other = nil

    def self.of_the_class = new
  end

  def at(name, from = Subject.instance_method(name))
    file, line = from.source_location
    return "#{file.delete_prefix(Reach::Recorder::ROOT)}:#{line}"
  end

  def recorded(*methods)
    Dir.mktmpdir do |dir|
      asked, told = File.join(dir, "methods"), File.join(dir, "reach")
      File.write(asked, methods.join("\n"))
      r = Reach::Recorder.new(asked)
      yield r
      r.write(told)
      return JSON.parse(File.read(told))
    end
  end

  # A one-line method too, which has no line of its own for a coverage of
  # lines; and each name is that of its own method.
  def test_what_a_test_enters
    klass = at(:of_the_class, Subject.method(:of_the_class))
    all = [at(:several), at(:one), at(:other), klass]
    got = recorded(*all) { |r|
      assert_equal 2, r.during("both") { Subject.new.several(1) }
      r.during("one") { Subject.new.one(1) }
      r.during("the class") { Subject.of_the_class }
      r.during("nothing") { 1 }
    }
    assert_equal [["both", [at(:one), at(:several)].sort],
                  ["one", [at(:one)]],
                  ["the class", [klass]],
                  ["nothing", []]],
                 got.map { |name, _, enters| [name, enters.sort] }
    assert got.all? { |_, secs, _| secs >= 0 }
  end

  REACH = Reach.new([["dear, enters", 2.0, ["f:1"]],
                     ["cheap", 0.1, []],
                     ["cheap, enters", 0.2, ["f:1", "f:9"]],
                     ["dear", 1.0, ["f:9"]]])

  def test_those_that_enter_it_are_first_and_all_are_there
    assert_equal ["cheap, enters", "dear, enters", "cheap", "dear"],
                 REACH.order("f:1")
    for unknown in ["f:2", nil] do
      assert_equal ["cheap", "cheap, enters", "dear", "dear, enters"],
                   REACH.order(unknown)
    end
    assert_match(/3 methods, 1 that no test .* median 2 of 4 tests/,
                 REACH.summary(%w[f:1 f:2 f:9]))
  end

  # What the run is made of: every test of the suite but for the audits, and
  # the sample of the lane, all of it.
  def test_nothing_is_left_out
    names = Judge.parts.map(&:name)
    assert_equal names.uniq, names
    tests = Minitest::Runnable.runnables.flat_map { |k|
      next [] if k.include?(SourceAudit) || k == TestExhaustive
      k.public_instance_methods.grep(/\Atest_/).map { |m| "#{k}##{m}" }
    }
    assert_empty tests - names
    assert_equal Exhaustive::SHAPES.length + 1, (names - tests).length

    n, seed = TestExhaustive::SAMPLE, TestExhaustive::DEFAULT_SEED
    shapes = Exhaustive::SHAPES.keys
    assert_equal Exhaustive.sample_ids(n, seed: seed),
                 shapes.flat_map { |s|
                   Exhaustive.sample_ids(n, seed: seed, shapes: [s])
                 }
  end

  # One run of the judge over parts that say their name, and fail or not.
  def judged(parts, order: nil, last: nil)
    ran = []
    all = parts.map { |name, failure|
      Judge::Part.new(name, -> { ran << name; failure })
    }
    Dir.mktmpdir do |dir|
      names = File.join(dir, "order")
      File.write(names, order.join("\n")) if order
      ENV.update("MUTATION_ORDER" => (names if order),
                 "MUTATION_LAST" => last)
      ok = nil
      Judge.stub(:parts, all) {
        capture_output { ok = Judge.run(nil) }
      }
      return [ok, ran]
    end
  ensure
    ENV.update("MUTATION_ORDER" => nil, "MUTATION_LAST" => nil)
  end

  def test_the_run_ends_at_the_first_failure
    fine = { "a" => nil, "b" => nil, "c" => nil }
    assert_equal [true, %w[a b c]], judged(fine)
    parts = fine.merge("b" => "it is wrong")
    assert_equal [false, %w[a b]], judged(parts)
    # Those that the order does not name run too, after it.
    assert_equal [false, %w[c a b]], judged(parts, order: %w[c])
    assert_equal [true, %w[c a]], judged(parts, order: %w[c a], last: "a")
    assert_equal [false, %w[b]], judged(parts, order: %w[b a], last: "a")
  end

  # The control runs the order of each method on the code as it is, up to the
  # last test that killed one of its mutants. Where that fails no kill counts.
  def test_a_kill_counts_if_the_same_tests_pass_without_the_mutant
    where = { m1: "f:1", m2: "f:1", m3: "f:9", m4: "f:9" }
    v = ->(m, status, by) { Mutation::Verdict.new(m, status, 0, "", by) }
    verdicts = [v.(:m1, :killed, "cheap, enters"), v.(:m2, :killed, "cheap"),
                v.(:m3, :killed, "dear"), v.(:m4, :survived, "dear, enters")]
    asked = []
    worker = Object.new
    worker.define_singleton_method(:run_control) { |names, last, timeout:|
      asked << [names.first, last]
      last == "dear" ? [:killed, "it fails\nas it is\n"] : [:survived, ""]
    }
    out = StringIO.new
    each = ->(items, **, &work) { items.each { |x| work.call(worker, x) } }
    bad = Mutation.stub(:each_in_a_worker, each) {
      Mutation.control(verdicts, where, REACH, jobs: 1, ruby: "ruby",
                       timeout: 1, out: out)
    }
    assert_equal ["f:9"], bad
    assert_equal [["cheap, enters", "cheap"], ["cheap, enters", "dear"]], asked
    assert_match(/2 orders without a mutant: 1 fail/, out.string)
    assert_match(/no kill in f:9 counts .*\n +it fails\n +as it is/, out.string)
  end

  # The method around a mutant, by its first line, whatever is in between.
  def test_the_method_of_a_mutant
    path = File.join(Mutation::PKGMGR, "world.rb")
    ms = Mutation.sites(path, File.binread(path)).map { |s|
      Mutation::Mutant.new(s, path)
    }
    lines = File.readlines(path)
    assert_operator ms.length, :>, 30
    for m, where in Mutation.methods_of(ms) do
      file, line = where.split(":")
      assert_equal "scripts/pkgmgr/world.rb", file
      assert_match(/^ *def /, lines[line.to_i - 1])
      assert_operator line.to_i, :<=, m.site.line
      assert_empty lines[line.to_i...m.site.line - 1].grep(/^  def /)
    end
  end
end
