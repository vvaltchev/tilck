# SPDX-License-Identifier: BSD-2-Clause
#
# THE MUTATION DRIVER: which files, which methods, and how a mutant is
# run and judged.
#
# Scope is the logic core -- placement, identity, scoping, resolution,
# staleness -- whole files where the file is that, and named methods
# where a file mixes the core with everything else. A mutant outside
# the scope is not a question this asks.
#
# A mutant runs in its own copy of the tree: the file is rewritten
# there, the suite runs there against a fake toolchain, and the copy
# is restored afterwards. A copy of the three directories the suite
# reads is all a worker needs -- not a git worktree, which needs a
# repository, and a stock CI image checks the tree out as a tarball
# when git is not installed yet. Copies are cheap, isolate a crash,
# and let several mutants run at once. The Ruby that runs the suite is
# the one running this.
#
# Judgement: killed if the suite fails, survived if it passes, and a
# timeout if it hangs. A survivor is a missing test; a timeout is a
# walk that nothing bounds, which is a defect in the code and not in
# the tests. The report names the line either way.
#

require 'set'
require 'tmpdir'
require 'fileutils'
require 'timeout'
require_relative 'operators'
require_relative 'reach'

module Mutation

  PKGMGR = File.expand_path("../..", __dir__)      # scripts/pkgmgr
  MAIN_DIR = File.expand_path("../..", PKGMGR)      # the repository

  # Whole files in scope.
  FILES = %w[coords.rb stack_id.rb host.rb host_abi.rb system_compiler.rb
             stack_manifest.rb record.rb table.rb source_pins.rb
             cache_hashes.rb lock.rb system_libs.rb base_env.rb
             install_selector.rb dep_resolver.rb sysroot.rb
             version_solver.rb build_inputs.rb layout.rb
             tilck_stack.rb planner.rb plan.rb request.rb
             program.rb stops.rb world.rb whole.rb].freeze

  # Files where only these methods are in scope.
  METHODS = {
    "early_logic.rb" => %w[canonical_cmd binary_of host_cc_commands
                           remove_tree],
    "recipe.rb" => %w[canon spelled digest reads writes repository_files
                      strings_in],
    "executor.rb" => %w[build replace undoing bound per_install put_in_place
                        accept record remove take_out keep put_back drop
                        recompose_all recompose mend_the_sysroots
                        add_missing_sources
                        settle forget_the_kept move aside_of
                        holding_the_sysroot sweep_the_garbage discard
                        refuse_outside remove_empty_parents
                        run act attempt recompose_after_removals accepted?
                        remove_all say_it_is_whole compiler_anywhere],
    "source_ref.rb" => %w[download],
    "portability.rb" => %w[resolve_libs listed],
    "elfhack.rb" => %w[build_steps],
    "gtest.rb" => %w[build_steps],
    "package.rb" => %w[
      host_compiler_gnu17 build_tokens host_cc record_of
      build_files patch_files patch_dirs repository_files compared_paths
      rebuild_from_config configure
      coords target_board board_bsp board_supported? arch_supported?
      host_supported? own_host_supported? supported? target? noarch?
      scope_at build_inputs_state_of build_inputs_changed?
      find_install installed? install_prefix install_dir pkg_dir_at
      fresh_source
      needs_upgrade? behind? syscc_package_get_install_list
      regular_target_package_get_install_list
      noarch_package_get_install_list stack_coords_on_disk stack_gcc_ver
      default_cc install_archs get_install_list read_install_list
      stack_of_install future_install with_mark
      links_the_host? host_libs_of stack_parts needed_by_tilck?
      whole? hold_place clear_place stack_compiler_dir
    ],
    "package_manager.rb" => %w[
      env_scope stack_coords uninstall
      uninstall_selector uninstall_where
      resolve_install_plan install resolved_versions_for
      host_world_names compute_host_world_names host_world_roots
      known_versions builds?
      get_stale_packages get_stale_installs get_upgradable_packages
      check_inputs built_against deps_of_install replace
      needs_of_install coords_of_install_for
      install_graph held_by held_in_stack refresh
      installs_changed!
      build_dep_graph clean get_installed_compilers
      compose_stack_sysroot sysroot_fragments_of sysroot_left_behind?
    ],
    "main.rb" => %w[select_host_stack request_of run_outcome run_act
                    ask_about],
    "term.rb" => %w[choose interactive?],
  }.freeze

  Mutant = Struct.new(:site, :file) do
    def id = site.id
  end

  # `by`: the test that the run was in when it ended; nil if it came to none.
  Verdict = Struct.new(:mutant, :status, :seconds, :tail, :by)
  # status: :killed | :survived | :timeout | :error

  module_function

  # --- sites ----------------------------------------------------------------

  def all_mutants

    out = []

    for f in FILES do
      path = File.join(PKGMGR, f)
      src = File.binread(path)
      skip = equivalent_lines(src)
      sites(path, src).each { |s|
        out << Mutant.new(s, path) if !skip.key?(s.line)
      }
    end

    for f, names in METHODS do
      path = File.join(PKGMGR, f)
      src = File.binread(path)
      skip = equivalent_lines(src)
      within = method_ranges(src, names)
      sites(path, src, within: within).each { |s|
        out << Mutant.new(s, path) if !skip.key?(s.line)
      }
    end

    return out
  end

  # The method that each mutant is in, as Reach names it: "file:line", from
  # the root of the repository. The innermost one; nil outside of any.
  def methods_of(mutants)
    return mutants.group_by(&:file).flat_map { |path, ms|
      src = File.binread(path)
      file = path.delete_prefix(MAIN_DIR + "/")
      all = method_ranges(src)
      ms.map { |m|
        r = all.select { |x| x.cover?(m.site.range.begin) }.max_by(&:begin)
        [m, r && "#{file}:#{src.byteslice(0, r.begin).count("\n") + 1}"]
      }
    }.to_h
  end

  # The lines that are in scope and not mutated, each with its reason
  # (operators.rb, marked_lines).
  def excluded
    return (FILES + METHODS.keys).flat_map { |f|
      excluded_lines(File.binread(File.join(PKGMGR, f)))
        .map { |line, reason| "#{f}:#{line}  #{reason}" }
    }
  end

  # Every `# mutation: equivalent` or `excluded` annotation must still sit
  # on a line that has a site; otherwise it hides nothing and lies.
  def check_annotations

    bad = []

    for f in FILES + METHODS.keys do
      path = File.join(PKGMGR, f)
      src = File.binread(path)
      lines_with_sites = sites(path, src).map(&:line).to_set
      equivalent_lines(src).each { |line, reason|
        next if lines_with_sites.include?(line)
        bad << "#{f}:#{line}: annotated (#{reason}) but no mutation site " \
               "is on that line"
      }
    end

    return bad
  end

  # --- workers --------------------------------------------------------------

  class Worker

    attr_reader :dir

    # What the suite reads, relative to the repository root: the
    # package manager, the patches its digests hash, and the version
    # files. The subject is the WORKING tree, uncommitted edits
    # included. Nothing else -- not the toolchain, which the tests
    # never touch, and not the kernel.
    SYNCED = %w[scripts/pkgmgr scripts/patches other].freeze

    def initialize(index, ruby:)
      @ruby = ruby
      @dir = File.join(Dir.tmpdir, "pkgmgr-mutant-#{Process.pid}-#{index}")
      FileUtils.rm_rf(@dir)
      for sub in SYNCED do
        src = File.join(MAIN_DIR, sub)
        next if !File.directory?(src)
        FileUtils.mkdir_p(File.dirname(File.join(@dir, sub)))
        FileUtils.cp_r(src, File.join(@dir, sub))
      end
    end

    def path_of(file) = File.join(@dir, file.delete_prefix(MAIN_DIR + "/"))

    # `order`: the names of the tests in the order to run them (Reach).
    def run(mutant, timeout:, order:)

      names = File.join(@dir, "mutant.order")
      File.write(names, order.join("\n"))
      target = path_of(mutant.file)
      original = File.binread(target)
      File.binwrite(target, Mutation.apply(original, mutant.site))
      t0 = Process.clock_gettime(Process::CLOCK_MONOTONIC)

      status, tail = run_suite(timeout, "MUTATION_ORDER" => names)

      dt = Process.clock_gettime(Process::CLOCK_MONOTONIC) - t0
      return Verdict.new(mutant, status, dt, tail, last_part)
    ensure
      File.binwrite(target, original) if original
    end

    def run_suite(timeout, env = {})

      runner = File.join(@dir, "scripts", "pkgmgr", "tests", "run_all.rb")
      out = File.join(@dir, "mutant.log")
      # MUTATION_RUN: the runner judges, in the order that it is given, and
      # the run is over at its first failure (judge.rb). Unbuffered, so that
      # a suite killed at the timeout names the test it was in, and
      # watched, so that its stack is in the log before the kill: the two
      # facts a timeout report is otherwise without. With nothing to read,
      # whoever runs us: a mutant that gives a program our input would wait
      # at a terminal, and fail its test without one.
      pid = Process.spawn(
        { "MUTATION_RUN" => "1", "PKGMGR_TRACE" => "1",
          "PKGMGR_WATCHDOG" => (timeout * 0.8).to_i.to_s, **env },
        @ruby, runner,
        chdir: @dir, in: File::NULL, out: out, err: [:child, :out]
      )

      begin
        Timeout.timeout(timeout) { Process.wait(pid) }
      rescue Timeout::Error
        Process.kill("KILL", pid) rescue nil
        Process.wait(pid) rescue nil
        return [:timeout, tail(out, 45)]
      end

      return [$?.success? ? :survived : :killed, tail(out)]
    end

    # The name of the last test that the run came to (judge.rb says each).
    def last_part
      return File.foreach(File.join(@dir, "mutant.log"))
                 .grep(/\A    -> /).last&.strip&.delete_prefix("-> ")
    end

    # The tests of `order` up to `last`, on the code as it is.
    def run_control(order, last, timeout:)
      names = File.join(@dir, "mutant.order")
      File.write(names, order.join("\n"))
      return run_suite(timeout, "MUTATION_ORDER" => names,
                                "MUTATION_LAST" => last)
    end

    # The clean run: whether it passes, what it says, and what each test
    # costs and enters of `methods`.
    def run_clean(timeout, methods)
      asked, told = %w[methods reach].map { |n| File.join(@dir, "clean.#{n}") }
      File.write(asked, methods.join("\n"))
      status, tail = run_suite(timeout, "MUTATION_METHODS" => asked,
                                        "MUTATION_REACH" => told)
      return [status, tail, status == :survived ? Reach.read(told) : nil]
    end

    def tail(log, lines = 12) = File.read(log).lines.last(lines).join

    def remove
      FileUtils.rm_rf(@dir)
    end
  end

  # --- the run --------------------------------------------------------------

  # The whole certification, as both pmmutate and `-t --mutation` run
  # it. Returns true when every mutant in scope was killed.
  #
  # The instrument tests itself first: the UNMUTATED suite must pass
  # in a worker's copy, or nothing can be judged -- a suite that fails on
  # its own would "kill" every mutant. That run also sets the timeout:
  # a mutant is given several times what the clean suite took, so the
  # bound follows the machine rather than a number chosen elsewhere. And it
  # finds out which tests enter which method, for their order (reach.rb).
  def certify(mutants, jobs:, ruby:, timeout: nil, out: $stdout)

    out.puts "mutation: #{mutants.length} mutants, #{jobs} workers"
    excluded.each { |l| out.puts "mutation: never run: #{l}" }
    out.puts "mutation: the suite must pass unmutated first..."

    where = methods_of(mutants)
    probe = Worker.new("probe", ruby: ruby)
    begin
      t0 = Process.clock_gettime(Process::CLOCK_MONOTONIC)
      status, tail, reach = probe.run_clean(timeout || 1800,
                                            where.values.compact.uniq)
      clean = Process.clock_gettime(Process::CLOCK_MONOTONIC) - t0
    ensure
      probe.remove
    end

    if status != :survived
      out.puts "mutation: the unmutated suite did not pass " \
               "(#{status}); refusing to judge anything:"
      out.puts tail
      return false
    end

    timeout ||= [120, (clean * 5).ceil].max
    out.puts format("mutation: clean suite %.0fs, timeout %ds per mutant",
                    clean, timeout)
    out.puts reach.summary(where.values.compact.uniq)

    verdicts = []
    lock = Mutex.new

    order = ->(m) { reach.order(where[m]) }
    run(mutants, jobs: jobs, ruby: ruby, timeout: timeout,
        order: order) { |v|
      lock.synchronize {
        verdicts << v
        mark = { killed: "killed  ", survived: "SURVIVED",
                 timeout: "TIMEOUT ", error: "error   " }[v.status]
        out.printf("  [%4d/%4d] %s  %5.1fs  %s\n", verdicts.length,
                   mutants.length, mark, v.seconds, v.mutant.site)
        out.flush
      }
    }

    false_kills = control(verdicts, where, reach, jobs: jobs, ruby: ruby,
                          timeout: timeout, out: out)

    by = verdicts.group_by(&:status).transform_values(&:length)
    survivors = verdicts.select { |v| v.status == :survived }
    hung = verdicts.select { |v| v.status == :timeout }

    out.puts
    out.puts "mutation: #{verdicts.length} mutants: #{by[:killed] || 0} " \
             "killed, #{hung.length} timed out, #{survivors.length} survived"
    out.puts "mutation: #{verdicts.count { |v| v.by.nil? }} of them before " \
             "the first test, as the files were loaded"
    out.puts format("mutation: %.2f s for a mutant, at the mean",
                    verdicts.sum(&:seconds) / [verdicts.length, 1].max)

    if !survivors.empty?
      out.puts
      out.puts "SURVIVORS -- each is a test that does not exist:"
      survivors.sort_by { |v| [v.mutant.file, v.mutant.site.line] }
               .each { |v| out.puts "  #{v.mutant.site}" }
    end

    # A mutant that hangs is not caught; it is waited out. The suite
    # would have hung too, and a hang is the one failure nothing
    # downstream can report. Whether the walk it broke has no bound
    # or merely a far one is what the tail says: the test the suite
    # was in when it was killed is its last line.
    if !hung.empty?
      out.puts
      out.puts "TIMEOUTS -- the suite was killed at the budget; the test " \
               "it was in is the last line of each:"
      hung.sort_by { |v| [v.mutant.file, v.mutant.site.line] }
          .each { |v|
            out.puts "  #{v.mutant.site}"
            v.tail.lines.each { |l| out.puts "      #{l.rstrip}" }
          }
    end

    return survivors.empty? && hung.empty? && false_kills.empty?
  end

  # THE CONTROL. A kill says something of the mutant only if the same tests
  # pass in the same order without it. The clean run is one order, and each
  # method has one of its own, the same in every run: a test that cannot be
  # the first one would kill all the mutants of some method, always, and
  # nobody would see that nothing else does. So each of these orders is run
  # on the code as it is, up to the last test that has killed. Returns the
  # methods for which that fails, having said why.
  def control(verdicts, where, reach, jobs:, ruby:, timeout:, out:)

    t0 = Process.clock_gettime(Process::CLOCK_MONOTONIC)
    killed = verdicts.select { |v| v.status == :killed && v.by }
    orders = killed.group_by { |v| where[v.mutant] }.map { |method, vs|
      names = reach.order(method)
      [method, names, vs.map(&:by).max_by { |n| names.index(n) }]
    }
    bad = []
    each_in_a_worker(orders, jobs: jobs, ruby: ruby) { |w, order|
      method, names, last = order
      status, tail = w.run_control(names, last, timeout: timeout)
      bad << [method, status, tail] if status != :survived
    }
    secs = Process.clock_gettime(Process::CLOCK_MONOTONIC) - t0
    out.puts format("mutation: the control, %d orders without a mutant: " \
                    "%d fail (%.0fs)", orders.length, bad.length, secs)
    for method, status, tail in bad do
      out.puts "  no kill in #{method || "no method"} counts (#{status}):"
      tail.lines.each { |l| out.puts "      #{l.rstrip}" }
    end
    return bad.map(&:first)
  end

  # Run `mutants` over `jobs` workers; yields each verdict as it lands.
  # `order` says the order of the tests for one of them.
  def run(mutants, jobs:, ruby:, timeout:, order:, &on_verdict)
    each_in_a_worker(mutants, jobs: jobs, ruby: ruby) { |w, m|
      on_verdict.call(w.run(m, timeout: timeout, order: order.(m)))
    }
  end

  # The block with a worker and an item, for each of `items`, `jobs` at once.
  def each_in_a_worker(items, jobs:, ruby:)

    workers = (0...jobs).map { |i| Worker.new(i, ruby: ruby) }
    queue = items.dup
    threads = workers.map { |w|
      Thread.new {
        while (x = queue.shift)
          yield w, x
        end
      }
    }
    threads.each(&:join)
  ensure
    workers&.each(&:remove)
  end
end
