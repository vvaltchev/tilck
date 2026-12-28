# SPDX-License-Identifier: BSD-2-Clause
#
# THE RUNNER: one case, many cases, and the check that the comparison
# works before it is believed.
#
# One case is: reset, build the shape's registry, build the world IN
# MEMORY (a World of the installs the candidates stand for, with no
# tree behind them), parse the argv with main's own parser into a
# Request, hand it to the planner (Planner.step) and to the model
# (Model.step), and compare the world each says the command line
# leaves, and the exit code; and check that each build of the plan
# finds what it needs when its turn comes. Nothing is written and nothing
# is scanned: what a command line does is a value, and the two values
# are compared. What the executor makes of a plan is judged once per
# kind of action, on disk, in test_executor.rb; and the laws around
# every command line the suite drives compare the planner's answer
# with the tree as well (tests/laws.rb, L1_executor).
#
# The self-test comes first, always. A comparison that cannot find a
# subject equal to itself has no business reporting differences: the
# runner checks that a world built in memory equals the scan of the
# same world built on disk, that the planner and the model each give
# one answer twice, that an empty plan applied is the identity, and
# that a planted disagreement is seen -- and refuses to run the lane
# if any of those fail.
#
# The full lane forks one process per shape: the cases of a shape are
# independent and a process keeps its own package manager singleton,
# which is exactly the isolation the cases need.
#

require 'stringio'
require 'tmpdir'
require 'etc'
require_relative 'domain'
require_relative 'records'
require_relative '../laws'
require_relative '../model/bridge'
require_relative '../../main'

