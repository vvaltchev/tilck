# SPDX-License-Identifier: BSD-2-Clause

#
# Pure dependency-resolution algorithms for the package manager.
#
# Every function operates on a plain graph hash:
#
#   { "pkg_name" => ["dep_name1", "dep_name2", ...], ... }
#
# No Package objects, no filesystem, no global state — so the module
# is trivially testable with minitest.
#

require 'set'

module DepResolver

  class CycleError < StandardError; end
  class MissingDepError < StandardError; end

  # INTERNAL ERROR: a walk that took more steps than a finite graph
  # allows, which only a bug in this code can produce. Not a cycle --
  # cycles are named as such -- but a walk that is broken: a loop
  # condition inverted, a queue fed nils, a graph that grows under
  # the walk. Raised rather than hung, because the package manager
  # once sat in an infinite loop and a hang is the one failure that
  # nothing downstream can report. See VersionSolver::NonTerminatingWalk
  # for the walks over a lambda-defined graph.
  class NonTerminatingWalk < StandardError; end

  module_function

  # Validate that every dependency name referenced in the graph exists
  # as a key. Raises MissingDepError listing all dangling references.
  def validate_deps(graph)
    missing = []
    graph.each do |pkg, deps|
      deps.each do |d|
        if !graph.key?(d)
          missing << "#{pkg} -> #{d}"
        end
      end
    end
    if !missing.empty?
      raise MissingDepError,
            "Unknown dependencies: #{missing.join(', ')}"
    end
  end

  # Detect cycles using DFS with 3-color marking (white/gray/black).
  # Raises CycleError with the cycle path on first cycle found.
  def validate_no_cycles(graph)
    white = 0; gray = 1; black = 2
    color = {}
    graph.each_key { |k| color[k] = white }
    path = []

    visit = ->(node) {
      color[node] = gray
      path.push(node)

      for dep in graph[node]     # visited only when a key: see the loop below
        if color[dep] == gray
          cycle_start = path.index(dep)
          cycle = path[cycle_start..] + [dep]
          raise CycleError,
                "Dependency cycle: #{cycle.join(' -> ')}"
        end
        # mutation: equivalent -- revisiting black nodes finds the same cycles
        visit.call(dep) if color[dep] == white
      end

      path.pop
      color[node] = black
    }

    graph.each_key { |node| visit.call(node) if color[node] == white }
  end

  # Run both validations: missing deps first, then cycles.
  def validate(graph)
    validate_deps(graph)
    validate_no_cycles(graph)
  end

  # Transitive dependency closure of `name`, nearest first: direct
  # dependencies before their own dependencies, breadth-first.
  #
  # This is deliberately NOT the topological order computed by resolve():
  # install order needs dependencies built first, while a consumer
  # collecting build flags wants its direct dependencies' include paths
  # ahead of the transitive ones. Reversing a topological sort does not
  # give that when the graph branches.
  #
  # `name` itself is not included. Raises MissingDepError if `name` is
  # not in the graph.
  # Every walk below carries the path it came by, so that meeting a
  # node already ON that path is reported as the cycle it is, with
  # the path in the message -- not swallowed by the "seen" set that
  # keeps a diamond from being expanded twice. A cycle here means the
  # startup validation was bypassed or the graph changed under it,
  # and either is worth a name rather than a silent answer.
  #
  # And every walk is bounded, EXACTLY: a node is expanded once, so
  # everything ever queued is a root or the far end of one edge, and
  # a finite graph is dequeued at most once per root plus once per
  # edge. One more than that is a walk that is not going to end, and
  # it stops with NonTerminatingWalk instead of hanging the process.
  # Exact rather than generous so that a walk which uses every edge
  # is the test of the bound itself.
  def walk_limit(graph, roots)
    return graph.values.sum(&:length) + roots
  end

  def check_cycle(node, path)
    return if !path[0...-1].include?(node)
    raise CycleError, "Dependency cycle: #{path.join(' -> ')}"
  end

  def dep_closure(name, graph)

    if !graph.key?(name)
      raise MissingDepError, "Unknown package: #{name}"
    end

    seen = Set.new([name])
    out = []
    queue = graph[name].map { |d| [d, [name, d]] }
    limit = walk_limit(graph, 0)     # the root itself is not dequeued
    steps = 0

    while !queue.empty?
      n, path = queue.shift
      if (steps += 1) > limit
        raise NonTerminatingWalk,
              "INTERNAL ERROR (a bug in the package manager): " \
              "dep_closure(#{name}) took more steps than its graph has edges"
      end
      check_cycle(n, path)
      next if seen.include?(n)
      seen.add(n)
      out << n
      (graph[n] || []).each { |d| queue << [d, path + [d]] }
    end

    return out
  end

  # Every name met from `roots`, each once, the roots among them. The
  # block says of a name whether the walk goes on to its dependencies.
  #
  # Raises MissingDepError for a name that is not in the graph.
  def walk(roots, graph)

    met = Set.new
    queue = roots.map { |r| [r, [r]] }
    limit = walk_limit(graph, roots.length)
    steps = 0

    while !queue.empty?
      name, path = queue.shift
      if (steps += 1) > limit
        raise NonTerminatingWalk,
              "INTERNAL ERROR (a bug in the package manager): " \
              "walk(#{roots.join(', ')}) took more steps than its " \
              "graph has edges"
      end
      check_cycle(name, path)
      next if !met.add?(name)

      if !graph.key?(name)
        raise MissingDepError, "Unknown package: #{name}"
      end

      next if !yield(name)
      graph[name].each { |dep| queue << [dep, path + [dep]] }
    end

    return met
  end

  # Compute the install order for a set of requested packages.
  #
  # 1. What of `requested` is not in `installed`.
  # 2. All that it needs, transitively, installed or not.
  # 3. Topological sort of that (Kahn's algorithm, with alphabetical
  #    tie-breaking for deterministic output), less what is installed.
  #
  # `walked`: installed packages whose dependencies count as requested
  # -- the meta-packages, made of their dependencies (step 1).
  #
  # Returns an Array of package names, dependencies first.
  #
  # Raises MissingDepError if a requested name or any transitive dep
  # is not in the graph.
  def resolve(requested, graph, installed = [], walked = [])

    installed = installed.to_a.to_set
    walked = walked.to_a.to_set

    # --- 1. What is asked for and is not there ---
    #
    # An installed package is not built again, and what it may lack is
    # not looked for: nothing here is about to use it. But a
    # meta-package (a Tilck stack) is made of its dependencies: a member
    # added to it since -- a new default package -- is asked for with it.
    asked = walk(requested, graph) { |n| walked.include?(n) } - installed

    # --- 2. Transitive closure ---
    #
    # Through the installed packages too. A build reads what every
    # package of its closure publishes, so one that is missing behind an
    # installed dependency has to be built, and before the build that
    # reads it. That an installed package has all that it needs was
    # taken for granted here once (APT does): `-s a c -f`, for an a that
    # needs c through b, removed both and then built a first.
    needed = walk(asked.to_a, graph) { true }

    # --- 3. Kahn's toposort on the subgraph ---
    #
    # We want install order: dependencies before dependents. A package
    # is "ready" (in-degree 0) when all its deps have already been
    # placed. When a package is placed, everything that depends on it
    # has its in-degree decremented.
    #
    # in_degree[n] = number of n's deps that are still to be placed.
    # rev[dep]     = list of packages that depend on dep.
    in_degree = {}
    rev = {}
    needed.each { |n| in_degree[n] = graph[n].length; rev[n] = [] }
    needed.each { |n| graph[n].each { |dep| rev[dep] << n } }

    # The ready ones in alphabetical order, for deterministic output. An
    # installed one goes before any other, since it is there: what it
    # held back is ready at once, and the order of the rest is what it
    # would be with no installed package in the graph.
    rank = ->(n) { [installed.include?(n) ? 0 : 1, n] }

    # Seed the queue with zero-in-degree nodes (leaf deps).
    queue = in_degree.select { |_, d| d == 0 }.keys.sort_by(&rank)
    result = []

    while !queue.empty?
      node = queue.shift
      result << node

      rev[node].each do |dependent|
        in_degree[dependent] -= 1
        if in_degree[dependent] == 0
          # Insert in sorted position to maintain the order.
          # mutation: equivalent -- the queue holds no duplicates
          at = queue.index { |x| (rank.(x) <=> rank.(dependent)) > 0 }
          queue.insert(at || queue.length, dependent)
        end
      end
    end

    # Safety check: if result doesn't cover all needed nodes, there's
    # a cycle in the subgraph (shouldn't happen if validate() ran first).
    if result.length != needed.length
      leftover = needed - result.to_set
      raise CycleError,
            "Cycle in subgraph: #{leftover.to_a.join(', ')}"
    end

    return result.reject { |n| installed.include?(n) }
  end
end