module Exhaustive

  Result = Struct.new(:id, :ok, :detail) do
    def to_s = ok ? "ok #{id}" : "FAIL #{id}\n#{detail}"
  end

  # The harness methods live in TestHelper as instance methods; one
  # object carries them here.
  class Harness
    include TestHelper
  end

  module_function

  def harness = (@harness ||= Harness.new)

  # --- the lane's surroundings ---------------------------------------------

  # What every case runs inside: a fake toolchain, so that no path
  # names the real one and the arches have their fake compiler
  # version; the externals stubbed; and the manager's own reading of
  # the tree refused, since the world is an argument here and a
  # planner that read the tree behind the argument's back would read
  # an empty one and be wrong in silence.
  def in_lane
    on_disk do
      pm = pkgmgr
      pm.define_singleton_method(:world) {
        raise "the lane's world is an argument: nothing reads the tree"
      }
      begin
        yield
      ensure
        pm.singleton_class.send(:remove_method, :world)
      end
    end
  end

  # The same surroundings with the tree readable: for the one check
  # that builds a world on disk to hold the value to. What the cases
  # share (fixtures_for) names paths under the toolchain of the block
  # it was built in, so it is forgotten at both ends.
  def on_disk
    h = harness
    forget_fixtures!
    h.with_fake_tc do
      h.with_stubbed_externals do
        yield
      end
    end
  ensure
    forget_fixtures!
  end

  # --- one case -------------------------------------------------------------

  # The case's registry: the shape's packages, registered fresh.
  def register(shape)
    pkgs = SHAPES.fetch(shape).call
    pkgs.each { |p| pkgmgr.register(p) }
    pkgmgr.default_stack = STACK_A
    return pkgs.to_h { |p| [p.name, p] }
  end

  # What the cases of one shape share, built once and kept while the
  # shape is the one being run: the registry -- a package is bound
  # per question and carries nothing over, so one set serves every
  # case -- and each world as the model's keys; per command line, what main
  # and the model read in it (Asked); and per context and stack, the scope,
  # the model's view of the registry, and each world as a World (Place). A
  # world, a context and a line are the same objects for every case that has
  # them (the tables are built once), so they are the keys themselves: to
  # compare a scope field by field, twice per case, was a good part of a
  # case. The registry is reset when the shape changes; a case is then the
  # two steps and the comparison, which is what it costs.
  Asked = Struct.new(:req, :of_the_model, :stack)
  Place = Struct.new(:scope, :worlds, :registry, :inv)

  class Fixtures

    attr_reader :shape, :by_name, :keys

    def initialize(shape, by_name)
      @shape = shape
      @by_name = by_name
      @keys = {}.compare_by_identity
      @asked = {}.compare_by_identity
      @places = {}.compare_by_identity
    end

    def asked(line)
      return @asked[line] ||= begin
        req = Main.request_of(Main.parse_options(line.argv.dup))
        # -H, as main takes it: the stack the run is in, once the compiler
        # package says it can build it.
        Asked.new(req.with(answer: line.answer),
                  Model.parse(line.argv).with(answer: line.answer),
                  req.stack || STACK_A)
      end
    end

    def place(ctx, stack)
      return (@places[ctx] ||= {})[stack.to_s] ||= begin
        scope = Exhaustive.scope_for(ctx, stack: stack)
        Place.new(scope, {}.compare_by_identity, Bridge.registry(scope),
                  Bridge.inv(scope))
      end
    end
  end

  def fixtures_for(shape)
    return @fixtures if @fixtures && @fixtures.shape == shape
    harness.reset_pkgmgr!
    @fixtures = Fixtures.new(shape, register(shape))
    return @fixtures
  end

  # ...and forgotten whenever the registry is rebuilt behind it: at
  # the ends of the lane's surroundings, and by the self-tests, which
  # build registries of their own.
  def forget_fixtures! = @fixtures = nil

  def run_case(c)

    f = fixtures_for(c.shape)
    asked = f.asked(c.line)
    req = asked.req
    at = f.place(c.ctx, asked.stack)
    scope = at.scope
    keys = f.keys[c.world] ||= keys_of(c.world)
    world = at.worlds[c.world] ||= world_with(keys, c.world, f, scope)

    got = if req.stack && !pkgmgr.stack_compiler&.installable_versions
                                  &.include?(req.stack)
      Outcome.refused(world, "Unknown host GCC stack: #{req.stack}")
    else
      Planner.step(pkgmgr, world, req, scope)
    end
    want = Model.step(at.registry, keys, asked.of_the_model, at.inv)

    # The world as it was has the keys that it had (world_with).
    left = got.world.equal?(world) ? keys : Bridge.keys_of_world(got.world)
    problems = compare(c.argv, keys, left, got, want)
    problems += unprepared(c.argv, at.registry, world, got) if !req.dry
    detail = problems.empty? ? "" : "#{c}\n#{problems.join("\n\n")}"
    return Result.new(c.id, problems.empty?, detail)
  rescue StandardError => e
    return Result.new(c.id, false, "#{c}\nraised #{e.class}: #{e.message}\n" +
                                   e.backtrace.first(8).join("\n"))
  end

  # The World of some candidates, whose keys are `keys`: asked once, here.
  def world_with(keys, cands, f, scope)
    w = world_of(cands, f.by_name, scope)
    raise "a world and its keys differ" if Bridge.keys_of_world(w) != keys
    return w
  end

  # The planner's outcome against the model's: the world each leaves
  # (`left`: the planner's, as keys), and the exit code. Words, empty when
  # they agree.
  def compare(argv, before, left, got, want)
    out = []
    if left != want.world
      out << "L1_planner  #{argv.join(' ')}\n" +
             Laws.worlds(before, left, want.world, subject: "planner")
    end
    if got.rc != want.rc
      out << "rc  #{argv.join(' ')}\n  planner: #{got.rc}\n" \
             "  model:   #{want.rc}"
    end
    # What -u says of the installs that stay.
    said = Bridge.breaks_said(got.breaks)
    if (got.breaks || want.out.start_with?("breaks")) && said != want.out
      out << "says  #{argv.join(' ')}\n  planner: #{said}\n" \
             "  model:   #{want.out}"
    end
    # What the check says, and not only that it says something.
    if argv.include?("--check-for-updates") && got.message.nil? &&
       got.notes.join("\n") != want.out
      out << "says  #{argv.join(' ')}\n  planner: #{got.notes}\n" \
             "  model:   #{want.out.lines(chomp: true)}"
    end
    return out
  end

  # THE LAW OF THE ORDER: each build finds, in the world as the actions
  # before it have left it, all that its package needs, however far, at
  # the versions that the request bound. The worlds that compare() holds
  # against each other are the ones at the end, and say nothing of it.
  # What a package needs is asked of the model.
  def unprepared(argv, reg, world, got)
    out = []
    for a in got.plans.flat_map(&:actions) do
      b = a.is_a?(Replace) ? a.build : a
      if b.is_a?(Build)
        here = Bridge.keys_of_world(world)
        gone = Model.closure_of(reg, b.name, b.scope).reject { |n|
          Model.installed?(here, reg[n], b.bound.fetch(n), b.scope)
        }
        out << "L6_order  #{argv.join(' ')}\n  #{a}: without " \
               "#{gone.join(', ')}" if !gone.empty?
      end
      world = Plan.new(actions: [a], scope: nil, bound: {}, notes: [])
                  .apply(pkgmgr, world)
    end
    return out
  end

  # The candidates of a world as the model's keys.
  def keys_of(cands)
    return cands.map { |x|
      Model::Key.new(name: x.name, ver: x.ver, coords: x.coords,
                     record: x.record, origin: x.origin, mark: x.mark,
                     against: x.against)
    }.to_set
  end

  # --- the self-test --------------------------------------------------------

  # Each check is a comparison that must come out EQUAL. Returns the
  # problems found, empty when the instrument can be trusted.
  def self_test
    problems = world_self_test + in_lane { planner_self_test }
    forget_fixtures!
    return problems
  end

  # A world built in memory is the world built on disk: for two
  # two-install worlds per shape, one of them with an install that is not
  # whole, and one more where a version can be gone, fake_install each
  # candidate, scan the tree, and hold the scan
  # to the value -- every field of every install, path included, and the
  # record once judged.
  def world_self_test

    problems = []
    h = harness

    # Looked for among the worlds, not among the cases: a shape without one
    # of a kind is looked through to its end, and every mutant waits for it.
    kinds = [[], [:broken], [:unknown]]
    picked = SHAPES.keys.product(kinds).filter_map { |shape, kind|
      w = tables_for(shape).worlds.find { |x|
        x.length == 2 &&
          x.map(&:record).uniq & %i[broken unknown] == kind
      }
      [shape, w] if w
    }
    ctx = CONTEXTS.first

    for shape, cands in picked do
      h.reset_pkgmgr!
      by_name = register(shape)

      # A tree of its own per shape, under the case's context.
      on_disk do
        h.with_context(ARCH: ctx.arch, BOARD: ctx.board) do
          scope = scope_for(ctx)
          built = world_of(cands, by_name, scope)
          cands.each { |cand|
            h.fake_install(by_name.fetch(cand.name), cand.ver,
                           at: cand.coords,
                           record: cand.record == :unknown ? :changed
                                                           : cand.record,
                           origin: cand.origin, mark: cand.mark,
                           against: cand.against)
          }
          read = World.scan(pkgmgr.all_packages)
          if read.installs.to_set != built.installs.to_set
            problems << "#{shape}: the world built in memory is not the " \
                        "world on disk:\n  memory: " \
                        "#{built.installs.map(&:to_s)}\n  disk:   " \
                        "#{read.installs.map(&:to_s)}"
          end
          judged = read.judged(pkgmgr, scope)
          a = Bridge.keys_of_world(built).map(&:to_s).sort
          b = Bridge.keys_of_world(judged).map(&:to_s).sort
          if a != b
            problems << "#{shape}: the records differ once judged:\n" \
                        "  memory: #{a}\n  disk:   #{b}"
          end
        end
      end
    end

    return problems
  end

  # The planner and the model each give one answer twice, an empty
  # plan applied is the identity, and a planted disagreement is seen.
  def planner_self_test

    problems = []
    h = harness
    c = each_case(["target_2v"]).find { |x| x.world.length == 2 }
    h.reset_pkgmgr!
    by_name = register(c.shape)
    scope = scope_for(c.ctx)
    world = world_of(c.world, by_name, scope)
    req = Main.request_of(Main.parse_options(c.argv.dup))
    a = Bridge.keys_of_world(Planner.step(pkgmgr, world, req, scope).world)
    b = Bridge.keys_of_world(Planner.step(pkgmgr, world, req, scope).world)
    problems << "the planner is not deterministic" if a != b

    reg = Bridge.registry(scope)
    ask = -> { Model.step(reg, keys_of(c.world), Model.parse(c.argv),
                          Bridge.inv(scope)) }
    problems << "the model is not deterministic" if ask.call != ask.call

    same = Plan.new(actions: [], scope: scope, bound: {}, notes: [])
               .apply(pkgmgr, world)
    if same.installs.to_set != world.installs.to_set
      problems << "an empty plan applied is not the identity"
    end

    # ...and a planted disagreement is seen.
    wrong = Outcome.ok(World.of([]))
    if compare(c.argv, keys_of(c.world), Set.new, wrong,
               Model::Outcome.new(0, keys_of(c.world), "")).empty?
      problems << "a planted disagreement went unreported"
    end

    return problems
  end

  # --- the sample -----------------------------------------------------------

  # The fixed-seed sample every `-t` runs (tests/test_exhaustive.rb): the
  # cases that disagree, as Results, empty when all agree. `shapes`: what is
  # in it of these only, as a run that judges a mutant asks for it, a part
  # at a time (mutation/judge.rb). `ids` names the cases instead of a sample
  # -- the one a failure printed.
  def sample_problems(n, seed:, ids: nil, shapes: SHAPES.keys)
    ids ||= sample_ids(n, seed: seed, shapes: shapes)
    failed = []
    in_lane do
      for id in ids do
        r = run_case(case_by_id(id))
        failed << r if !r.ok
      end
    end
    return failed
  end

  # --- many cases -----------------------------------------------------------

  Summary = Struct.new(:shape, :total, :failed, :seconds)

  # `progress`, when given, is told (done, failed, seconds) every
  # PROGRESS_CASES cases: a shape of sixty thousand runs for minutes,
  # and a lane that says nothing for minutes looks hung.
  PROGRESS_CASES = 500

  # One part of a shape: the cases of every PARTS-th world from PART on. A
  # shape is cut into parts of about PART_CASES, and the parts of every
  # shape are the lane's work: with one process per shape, the lane
  # took as long as its biggest shape however many cores there were
  # -- ten minutes for target_2v on CI, while the rest sat finished.
  PART_CASES = 40_000

  def parts_of(shape) = [(count(shape) / PART_CASES.to_f).ceil, 1].max

  def run_shape(shape, part: 0, parts: 1, limit: nil, progress: nil)
    failed = []
    total = 0
    t0 = Process.clock_gettime(Process::CLOCK_MONOTONIC)
    now = -> { Process.clock_gettime(Process::CLOCK_MONOTONIC) - t0 }

    each_case([shape], part: part, parts: parts) { |c|
      break if limit && total >= limit
      total += 1
      r = run_case(c)
      failed << r if !r.ok
      if progress && total % PROGRESS_CASES == 0
        progress.call(total, failed.length, now.call)
      end
    }

    return [Summary.new(shape, total, failed.length, now.call), failed]
  end

  # --- what a part tells the lane -------------------------------------------

  # A part's process and the lane share files in one directory, and the
  # lane reads them while the parts are still writing: the progress
  # reports, every PROGRESS_SECONDS, wherever a part has got to. So no
  # file is ever rewritten in place -- the lane could open it between
  # the truncation and the write, read nothing, and die on it, as it
  # did on CI -- but written beside its name and renamed over it. A
  # rename within one directory is atomic: the name holds the old
  # content or the new, whole, at every instant, and a reader that
  # opened the old file goes on reading the old file.
  def publish(path, bytes)
    tmp = "#{path}.tmp"
    File.binwrite(tmp, bytes)
    File.rename(tmp, path)
  end

  def result_path(dir, shape, part) = File.join(dir, "#{shape}.#{part}")

  def progress_path(dir, shape, part)
    return "#{result_path(dir, shape, part)}.progress"
  end

  Progress = Struct.new(:done, :failed, :seconds)

  def write_progress(path, done, failed, seconds)
    publish(path, "#{done} #{failed} #{seconds}")
  end

  # A part's last report, nil before its first. Once there, the name
  # stays until the lane is over: publish replaces it, nothing removes
  # it. Anything but a whole report is refused, loudly -- it can only
  # be a bug here, and a count read as zero is one nothing would show.
  def read_progress(path)
    return nil if !File.file?(path)
    fields = File.read(path).split
    if fields.length != 3
      raise "#{path}: not a progress report: #{fields.join(' ').inspect}"
    end
    return Progress.new(Integer(fields[0]), Integer(fields[1]),
                        Float(fields[2]))
  end

  # One part, in the process forked for it: its progress while it
  # runs, its Summary and failures once done, both published. The
  # process ends with exit! whatever happens, never by unwinding into
  # the at_exit hooks it inherited (the test runner's): a part that
  # raises says so on stderr and exits 1, and the lane, which checks
  # how every part ended, reports it.
  # Ruby compiles the methods that run often, if it can and is asked to: a
  # part is some forty thousand cases of the same few hundred methods, and
  # takes two thirds of the time then. The answers are the same.
  def compile_what_runs_often
    return if !defined?(RubyVM::YJIT)
    RubyVM::YJIT.enable if RubyVM::YJIT.respond_to?(:enable)
  end

  def run_part(dir, shape, part, limit)
    rc = 1
    begin
      $stdout.reopen(File::NULL)
      compile_what_runs_often
      f = progress_path(dir, shape, part)
      out = in_lane {
        run_shape(shape, part: part, parts: parts_of(shape), limit: limit,
                  progress: ->(*a) { write_progress(f, *a) })
      }
      publish(result_path(dir, shape, part), Marshal.dump(out))
      rc = 0
    rescue Exception => e
      $stderr.puts("exhaustive: #{shape} part #{part + 1}/" \
                   "#{parts_of(shape)} raised #{e.class}: #{e.message}",
                   Array(e.backtrace).first(8))
    ensure
      exit!(rc)
    end
  end

  # How a part's process ended, when not well.
  def death_of(status)
    return "killed by signal #{status.termsig}" if status.signaled?
    return "exit status #{status.exitstatus}"
  end

  PROGRESS_SECONDS = 30

  # How soon the lane sees that a part has ended, and starts the next one.
  LOOK_SECONDS = 0.02

  # The full lane: every part of every shape in a process of its own,
  # biggest shapes first, results through a file each; a summary per
  # shape once its parts are all in, every failure printed by the
  # parent -- and, while they run, a progress line per shape every
  # half minute. The seconds a shape reports are the CPU seconds of
  # all its parts. A part whose process did not end well fails the
  # lane, by name: its cases were not judged.
  def run_all(shapes: SHAPES.keys, limit: nil, jobs: nil)

    problems = self_test
    if !problems.empty?
      puts "exhaustive: the instrument failed its self-test:"
      problems.each { |p| puts "  #{p}" }
      return false
    end

    # The records first (records.rb): the shapes take their verdicts
    # for granted.
    misjudged = Records.problems
    printf("  %-14s %7d cases  %4d failed\n", "records",
           Records.cases.length, misjudged.length)
    misjudged.each { |r| puts; puts r }

    units = shapes.sort_by { |sh| -count(sh) }.flat_map { |sh|
      (0...parts_of(sh)).map { |part| [sh, part] }
    }
    pending = shapes.to_h { |sh| [sh, parts_of(sh)] }
    jobs ||= [Etc.nprocessors, units.length].min
    dir = Dir.mktmpdir("pkgmgr-exhaustive-")
    $stdout.sync = true       # progress reaches a log as it happens
    queue = units
    running = {}
    died = {}                 # [shape, part] => how its process ended
    all_ok = misjudged.empty?

    # A shape's result, from the parts that published one; a part that
    # died has none to read, and is named instead.
    print_summary = ->(shape) {
      n = parts_of(shape)
      parts = (0...n).filter_map { |part|
        next if died.key?([shape, part])
        Marshal.load(File.binread(result_path(dir, shape, part)))
      }
      total = parts.sum { |s, _| s.total }
      failed = parts.sum { |s, _| s.failed }
      seconds = parts.sum { |s, _| s.seconds }
      all_ok = false if failed > 0
      printf("  %-14s %7d cases  %4d failed  %6.1fs\n",
             shape, total, failed, seconds)
      (0...n).each { |part|
        next if !died.key?([shape, part])
        printf("  %-14s part %d/%d died (%s): its cases were not judged\n",
               shape, part + 1, n, died[[shape, part]])
      }
      parts.each { |_, bad| bad.each { |r| puts; puts r.to_s } }
    }

    # Every shape with a part running, as far as its parts have got:
    # read from the files their processes keep current, printed every
    # PROGRESS_SECONDS.
    print_progress = -> {
      running.values.map(&:first).uniq.sort.each { |shape|
        got = (0...parts_of(shape)).filter_map { |part|
          read_progress(progress_path(dir, shape, part))
        }
        printf("  %-14s %7d/%-7d      %4d failed  %6.1fs ...\n",
               shape, got.sum(&:done), count(shape), got.sum(&:failed),
               got.sum(&:seconds))
      }
    }

    last = Process.clock_gettime(Process::CLOCK_MONOTONIC)

    while !queue.empty? || !running.empty?
      while running.length < jobs && !queue.empty?
        shape, part = queue.shift
        pid = Process.fork { run_part(dir, shape, part, limit) }
        running[pid] = [shape, part]
      end

      # The parts' own processes, each by its pid and with how it
      # ended: a wait for any child would take one the lane never
      # started, and a part that died has published nothing to read.
      ended = running.keys.filter_map { |pid|
        _, status = Process.wait2(pid, Process::WNOHANG)
        [pid, status] if status
      }
      ended.each { |pid, status|
        shape, part = running.delete(pid)
        if !status.success?
          died[[shape, part]] = death_of(status)
          all_ok = false
        end
        pending[shape] -= 1
        print_summary.call(shape) if pending[shape] == 0
      }
      next if !ended.empty?

      sleep LOOK_SECONDS
      if Process.clock_gettime(Process::CLOCK_MONOTONIC) - last >=
         PROGRESS_SECONDS
        print_progress.call
        last = Process.clock_gettime(Process::CLOCK_MONOTONIC)
      end
    end

    FileUtils.rm_rf(dir)
    return all_ok
  end
end
