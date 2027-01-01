# SPDX-License-Identifier: BSD-2-Clause
#
# THE MODEL: what the package manager is supposed to do, as a program.
#
# This is the contract, written to be read. It has no I/O, no globals
# of its own, no packages and no package manager: a world is a set of
# installations, a request is a parsed command line, and every
# operation is a function from (registry, world, request, invocation)
# to (exit code, world', output). Small enough to audit in one sitting,
# and wrong in the open rather than wrong in a branch nobody reads.
#
# It exists because the implementation cannot be its own oracle. Every
# logic bug this tree has had was an operation that acted on AN
# installation when it meant a specific one, and each was plausible
# enough that a test asserting "something happened" passed. The
# exhaustive lane (tests/exhaustive/) asks the model and the
# implementation the same question for every small world and every
# command, and any disagreement is a bug in one of them -- and which
# one is a decision made in the open, here.
#
# Where the implementation and this file disagree today, this file is
# the spec: it states what is RIGHT, not what the code does. Three
# such places are marked SPEC below.
#
# What it reuses from the implementation, deliberately: Coords, Ver
# and Scope, which are pure value objects with their own tests, and
# ALL_ARCHS (the harness sets every gcc_ver). Nothing that decides
# anything.
#
# No build fails in an operation: that one does is nothing a command line
# or a world can say. What a run leaves then is what the actions before the
# failed one leave, and it is asked of the tree (tests/test_executor.rb).
# What the one build leaves, however it ends and at whatever instant it is
# killed, is at the end of this file (Place), and is asked of the tree too
# (tests/test_killed_runs.rb).
#
# Validated two ways before it is trusted (tests/test_model.rb): every
# historical bug is a case with the hand-written correct answer, and
# select() is total -- it never names an installation the world does
# not have.
#

require 'set'
require_relative '../../early_logic'
require_relative '../../arch'
require_relative '../../version'
require_relative '../../coords'
require_relative '../../scope'
require_relative '../../request'

module Model

  # --- types --------------------------------------------------------------

  # One installation, entire. `record` is what it was built from (:ok the
  # sources we have, :changed something else -- judge says which, :unknown
  # that nobody here can say), or :broken for one that is not whole;
  # `origin` and `mark` are what
  # .install says: how the version was chosen (:default installed as the
  # default version, :pinned asked for by name), and why it is here
  # (:manual asked for by name, :auto pulled in as a dependency -- what
  # --autoremove may take). And `against` is the version of each package
  # that it was built against, {name => ver}: empty for one from before
  # that was written down.
  #
  # SPEC: an install is whole when all of it is there and nothing can
  # refuse it any more. A run that is killed leaves one that is not: it is
  # there, at its place, with a version and the reasons it is there, and
  # is installed for nothing that asks. No build uses it, `-s` of it
  # builds it, and the check says that it has to be rebuilt. The
  # implementation took any with the expected files in it for whole.
  Key = Data.define(:name, :ver, :coords, :record, :origin, :mark,
                    :against) do
    def initialize(name:, ver:, coords:, record:, origin:, mark:,
                   against: {})
      super
    end

    def to_s
      with = against.map { |n, v| " #{n}:#{v}" }.sort.join
      return "#{name}@#{ver} #{coords} #{record}/#{origin}/#{mark}" \
             "#{" against#{with}" if !with.empty?}"
    end

    def same_install?(o) = name == o.name && ver == o.ver && coords == o.coords
    def whole? = record != :broken
  end

  # A package as the model sees it: no recipe, only what decides
  # placement and resolution.
  #
  #   kind         :target | :noarch | :portable | :distro | :compiler
  #                | :stack | :stack_cc (host_gcc) | :cross_cc (gcc-*-musl)
  #   versions     the choice the package DECLARES (installable_versions):
  #                a request must name one of them, exactly or by a
  #                series that picks one. Empty: any version, as written
  #   deps         [[name, pin_or_nil], ...]
  #   arch_list    target only: arch NAMES it builds for
  #   board_list   target only: board names, nil = any
  #   install_archs  nil, or arch NAMES one install writes (gnuefi)
  #   target_arch  cross_cc only: the arch NAME it targets
  #   host_os, host_arch  where this package may run: lists of names,
  #                       nil = anywhere
  #   world_root   a root of the host world (host_gcc, host_qemu):
  #                everything only the roots need runs where they do
  #   needed       host only: a build of Tilck uses it
  Shape = Data.define(:name, :kind, :versions, :default_ver, :deps,
                      :arch_list, :board_list, :default, :install_archs,
                      :target_arch, :host_os, :host_arch, :world_root,
                      :meta, :needed) do
    def self.make(name, kind, versions: [], default_ver: nil,
                  deps: [], arch_list: nil, board_list: nil,
                  default: false, install_archs: nil, target_arch: nil,
                  host_os: nil, host_arch: nil, world_root: false,
                  meta: false, needed: false)
      vs = versions.map { |v| Ver(v) }
      new(name: name, kind: kind, versions: vs,
          default_ver: Ver(default_ver || versions.first || "1.0.0"),
          deps: deps.map { |d, p| [d, p && Ver(p)] },
          arch_list: arch_list, board_list: board_list, default: default,
          install_archs: install_archs, target_arch: target_arch,
          host_os: host_os, host_arch: host_arch, world_root: world_root,
          meta: meta, needed: needed)
    end

    def target?   = kind == :target
    def noarch?   = kind == :noarch
    def host?     = !target? && !noarch?
    def compiler? = kind == :cross_cc          # what `-u ALL` keeps
    def stack?    = kind == :stack
  end

  class Registry
    def initialize(shapes)
      @by_name = shapes.to_h { |s| [s.name, s] }
    end

    def [](name)  = @by_name[name]
    def names     = @by_name.keys
    def shapes    = @by_name.values
    def key?(n)   = @by_name.key?(n)

    # The cross compiler for an arch, if one is registered: a target
    # package depends on it implicitly.
    def cross_cc_for(arch)
      shapes.find { |s| s.kind == :cross_cc && s.target_arch == arch.name }
    end

    def deps_of(name, scope)
      s = self[name]
      return members_of(scope).map { |n| [n, nil] } if s.meta
      out = s.deps.dup
      if s.target? && (cc = cross_cc_for(scope.arch))
        out << [cc.name, nil] if out.none? { |d, _| d == cc.name }
      end
      return out
    end

    # ...and what a build of it writes down the version of: what its own
    # list names. Which cross compiler built a target package is said by
    # where it is.
    def recorded_deps(name, scope)
      s = self[name]
      return s.meta ? members_of(scope) : s.deps.map(&:first)
    end

    # SPEC: a Tilck stack's members at a scope are what is declared
    # default and supported there, and the cross compilers the arch
    # is built with -- x86 takes both of its own, the UEFI loader
    # being 64-bit whatever the kernel is.
    def members_of(scope)
      named = shapes.select { |m|
        !m.meta && m.default && Model.supported?(m, scope, self)
      }.map(&:name)
      return (named + compilers_for(scope.arch).map(&:name)).uniq
    end

    def compilers_for(arch)
      wanted = arch.family == "generic_x86" ? %w[i386 x86_64] : [arch.name]
      return shapes.select { |s|
        s.kind == :cross_cc && wanted.include?(s.target_arch)
      }
    end

    def roots = shapes.select(&:world_root)

    # The host world: reachable from a root, and from nothing else.
    # Same derivation as PackageManager#host_world_names, over the
    # version-less dependency lists.
    def world_names
      closure = ->(n) {
        seen = []
        queue = self[n].deps.map(&:first)
        while (d = queue.shift)
          next if seen.include?(d) || !key?(d)
          seen << d
          queue.concat(self[d].deps.map(&:first))
        end
        seen
      }
      world = roots.flat_map { |r| closure.call(r.name) + [r.name] }.uniq
      outside = names - world
      reachable = outside.flat_map { |n| closure.call(n) + [n] }.uniq
      return world - reachable
    end
  end

  # The invocation's environment: the shell's ARCH and BOARD, the
  # stack HOST_VER_GCC names, and the host itself (OS and arch names).
  # The flags are in the Request.
  Inv = Data.define(:env_arch, :env_board, :default_stack, :host)

  # What the invocation resolves to: the product's own value
  # (scripts/pkgmgr/scope.rb), reused the way Coords and Ver are. It
  # decides nothing but the board rule, which is stated there.
  Scope = ::Scope

  # A parsed command line: the product's own value (request.rb),
  # reused the way Scope is, so that the planner and this answer the
  # same question. targets: [[name, Ver | :all | nil]]. arch:
  # Architecture | :all | nil. cc: Ver | :all | nil. contrib is
  # main.rb's business and means nothing here.
  Request = ::Request

  Outcome = Data.define(:rc, :world, :out)

  class Conflict < StandardError; end

  NEVER_REMOVE = ["ruby"].freeze

  module_function

  # --- scope ----------------------------------------------------------------

  # `-a` is a SCOPE for the modes that build (-s, the default install,
  # --list-installable): the operation happens for that arch. It is a
  # FILTER for -u, which stays in the shell's scope and narrows what it
  # removes. Same flag, two meanings, and main.rb keeps them apart the
  # same way.
  def scope(inv, req, arch_is_scope:)
    arch = inv.env_arch
    if arch_is_scope && req.arch.is_a?(Architecture)
      arch = req.arch
    end
    board = if arch_is_scope && req.board.is_a?(String)
      req.board
    elsif arch == inv.env_arch && inv.env_board
      inv.env_board
    else
      arch.default_board
    end
    return Scope.new(arch: arch, board: board,
                     stack: req.stack || inv.default_stack,
                     env_arch: inv.env_arch, env_board: inv.env_board,
                     host: inv.host)
  end

  # --- placement ------------------------------------------------------------

  # Where an installation of `shape` at `ver` lives, under `scope`.
  # This is the table in docs/package_manager.md.
  def coords_of(shape, scope, arch: scope.arch, stack: scope.stack)
    case shape.kind
    when :noarch
      Coords.new("noarch", nil, nil)
    when :portable, :cross_cc
      Coords.new(HOST_OS_ARCH, nil, nil)
    when :distro, :stack_cc
      Coords.new(HOST_OS_ARCH, HOST_DISTRO, nil)
    when :compiler
      Coords.new(HOST_OS_ARCH, HOST_DISTRO, HOST_CC)
    when :stack
      Coords.new(HOST_OS_ARCH, nil, Coords.stack_name(stack))
    when :target
      Coords.new("tilck-#{arch.name}", scope.board_of(arch),
                 "gcc-#{arch.gcc_ver}")
    else
      raise "unknown kind #{shape.kind}"
    end
  end

  # Every coordinates one install of `shape` writes: one, or several
  # for a package that builds for more than one arch per call.
  def install_coords(shape, scope)
    return [coords_of(shape, scope)] if shape.install_archs.nil?
    return shape.install_archs.map { |a|
      coords_of(shape, scope, arch: ALL_ARCHS[a])
    }
  end

  # --- support --------------------------------------------------------------

  def arch_supported?(shape, scope)
    return true if !shape.target?
    return shape.arch_list.include?(scope.arch.name)
  end

  # The scope's board, for every kind of package that has an arch: a
  # host tool with a board_list is a tool for building that board,
  # and a noarch package has no board to be bound to.
  def board_supported?(shape, scope)
    return true if shape.board_list.nil? || shape.noarch?
    return shape.board_list.include?(scope.board)
  end


  # Where a shape may run, by its own word...
  def own_host_supported?(shape, scope)
    return false if shape.host_os && !shape.host_os.include?(scope.host.os)
    return false if shape.host_arch &&
                    !shape.host_arch.include?(scope.host.arch.name)
    return true
  end

  # ...and by the world it belongs to: what exists only to serve the
  # roots runs where the roots run.
  def host_supported?(registry, shape, scope)
    return false if !own_host_supported?(shape, scope)
    return true if !registry.world_names.include?(shape.name)
    return registry.roots.all? { |r| own_host_supported?(r, scope) }
  end

  def supported?(shape, scope, registry = nil)
    return false if registry && !host_supported?(registry, shape, scope)
    return arch_supported?(shape, scope) && board_supported?(shape, scope)
  end

  # --- what is installed ----------------------------------------------------

  def keys_of(world, name) = world.select { |k| k.name == name }

  def installed?(world, shape, ver, scope)
    return install_coords(shape, scope).all? { |c|
      world.any? { |k|
        k.name == shape.name && k.ver == ver && k.coords == c && k.whole?
      }
    }
  end

  # --- version binding ------------------------------------------------------

  # A root asked for by version is a pin. A pin anywhere in the closure
  # beats a default; two pins that disagree are an error, and nothing
  # is installed.
  # The stack compiler's default version is the stack in effect --
  # `-H 8.8.8 -s host_x` builds host_x into 8.8.8 because host_x
  # depends on host_gcc and host_gcc resolves to 8.8.8 -- which is
  # how the real HostGccPackage#default_ver reads too.
  def default_of(registry, name, scope)
    s = registry[name]
    return scope.stack if s.kind == :stack_cc
    return s.default_ver
  end

  def bind_versions(registry, roots, scope)

    bound = {}
    pinned = {}
    queue = []

    for name, ver in roots do
      raise Conflict, "#{name}: unknown" if !registry.key?(name)
      if ver
        raise Conflict, name if pinned[name] && bound[name] != ver
        bound[name] = ver
        pinned[name] = true
      else
        bound[name] ||= default_of(registry, name, scope)
      end
      queue << name
    end

    seen = Set.new

    while !queue.empty?
      name = queue.shift
      next if seen.include?(name)
      seen << name

      for dep, pin in registry.deps_of(name, scope) do
        raise Conflict, "#{dep}: unknown" if !registry.key?(dep)

        if pin
          raise Conflict, dep if pinned[dep] && bound[dep] != pin
          bound[dep] = pin
          pinned[dep] = true
        else
          bound[dep] ||= default_of(registry, dep, scope)
        end

        queue << dep
      end
    end

    return [bound, pinned]
  end

  # --- the record -----------------------------------------------------------

  # What a build reads: the steps it runs, the files of the repository
  # it takes in, and the command that $HOST_CC stands for while it
  # runs. As the record of an install says it was, and as it is now
  # for whoever asks.
  #
  #   steps  the build steps, all that run, whatever belongs to the
  #          machine a token in them
  #   files  {file of the repository => its content}: the patches
  #          applied to it, and each file a step reads -- a step has its
  #          name alone -- but one whose content the package says is of
  #          no consequence
  #   cc     the host's compiler: what $CC names, or gcc
  Inputs = Data.define(:steps, :files, :cc)

  # SPEC: of all the patches a version has, {path under its directory
  # => content}, the ones a build for `arch` applies: "a.diff", which is
  # for every architecture, and its own, "riscv64/b.diff" for riscv64.
  # The others are nothing to an install of another architecture,
  # whatever becomes of them. The implementation applied these and
  # recorded them all, so a patch for riscv64 made the tcc of i386
  # stale.
  def applied(patches, arch)
    return patches.select { |path, _|
      [".", arch.name].include?(File.dirname(path))
    }
  end

  # SPEC: an install is current when it was built by the steps there
  # are now, from the files as they are now. The host's compiler is no
  # part of that: neither the one that built it nor the one in $CC of
  # the shell that asks. Where it does matter, it is a coordinate, and
  # an install made with another one is another install. The
  # implementation had the command in the steps, and read six GCCs
  # as current with gcc in $CC and stale with clang in it; it knew
  # no file but the patches, and read busybox as current whatever its
  # config; and freedoom ran its steps outside its recipe, and would
  # have read as current whatever they became.
  #
  # In what terms the record says it -- which format wrote it -- is
  # the implementation's business: the verdict is the same.
  def judge(built, now)
    same = built.steps == now.steps && built.files == now.files
    return same ? :ok : :changed
  end

  # --- the plan -------------------------------------------------------------

  # All that a package needs, however far, each after what it needs itself.
  def closure_of(registry, name, scope)
    out = []
    visit = ->(n) {
      for d, _ in registry.deps_of(n, scope) do
        next if out.include?(d)
        visit.call(d)
        out << d
      end
    }
    visit.call(name)
    return out
  end

  # What `-s roots` builds, in dependency order: the roots that are not
  # installed at their bound version, and what they need that is not.
  # A root that is installed is not built, and nothing is for it.
  #
  # SPEC: except a meta-package's. A Tilck stack is made of its members:
  # installed, it builds nothing, but a member added to it since -- a
  # new default package -- is still planned, by the plain run as by
  # `-s` of the stack.
  #
  # SPEC: a package is built only when all that it needs is there, however
  # far: a build reads what each package of its closure publishes, and not
  # only its direct dependencies'. So what is missing behind an installed
  # package is planned too, and before the build that needs it. The
  # implementation stopped at anything installed: with b installed and c
  # not, or both a and c forced, it built a, which needs b, which needs c,
  # first of all and with no c.
  #
  # `asked`: the versions in the roots are the user's words.
  def plan(registry, world, roots, scope, asked: true)

    bound, pinned = bind_versions(registry, roots, scope)

    stack = bound["host_gcc"] || scope.stack
    scope = scope.with(stack: stack)

    installed = registry.names.select { |n|
      installed?(world, registry[n], bound[n], scope)
    }.to_set

    names = roots.map(&:first)
    names += names.select { |n| registry[n].meta }
                  .flat_map { |n| registry.deps_of(n, scope).map(&:first) }

    order = names.reject { |n| installed.include?(n) }
                 .flat_map { |n| closure_of(registry, n, scope) + [n] }
                 .uniq
                 .reject { |n| installed.include?(n) }

    # What .install_origin records. A version the user asked for by
    # name is pinned even when it equals the default; a dependency's
    # pin is pinned only when it moved the version OFF the default --
    # a pin equal to the default is still a default install, so that
    # a later bump of the default still upgrades it.
    named = roots.select { |_, v| v && asked }.map(&:first).to_set

    entries = order.map { |n|
      moved = bound[n] != default_of(registry, n, scope)
      origin = named.include?(n) || moved ? :pinned : :default
      [n, bound[n], origin]
    }

    return [entries, scope, bound]
  end

  # --- transitions ----------------------------------------------------------

  # `-s ALL`: every package that can be installed HERE, less the cross
  # compilers and less the host world (Registry#world_names). Per
  # scope, since what is installable depends on the arch and board.
  # With --with-host-packages, the world's ROOTS come too, at their
  # default version -- no version of ALL for them -- and bring what
  # they need. `-s X:ALL`: every version X declares, or its default
  # when it declares none.
  def expand_all(registry, targets, scope, host_packages: false)
    world = registry.world_names
    return targets.flat_map { |name, ver|
      names = if name != :all then [[name, ver]]
              else
                own = registry.shapes.reject(&:compiler?)
                              .reject { |s| world.include?(s.name) }
                              .select { |s| supported?(s, scope, registry) }
                              .map { |s| [s.name, ver] }
                roots = host_packages ? registry.roots : []
                roots = roots.select { |s| supported?(s, scope, registry) }
                own + roots.map { |s| [s.name, nil] }
              end
      names.flat_map { |n, v|
        next [[n, v]] if v != :all
        s = registry[n]
        (s.nil? || s.versions.empty? ? [nil] : s.versions).map { |x| [n, x] }
      }
    }
  end

  # SPEC: a package named more than once -- twice by version, or by
  # X:ALL -- is installed once per version, in rounds: the first
  # round takes every package's first version, the next the second
  # versions, and so on, each planned from the world the one before
  # it leaves. One plan cannot hold two versions of a package: each
  # pins its own dependencies (a QEMU its compiler), and two pins of
  # one dependency are a conflict. The implementation once planned
  # `-s host_qemu:6.2.0 host_qemu:7.2.0` as one plan, in one stack.
  def rounds_of(targets)
    rounds = []
    for t in targets do
      r = rounds.find { |x| x.none? { |n, _| n == t.first } }
      r ? r << t : rounds << [t]
    end
    return rounds
  end

  def install_rounds(registry, world, req, scope)
    rounds = rounds_of(expand_all(registry, req.targets, scope,
                                  host_packages: req.host_packages))
    last = nil
    for r in rounds do
      last = install(registry, world, req.with(targets: r), scope)
      return last if last.rc != 0
      world = last.world
    end
    return rounds.length == 1 ? last : Outcome.new(0, world, "installed")
  end

  # SPEC: a version names one the package declares -- exactly, or by
  # a series that picks exactly one -- or the request is refused at
  # the door. A package declaring nothing takes the version as
  # written. `host_qemu:6` is 6.2.0; `host_qemu:9.9.9` is refused
  # before a compiler is built for it.
  #
  # SPEC: -u and the marks are about what is installed (`world`), so for them
  # a version that is installed is one too, whether the package still offers
  # it or not. The implementation refused -u of a compiler that it had moved
  # on from, and only ALL reached it, together with those of today.
  def resolve_versions(registry, targets, world: [])
    out = targets.map { |n, v|
      s = registry[n]
      next [n, v] if v.nil? || v == :all || s.nil? || s.versions.empty?
      valid = s.versions | keys_of(world, n).map(&:ver)
      next [n, v] if valid.include?(v)
      hits = valid.select { |x| x.to_s.start_with?("#{v}.") }
      return [nil, "#{n}:#{v} is not a version #{n} can install"] \
        if hits.length != 1
      [n, hits.first]
    }
    return [out, nil]
  end

  # `claimed` names the roots the request speaks for: what -s was
  # given, or the default set. Those are the user's -- :manual when
  # installed, and re-marked :manual when already here as somebody's
  # dependency. A root that is not claimed is an upgrade, and inherits
  # the mark of the default install it replaces. Everything the plan
  # brings in besides is :auto.
  def install(registry, world, req, scope, claimed: nil)

    roots, refused = resolve_versions(registry,
                                      expand_all(registry, req.targets,
                                                 scope, host_packages:
                                                        req.host_packages))
    return Outcome.new(1, world, refused) if refused
    names = roots.map(&:first)
    claimed ||= names                  # ALL expanded: every one of them

    if (bad = names.find { |n| !registry.key?(n) })
      return Outcome.new(1, world, "Package not found: #{bad}")
    end

    # SPEC: support is checked before anything is touched, for the
    # arch AND the board -- of every package, a host tool for one
    # board included. The implementation checked the board inside the
    # install, after -f had already removed the old tree.
    for n in names do
      s = registry[n]
      if !supported?(s, scope, registry)
        return Outcome.new(1, world, "#{n} is not supported here")
      end
    end

    # SPEC: a version conflict is found before anything is touched.
    begin
      bound, = bind_versions(registry, roots, scope)
      scope = scope.with(stack: bound["host_gcc"] || scope.stack)
      if req.force
        rest = but_the_forced(registry, world, names, bound, scope)
      end
      entries, scope, bound = plan(registry, rest || world, roots, scope)
    rescue Conflict => e
      return Outcome.new(1, world, "Version conflict: #{e.message}")
    end

    # Nothing in the plan may be a package this host cannot build:
    # the implementation refuses the first such entry at the door, and
    # a plan that would stop halfway is refused whole here.
    if (off = entries.find { |n, _, _| !host_supported?(registry,
                                                          registry[n], scope) })
      return Outcome.new(1, world, "#{off.first} requires another host")
    end

    return Outcome.new(0, world, "dry run") if req.dry

    # SPEC: a package asked for by name is the user's from now on, even
    # when it was already here as somebody's dependency -- at the
    # version the request means, which a pin beside it may have moved.
    for name, _ in roots do
      next if !claimed.include?(name)
      v = bound[name]
      here = keys_of(world, name).select { |k|
        k.ver == v && k.mark == :auto &&
          install_coords(registry[name], scope).include?(k.coords)
      }
      world = remarked(world, here, :manual) if !here.empty?
    end

    if req.force
      world = but_the_forced(registry, world, names, bound, scope)
    end

    if entries.empty?
      return Outcome.new(0, world, "already installed")
    end

    asked = roots.map(&:first).to_set
    for name, ver, origin in entries do
      mark = if claimed.include?(name) then :manual
             elsif asked.include?(name) then inherited_mark(world, name)
             else :auto
             end
      world = with_built(registry, world, name, ver, origin, scope, mark,
                         bound)
    end

    return Outcome.new(0, world, "installed")
  end

  # SPEC: an install that is built because the one at its place is not
  # whole is that one again, there for the same reasons: a version that
  # was pinned stays so, and one that the user had asked for is not made
  # somebody's dependency because it is built for one. A build that was
  # killed must not be how --autoremove comes to take a package.
  def with_built(registry, world, name, ver, origin, scope, mark, bound)
    at = install_coords(registry[name], scope)
    here = keys_of(world, name).select { |k|
      k.ver == ver && at.include?(k.coords)
    }
    if !here.empty?
      origin = here.any? { |k| k.origin == :pinned } ? :pinned : :default
      mark = :manual if here.any? { |k| k.mark == :manual }
    end
    return with_installed(registry, world, name, ver, origin, scope,
                          mark: mark,
                          against: recorded(registry, name, scope, bound))
  end

  # -f: the world but for the exact installations that the requested roots
  # are built in the place of. Nothing else -- not the other versions, not
  # the other boards, not the other stacks. The version is the one that the
  # request means, which a pin beside it may have moved. The implementation
  # took the default one all the same: -s host_a host_x -f, where host_a
  # pins host_x to 2.0.0, removed the 1.0.0, and built none.
  #
  # SPEC: that is the world in which it is decided what is built, and as
  # what: each of them, whole or not, as one that is asked for now. On disk
  # none of them is removed first. Each is there, or can be, until the new
  # one is accepted (ends), as one that --rebuild builds again: the two
  # differ in what they build, and in nothing else. The implementation
  # removed them all, and then built: when a build failed there was none.
  def but_the_forced(registry, world, names, bound, scope)
    return world.reject { |k|
      names.include?(k.name) && k.ver == bound[k.name] &&
        install_coords(registry[k.name], scope).include?(k.coords)
    }.to_set
  end

  def with_installed(registry, world, name, ver, origin, scope,
                     mark: :manual, against: {})
    s = registry[name]
    out = world.dup
    for c in install_coords(s, scope) do
      out = out.reject { |k| k.name == name && k.ver == ver && k.coords == c }
      out << Key.new(name: name, ver: ver, coords: c, record: :ok,
                     origin: origin, mark: mark, against: against)
    end
    return out.to_set
  end

  # What a build of `name` writes down of the versions `bound` for it.
  def recorded(registry, name, scope, bound)
    return registry.recorded_deps(name, scope).to_h { |d| [d, bound[d]] }
  end

  # The same key, marked. Every install of the name at the version and
  # coordinates, since a key stands for one of them.
  def remarked(world, keys, mark)
    fresh = keys.map { |k|
      k.with(mark: mark)
    }
    return (world - keys + fresh).to_set
  end

  # What one target of `-u` names. Total: a subset of the world, always.
  def select(registry, world, req, scope)

    name, ver = req.targets.first
    return select_all(registry, world, req, scope) if name == :all
    return Set.new if NEVER_REMOVE.include?(name)   # by name, as for ALL

    shape = registry[name]

    # An orphan -- on disk, no package -- has nothing to say where it
    # lives, so -a, -b and -c are read directly as coordinates: an
    # arch's machine, a board's env, a stack. With none, every copy of
    # it goes.
    if shape.nil?
      cc = req.cc == :all ? nil : req.cc
      return keys_of(world, name).select { |k|
        (cc.nil? || k.coords.stack == "gcc-#{cc}") &&
        (req.arch.nil? || req.arch == :all ||
         k.coords.machine == "tilck-#{req.arch.name}") &&
        (req.board.nil? || req.board == :all || k.coords.env == req.board)
      }.to_set
    end

    at = keys_of(world, name).select { |k|
      uninstall_coords?(shape, k.coords, req, scope)
    }

    picked = if ver == :all
      at
    elsif ver
      at.select { |k| k.ver == ver }
    else
      # SPEC: the fallback -- no version named, default not here --
      # removes what is at THESE coordinates, decided by these
      # coordinates. The implementation decides it by whether the
      # default is installed anywhere.
      d = shape.default_ver
      at.any? { |k| k.ver == d } ? at.select { |k| k.ver == d } : at
    end

    return picked.to_set
  end

  # Is an installation at `c` one this request is about?
  def uninstall_coords?(shape, c, req, scope)

    cc = req.cc == :all ? nil : req.cc     # -c ALL: no constraint

    if shape.noarch?
      return req.arch.nil? && req.board.nil? && cc.nil?
    end

    if shape.host?
      return false if !req.arch.nil?        # an arch means nothing here
      return false if !req.board.nil?       # nor a board
      return c == coords_of(shape, scope) if cc.nil?
      return false if !shape.stack?         # nor a compiler, unless :stack
      return c == coords_of(shape, scope, stack: cc)
    end

    # target
    archs = case req.arch
      when :all then ALL_ARCHS.values
      when nil  then [scope.arch]
      else [req.arch]
    end

    return archs.any? { |a|
      want = coords_of(shape, scope, arch: a)
      if req.arch == :all
        # every board of every arch, and every compiler
        c.machine == want.machine && (cc.nil? || c.stack == "gcc-#{cc}")
      else
        # the arch's board, the one -b names, or every one for -b ALL;
        # the compiler -c names, else the coordinates' own
        env_ok = req.board == :all || c.env == (req.board || want.env)
        stack_ok = cc ? c.stack == "gcc-#{cc}" : c.stack == want.stack
        c.machine == want.machine && env_ok && stack_ok
      end
    }
  end

  # `-u ALL`: SPEC. Everything installed for this scope -- the target
  # arch's packages at its current coordinates, and every host and
  # noarch package -- less the cross compilers unless -f, and less
  # what a clean must never take. -a ALL widens to every arch and
  # board; -c narrows to what one compiler built.
  # SPEC: -u ALL spares the cross compilers unless -f, and the host
  # world unless --with-host-packages; --clean spares neither.
  def select_all(registry, world, req, scope)
    world_names = registry.world_names
    return world.select { |k|
      s = registry[k.name]
      next false if NEVER_REMOVE.include?(k.name)
      next false if s&.compiler? && !req.force
      next false if !req.host_packages && world_names.include?(k.name)
      if req.cc && req.cc != :all
        next false if k.coords.stack != "gcc-#{req.cc}"
      end

      if s.nil? || !s.target?
        true
      elsif req.arch == :all
        true
      else
        a = req.arch || scope.arch
        k.coords.machine == "tilck-#{a.name}" &&
          (req.board == :all ||
           k.coords.env == (req.board || scope.board_of(a)))
      end
    }.to_set
  end

  # The targets of -u or of a mark, or why there are none: every name is
  # looked at before anything is done about the first.
  def named(registry, world, targets)
    for name, _ in targets do
      next if name == :all || registry.key?(name)
      return [nil, "Package not found: #{name}"] \
        if keys_of(world, name).empty?
    end
    return resolve_versions(registry, targets, world: world)
  end

  # SPEC: the targets of a line one after the other, each in the world that
  # the one before leaves.
  def uninstall(registry, world, req, scope)
    targets, refused = named(registry, world, req.targets)
    return Outcome.new(1, world, refused) if refused
    gone = targets.reduce(Set.new) { |out, t|
      out | select(registry, world - out, req.with(targets: [t]), scope)
    }

    hit = broken_by(registry, world, gone, scope)
    all = hit
    until (more = broken_by(registry, world, gone | all, scope)).empty? do
      all |= more
    end
    again = built_without(registry, world, gone, hit, scope) \
      if !hit.empty? && !req.force
    said = breaks(hit, all - hit, !again.nil?)

    return Outcome.new(0, world, said) if req.dry
    return Outcome.new(0, (world - gone).to_set, said) \
      if hit.empty? || req.force
    return Outcome.new(0, (world - gone - all).to_set, said) \
      if req.answer == :remove
    return Outcome.new(0, again, said) if req.answer == :rebuild && again
    return Outcome.new(1, world, said)
  end

  # What the answer of -u says of the installs that stay, as one text: which
  # are built against something that goes, which against those, and whether
  # they can be built again. Empty if there are none.
  def breaks(hit, through, again)
    return "" if hit.empty?
    says = ->(keys) {
      keys.map { |k| "#{k.name}:#{k.ver} at #{k.coords}" }.sort.join(", ")
    }
    return "breaks #{says.(hit)}; through them #{says.(through)}; " \
           "#{again ? "can" : "cannot"} be built again"
  end

  # SPEC: THE QUESTION OF -u. An install that stays, and that was built
  # against something that goes, does not work after it. So -u does not take
  # that away by itself: it says which they are, and asks. What it is about
  # is all that the command line selects, by all its targets together: what
  # goes itself is not broken by it. The answers (Request#answer):
  #
  #   :rebuild  those are built again first, without what goes
  #             (built_without). Where that cannot be done it is no answer.
  #   :remove   they go too, and all that was built against them in turn.
  #   :nothing  nothing is done; and so it is with nil, with nobody to ask.
  #             The exit code says that what was asked for was not done.
  #
  # -f is for those who know: it goes, and what is broken is told. What the
  # check and --rebuild say after that is read from the tree (lost). -d
  # tells the same, and does nothing.
  #
  # Broken is one that says itself that it was built against it, and that
  # finds no other install of it that would do. Of one that does not say,
  # nothing is guessed. One that is not whole is built again in any case. And
  # a Tilck stack was not built against anything: a package that goes from
  # its list is installed again by the next run without a mode, which is
  # what the check says, and there is nothing to rebuild.
  #
  # One at a version that the tree does not know is broken as any other: it
  # is not judged, but it works, and it can be used.
  def broken_by(registry, world, gone, scope)
    return (world - gone).select { |k|
      k.whole? && !takes(registry, world, gone, k, scope).empty?
    }.to_set
  end

  # The names of what one install loses to that.
  def takes(registry, world, gone, key, scope)
    return [] if registry[key.name]&.meta
    return needs(registry, world, key, scope).select { |d, _, there|
      key.against.key?(d) && !there.empty? && (there.to_set - gone).empty?
    }.map(&:first)
  end

  # The world in which the direct ones are built again and all that was
  # selected is gone, or nil.
  #
  # SPEC: they are built as --rebuild would build them if what goes was
  # gone and nobody could put it back: against the version that a new
  # install would get, which is installed first where it is not there. It is
  # no answer if that needs something that goes: a version that their recipe
  # pins, today's default itself, or the compiler of the host stack that
  # they are in. Nor if one of them is of a version that
  # the tree does not know, or not for this host, arch or board, or if it
  # is not knowable what it was built against. All of them, or none.
  def built_without(registry, world, gone, hit, scope)
    ok = hit.all? { |k|
      known?(registry, k, scope) &&
        supported?(registry[k.name], scope_at(registry, k, scope), registry)
    }
    return nil if !ok
    rest = (world - gone).to_set
    found = hit.map { |k|
      [k, scope_at(registry, k, scope),
       built_against(registry, rest, k, scope_to_guess(registry, k, scope),
                     without: takes(registry, world, gone, k, scope))]
    }
    return nil if found.any? { |_, _, deps| deps.nil? }
    after = built_again(registry, rest, dependencies_first(registry, found))
    place = ->(k) { [k.name, k.ver, k.coords] }
    return nil if after.map(&place).intersect?(gone.map(&place))
    return after
  rescue Conflict
    return nil
  end

  # SPEC: --mark-manual / --mark-auto mark exactly what -u would remove
  # -- the same selection, the same modifiers -- and -d marks nothing.
  def mark(registry, world, req, scope, mark)
    targets, refused = named(registry, world, req.targets)
    return Outcome.new(1, world, refused) if refused
    picked = targets.map { |t|
      select(registry, world, req.with(targets: [t]), scope)
    }.reduce(:|)
    return Outcome.new(0, world, "dry run") if req.dry
    return Outcome.new(0, remarked(world, picked, mark), "marked")
  end

  # The version of one dependency that an install was built against, as a
  # list of those that it can have been: the one that it says; else the
  # pin, the one version present, or the default. Every version present
  # when there are two, since the one meant is not knowable.
  #
  # SPEC: a Tilck stack was not built, and against nothing: it is a list of
  # packages. It needs each of today's members, at whichever version is
  # there, and what its record says of the day on which it was installed is
  # not a need. By the record, an upgrade of busybox and the removal of the
  # old one left every stack without its busybox, with the new one there.
  def versions_meant(registry, world, key, dep, pin, scope)
    said = registry[key.name].meta ? pin : key.against[dep] || pin
    return [said] if said
    present = keys_of(world, dep).map(&:ver).uniq
    return present if present.length > 1
    return [present.first || default_of(registry, dep, scope)]
  end

  # What one install needs, as [name, versions that will do, the installs
  # of them that are there]: each dependency at the version it was built
  # against, at the coordinates it is found at from the install's own
  # context. deps_of includes the cross compiler a target is built by.
  #
  # SPEC: what the install says that it was built against is needed too
  # where today's recipe has no use for it any more: this one was built
  # with it. (Of a name that is no package now nobody can say anything.)
  def needs(registry, world, key, scope)
    return [] if registry[key.name].nil?
    sc = scope_at(registry, key, scope)
    deps = registry.deps_of(key.name, sc)
    if !registry[key.name].meta
      deps += (key.against.keys - deps.map(&:first)).map { |d| [d, nil] }
    end
    return deps.reject { |d, _| registry[d].nil? }.map { |d, pin|
      vers = versions_meant(registry, world, key, d, pin, sc)
      at = install_coords(registry[d], sc)
      [d, vers, world.select { |x| x.name == d && vers.include?(x.ver) &&
                                   at.include?(x.coords) }]
    }
  end

  def needed_by(registry, world, key, scope)
    return needs(registry, world, key, scope).flat_map(&:last)
  end

  # SPEC: --autoremove removes every :auto install that nothing kept
  # needs, kept being the :manual installs and, transitively, what they
  # need. -d removes nothing.
  def autoremove(registry, world, req, scope)
    kept = world.select { |k| k.mark == :manual }.to_set
    queue = kept.to_a
    while (k = queue.shift)
      for d in needed_by(registry, world, k, scope) do
        queue << d if kept.add?(d)
      end
    end
    gone = world.reject { |k| kept.include?(k) }
    return Outcome.new(0, world, "nothing to remove") if gone.empty?
    return Outcome.new(0, world, "dry run") if req.dry
    return Outcome.new(0, (world - gone).to_set, "removed #{gone.size}")
  end

  # --clean keeps the cross compilers whatever -f says -- `-u ALL -f
  # -a ALL -c ALL` is the line that takes them -- and the bootstrap
  # Ruby, which NEVER_REMOVE keeps from everything.
  def clean(registry, world, req, scope)
    all = Request.make(:uninstall, targets: [[:all, :all]],
                      force: false, dry: req.dry, arch: :all, board: nil,
                      cc: nil, stack: nil, contrib: false,
                      host_packages: true)
    return uninstall(registry, world, all, scope)
  end

  # An install that is BEHIND: made as the default version of its package,
  # which is another one now. A pinned one is where somebody wants it,
  # however old. A stack compiler never is: every install of it is the
  # stack that it names, and a bumped HOST_VER_GCC is a new stack, not an
  # old one moving. A cross compiler is not at a version that it still
  # offers: its default is the invocation's GCC_TC_VER, and every offered
  # version is in use at once.
  def behind?(registry, key)
    s = registry[key.name]
    return false if key.origin != :default || s.kind == :stack_cc
    return key.ver != s.default_ver if s.kind != :cross_cc
    return !s.versions.empty? && !s.versions.include?(key.ver)
  end

  # SPEC: an upgrade is needed by a PACKAGE, at the coordinates its default
  # would take: one of its installs there is behind, and the default version
  # is not there. Once it is, whole, and whoever asked for it, nothing is
  # needed any more. The one that is behind stays, as usable as it was, for
  # as long as nobody removes it. The implementation asked for an upgrade as
  # long as it was there, and had nothing to do when it got one.
  #
  # One that is not whole is not installed: neither is it behind, nor is it
  # the default version being there.
  def upgradable(registry, world, scope)
    return registry.shapes.select { |s|
      next false if !supported?(s, scope, registry)
      c = coords_of(s, scope)
      here = world.select { |k|
        k.name == s.name && k.coords == c && k.whole?
      }
      here.none? { |k| k.ver == default_of(registry, s.name, scope) } &&
        here.any? { |k| behind?(registry, k) }
    }.map(&:name)
  end

  # SPEC: --upgrade does it for each target the request is about, one
  # after the other.
  def upgrade(registry, world, req, targets)
    for t in targets do
      roots = upgradable(registry, world, t)
                .select { |n| asked_about?(registry, n, req) }
                .map { |n| [n, nil] }
      next if roots.empty?
      plain = Request.make(:install, targets: roots, force: false,
                          dry: req.dry, arch: nil, board: nil, cc: nil,
                          stack: nil, contrib: false, host_packages: false)
      # An upgrade claims nothing: the new version is the user's exactly
      # as much as the old was.
      o = install(registry, world, plain, t, claimed: [])
      return o if o.rc != 0
      world = o.world
    end
    return Outcome.new(0, world, "upgraded")
  end

  # The mark an upgrade inherits: :manual if any default install of
  # the name is the user's, since that is what the new version
  # replaces.
  def inherited_mark(world, name)
    manual = keys_of(world, name).any? { |k|
      k.origin == :default && k.mark == :manual
    }
    return manual ? :manual : :auto
  end

  # SPEC: what --check-for-updates, --rebuild and --upgrade are about is
  # one target, the arch and board of the invocation, with -a and -b in
  # place of the shell's; every board of the arch with -b ALL; and with
  # -a ALL every arch at every board. The implementation took -a and -b
  # and ignored them.
  def targets(inv, req)
    here = scope(inv, req, arch_is_scope: true)
    at_every_board = ->(a) {
      (a.boards || [nil]).map { |b| here.with(arch: a, board: b) }
    }
    return ALL_ARCHS.values.flat_map(&at_every_board) if req.arch == :all
    return at_every_board.(here.arch) if req.board == :all
    return [here]
  end

  # SPEC: ...and the installs they look at are the target's: of the
  # packages that build for it, the host's and the source-only ones
  # wherever they are, and of the target packages those that an install
  # made now for this target would write. The implementation looked at
  # all the installs of such packages, so i386 stopped for a busybox of
  # riscv64; and an install of another cross compiler's was taken away
  # by --rebuild, which built it where the one of this compiler was.
  def of_target?(registry, key, scope)
    s = registry[key.name]
    return false if s.nil? || !supported?(s, scope, registry)
    return !s.target? || install_coords(s, scope).include?(key.coords)
  end

  # SPEC: with -H, of the installs that are part of a host stack they look
  # at those of that stack alone: what was built in it, and the compiler
  # that defines it. What is in no stack is looked at as without -H, and
  # so is all of it when no stack is named. --upgrade is about one stack
  # in any case, the one in effect. The implementation took -H and ignored
  # it, and built what was stale in the other stacks too.
  def of_stack?(registry, key, stack)
    return true if stack.nil?
    case registry[key.name].kind
    when :stack    then key.coords.stack_ver == stack
    when :stack_cc then key.ver == stack
    else true
    end
  end

  # SPEC: with --needed-by-tilck they are about what a build of Tilck uses:
  # all that is not the host's, and of the host's packages those that say so.
  # What would be said of the others is left out, and so is what would be done
  # about them; nothing else changes. It is how CMake asks. The implementation
  # had one question for CMake and for a person who looks at the whole
  # toolchain, and so a stale GCC that is there to build a QEMU, and that no
  # build of Tilck uses, stopped every one of them.
  def asked_about?(registry, name, req)
    return !req.needed || !registry[name].host? || registry[name].needed
  end

  # SPEC: THE VERSIONS THAT A TREE KNOWS, of one package: its default, the
  # ones that it offers, and the ones at which another package pins it. For
  # those the repository has the recipe, the patches and the pins, and for
  # no other. It keeps nothing of a version that it has moved on from, nor
  # can it have anything of one that is still to come: an older checkout
  # finds those in the same toolchain.
  def known_versions(registry, name, scope)
    pinned = registry.shapes.flat_map { |s| registry.deps_of(s.name, scope) }
                     .filter_map { |d, pin| pin if d == name }
    return [default_of(registry, name, scope)] + registry[name].versions +
           pinned
  end

  # SPEC: whether an install wants a rebuild, or something that it was built
  # against, is asked of the versions that the tree knows, each by itself.
  # Today's recipe says nothing about an install of another one, and could
  # not build it again if it did: such an install is not judged, whole or
  # not. It stays what it is, and can be used, until somebody removes it.
  #
  # SPEC: an install in a host stack is also a part of that stack, and that is
  # made by one version of the compiler. If the tree does not know that one
  # it cannot build into the stack, so nothing in it is judged, whatever its
  # own version. For a target package that is so already: an install of
  # another cross compiler's is not the target's (of_target?). The
  # implementation asked for a rebuild of all that was in a stack that
  # nobody could build any more, each time that a recipe changed.
  def known?(registry, key, scope)
    return false if !known_versions(registry, key.name, scope)
                       .include?(key.ver)
    return true if !registry[key.name].stack?
    cc = registry.shapes.find { |s| s.kind == :stack_cc }
    return true if cc.nil?
    return known_versions(registry, cc.name, scope)
             .include?(key.coords.stack_ver)
  end

  # What an install was built against and that is gone, at a version that
  # the tree does not know: nobody can put it back.
  #
  # SPEC: which of the two remedies is right follows from that. A version
  # that the tree knows can be installed again, and nothing that was built
  # against it has to be built again: NEEDS_INSTALL (missing_dependencies).
  # For one that it does not know what was built against it is built again,
  # against the version that its recipe asks for now: NEEDS_REBUILD. It is
  # read from the tree, so it is the same after -u -f, after a removal that
  # was killed, and after somebody deleted a directory. And it is of the
  # installs whose own record names what is gone. What was built against
  # those is not stale: they are there, and stay at their version.
  #
  # The implementation said NEEDS_INSTALL in both cases. In the second, -s
  # answered that the package is installed, and --rebuild wanted the old
  # version back.
  def lost(registry, world, key, scope)
    return needs(registry, world, key, scope).select { |d, vers, there|
      there.empty? && (vers & known_versions(registry, d, scope)).empty?
    }.map(&:first)
  end

  # Those that are not whole, those that were built from something else,
  # and those that have lost something that nobody can put back.
  def stale(registry, world, scope, stack)
    return world.select { |k|
      of_target?(registry, k, scope) && of_stack?(registry, k, stack) &&
        known?(registry, k, scope) &&
        (!k.whole? || k.record != :ok ||
         !lost(registry, world, k, scope).empty?)
    }
  end

  # The scope an install's own coordinates describe: its arch and its
  # board for a target install, its stack for one that is in a host stack,
  # the invocation's otherwise.
  def scope_at(registry, key, scope)
    # The stack compiler's install belongs to the stack it defines:
    # what it needs is looked for there, not in the stack in effect.
    return scope.with(stack: key.ver) if registry[key.name]&.kind == :stack_cc
    return scope.with(stack: key.coords.stack_ver) \
      if registry[key.name]&.stack?
    m = key.coords.machine
    return scope if !m.start_with?("tilck-")
    a = ALL_ARCHS[m.delete_prefix("tilck-")]
    return Scope.new(**scope.to_h.merge(arch: a, board: key.coords.env))
  end

  # ...and the one that says a version for it, where its record does not.
  #
  # SPEC: which compiler made an install of a host stack is what its record
  # says. A whole one that does not say it, from before it was written
  # down, is built by the one in effect if its own is gone: to rebuild
  # something is no reason to put a compiler back that nobody asked for.
  def scope_to_guess(registry, key, scope)
    return scope if key.whole? && registry[key.name].stack?
    return scope_at(registry, key, scope)
  end

  # What a stale install was built against, as [name, ver] pairs. Where
  # it does not say so, and two versions of a dependency are there that
  # nothing pins, that is unknowable, and nil says so.
  #
  # SPEC: of one that is not whole nothing is guessed that it does not say,
  # and nothing of it refuses a run: it is not there to be used as it was,
  # and is built as a new one would be in its place.
  #
  # SPEC: what is lost is not asked for again: the version is the one that
  # a new install would be built against. So it is with what is about to go
  # (`without`), whether the tree knows its version or not.
  def built_against(registry, world, key, scope, without: [])
    gone = lost(registry, world, key, scope) | without
    deps = registry.deps_of(key.name, scope)
                   .reject { |d, _| gone.include?(d) }
    deps = deps.select { |d, _| key.against.key?(d) } if !key.whole?
    return deps.map { |d, pin|
      meant = versions_meant(registry, world, key, d, pin, scope)
      return nil if meant.length > 1
      [d, meant.first]
    }
  end

  # SPEC: --rebuild builds again every stale install of its targets, the
  # ones that are not whole among them, where it is, at its version, as it
  # was asked for, and its record then reads :ok. Exactly what
  # --check-for-updates lists as NEEDS_REBUILD.
  # Nothing else moves, and -d moves nothing.
  #
  # Planned as the install itself was, with what it was built
  # against asked for by name: a dependency the recipe has grown since
  # the install was made, or one that is gone, from behind an installed
  # package too, is put in first, and nothing already there moves. An
  # install whose dependencies cannot be known refuses the whole run,
  # before anything moves. What is put in is a dependency, at a version
  # that nobody asked for: --upgrade moves it when its default does.
  #
  # Dependencies first; and one that is not whole in the stack that it is
  # in, whichever the invocation's is.
  def rebuild(registry, world, req, targets)
    found = targets.flat_map { |t|
      stale(registry, world, t, req.stack)
        .select { |k| asked_about?(registry, k.name, req) }
        .map { |k|
          [k, scope_at(registry, k, t),
           built_against(registry, world, k, scope_to_guess(registry, k, t))]
        }
    }.uniq(&:first)
    return Outcome.new(0, world, "nothing stale") if found.empty?
    found = dependencies_first(registry, found)

    if (k, = found.find { |_, _, deps| deps.nil? })
      return Outcome.new(1, world, "#{k.name}: built against what?")
    end
    return Outcome.new(0, world, "dry run") if req.dry

    return Outcome.new(0, built_again(registry, world, found), "rebuilt")
  rescue Conflict => e
    return Outcome.new(1, world, "Version conflict: #{e.message}")
  end

  def dependencies_first(registry, found)
    order = found.flat_map { |k, sc|
      closure_of(registry, k.name, sc) + [k.name]
    }.uniq
    return found.sort_by { |k, _| order.index(k.name) }
  end

  # The world with each of `found`, [install, its scope, what to build it
  # against], built again where it is.
  def built_again(registry, world, found)
    for k, sc, deps in found do
      entries, sc, bound = plan(registry, world - [k],
                                [[k.name, k.ver], *deps], sc,
                                asked: false)
      for name, ver, origin in entries do
        next if name == k.name
        world = with_built(registry, world, name, ver, origin, sc, :auto,
                           bound)
      end
      fresh = k.with(record: :ok,
                     against: recorded(registry, k.name, sc, bound))
      world = (world - [k] + [fresh]).to_set
    end
    return world
  end

  # No mode at all: the Tilck stack of this target -- the meta-package
  # whose dependencies are the defaults -- plus whatever wants
  # upgrading. A target without a stack gets its upgrades alone.
  def default_install(registry, world, req, scope)
    names = registry.shapes.select { |s|
      s.meta && supported?(s, scope, registry)
    }
                    .map(&:name)
    # The default set is claimed -- being a default is being wanted --
    # and the upgrades beside it are upgrades.
    claimed = names.dup
    names |= upgradable(registry, world, scope)
    return Outcome.new(0, world, "nothing to do") if names.empty?
    plain = Request.make(:install, targets: names.map { |n| [n, nil] },
                        force: false, dry: req.dry, arch: nil, board: nil,
                        cc: nil, stack: nil, contrib: false,
                        host_packages: false)
    return install(registry, world, plain, scope, claimed: claimed)
  end

  # Nothing the model knows is configurable, so -C never changes the
  # world; it either finds the package or not.
  def configure(registry, world, req, scope)
    name, _ = req.targets.first
    return Outcome.new(1, world, "Package not found") if !registry.key?(name)
    return Outcome.new(1, world, "not configurable")
  end

  # --- observations ---------------------------------------------------------

  def observe_list(registry, world, scope)
    return world.map { |k| [k.name, k.ver, k.coords, k.record] }.to_set
  end

  # SPEC: about several targets, what each needs, together: a package can
  # need an upgrade for one and a rebuild for another, and is then said
  # under both.
  def observe_check_updates(registry, world, req, targets)
    needs = { "UPGRADE" => [], "REBUILD" => [], "INSTALL" => [] }
    for t in targets do
      bumped = upgradable(registry, world, t)
      old = stale(registry, world, t, req.stack).map(&:name)
      gone = missing_dependencies(registry, world, t, req.stack) -
             bumped - old
      needs["UPGRADE"] |= bumped
      needs["REBUILD"] |= old
      needs["INSTALL"] |= gone
    end

    out = needs.transform_values { |names|
      names.select { |n| asked_about?(registry, n, req) }
    }.reject { |_, names| names.empty? }
     .map { |what, names| "NEEDS_#{what} #{names.sort.join(' ')}" }
    return Outcome.new(out.empty? ? 0 : 2, world, out.join("\n"))
  end

  # SPEC: a dependency an installed package was built against that has
  # no install at the version and coordinates it would be found at is
  # missing, and --check-for-updates says so: an installed package
  # nothing can build with is not a tree that is up to date. One that
  # nobody can put back is not said here (lost). Asked of
  # the installs of the target, and of the stack that -H names, and at the
  # versions that the tree knows, as the rest of the report is.
  def missing_dependencies(registry, world, scope, stack)
    return world.flat_map { |k|
      next [] if !of_target?(registry, k, scope)
      next [] if !of_stack?(registry, k, stack)
      next [] if !known?(registry, k, scope)
      needs(registry, world, k, scope)
        .select { |_, _, there| there.empty? }.map(&:first) -
        lost(registry, world, k, scope)
    }.uniq
  end

  def observe_installable(registry, world, scope)
    return registry.shapes.select { |s| supported?(s, scope, registry) }
                   .map(&:name).to_set
  end

  def observe_layout(registry, world, scope)
    target = ->(a) {
      next nil if a.gcc_ver.nil?
      Coords.new("tilck-#{a.name}", scope.board_of(a), "gcc-#{a.gcc_ver}")
            .pkgs_dir.to_s
    }
    v = { "PKGS_TARGET" => target.call(scope.env_arch) }
    for a in ALL_ARCHS.values do
      p = target.call(a)
      v["PKGS_TARGET_#{a.name}"] = p if p
    end
    return v
  end

  # --- one step -------------------------------------------------------------

  SCOPED_BY_ARCH = %i[install default installable].freeze

  def step(registry, world, req, inv)
    if (why = board_refusal(req, inv) || host_packages_refusal(req) ||
              force_refusal(req) || needed_refusal(req))
      return Outcome.new(1, world, why)
    end
    sc = scope(inv, req, arch_is_scope: SCOPED_BY_ARCH.include?(req.mode))

    case req.mode
    when :install
      if req.arch == :all || req.board == :all
        install_every(registry, world, req, sc)
      else
        install_rounds(registry, world, req, sc)
      end
    when :uninstall then uninstall(registry, world, req, sc)
    when :upgrade   then upgrade(registry, world, req, targets(inv, req))
    when :rebuild   then rebuild(registry, world, req, targets(inv, req))
    when :mark_manual then mark(registry, world, req, sc, :manual)
    when :mark_auto   then mark(registry, world, req, sc, :auto)
    when :autoremove  then autoremove(registry, world, req, sc)
    when :clean     then clean(registry, world, req, sc)
    when :configure then configure(registry, world, req, sc)
    when :default   then default_install(registry, world, req, sc)
    when :check_updates
      observe_check_updates(registry, world, req, targets(inv, req))
    when :list, :installable, :inputs, :layout, :context
      Outcome.new(0, world, "")
    else raise "unknown mode #{req.mode}"
    end
  end

  # SPEC: -f has a meaning for -s, for -u and for the marks. Anywhere else
  # it is refused, with -d too: the implementation took it and ignored it,
  # and --rebuild -f reads like "build everything again".
  def force_refusal(req)
    return nil if !req.force
    return nil if %i[install uninstall mark_manual mark_auto]
                    .include?(req.mode)
    return "-f means nothing in this mode"
  end

  # SPEC: --needed-by-tilck narrows the check, what decides its answer, and
  # its two remedies. Anywhere else it is refused, as -f is.
  def needed_refusal(req)
    return nil if !req.needed
    return nil if %i[check_updates inputs rebuild upgrade].include?(req.mode)
    return "--needed-by-tilck means nothing in this mode"
  end

  # SPEC: --with-host-packages widens ALL and nothing else.
  def host_packages_refusal(req)
    return nil if !req.host_packages
    return nil if req.targets.any? { |n, _| n == :all }
    return "--with-host-packages applies to ALL"
  end

  # SPEC: -b names one arch's board. With -a ALL it is refused, and
  # so is a board the arch in effect does not have -- for every mode,
  # at the door, before anything is read.
  def board_refusal(req, inv)
    return nil if !req.board.is_a?(String)
    return "one arch's board" if req.arch == :all
    a = req.arch.is_a?(Architecture) ? req.arch : inv.env_arch
    return a.all_boards.include?(req.board) ? nil : "unknown board"
  end

  # `-s X -a ALL`: once per arch, threading the world through; `-b
  # ALL`: once per board of each arch, the same way.
  #
  # SPEC: a root this arch cannot build is skipped, and the others are
  # still installed. The implementation skips the whole arch as soon
  # as one root is unsupported, while printing that it skipped the
  # package.
  def install_every(registry, world, req, sc)
    archs = req.arch == :all ? ALL_ARCHS.values : [sc.arch]
    for a in archs do
      for b in (req.board == :all ? a.all_boards : [nil]) do

        s2 = sc.with(arch: a, board: b)
        here = expand_all(registry, req.targets, s2,
                          host_packages: req.host_packages).select { |n, _|
          s = registry[n]
          s.nil? || supported?(s, s2, registry)

        }
        next if here.empty?
        o = install_rounds(registry, world, req.with(targets: here), s2)
        return o if o.rc != 0
        world = o.world
      end
    end
    return Outcome.new(0, world, "installed")
  end

  # --- one build, however it ends -------------------------------------------

  # One install at one instant of its build, on disk.
  #
  #   here    what is at its place: nil, nothing; :old, what was there
  #           before this build; :held, the record of the old one alone;
  #           :part, the new one, which something can still refuse, or an
  #           old one that is being deleted; :new, the new one, whole
  #   kept    what is set aside of the old one: nil, :old, or :part when it
  #           is not all of it
  #   staged  is there a tree that is being built?
  #
  Place = Data.define(:here, :kept, :staged) do
    def to_s = "#{here || "nothing"}, kept: #{kept || "nothing"}" \
               "#{", a tree being built" if staged}"
    def whole? = %i[old new].include?(here)
  end

  # SPEC: at no instant of a build is there more than one tree of it under
  # staging and one old install set aside, nor is the old one gone before
  # the new one is whole. So these are all the ways in which a run that is
  # killed can leave the place of an install that was whole (`old`), or
  # where there was none. Where a rename is refused (not `renames`), the old
  # one is copied and then deleted.
  def killed(old:, renames: true)
    at = ->(here, kept, staged = false) { Place.new(here, kept, staged) }
    built = old ? [[:part, :old], [:new, :old], [:new, :part]] : [[:part, nil]]
    first = if !old then [at.(nil, nil), at.(nil, nil, true)]
            else
              [at.(:old, nil), at.(nil, :old), at.(:held, :old),
               at.(:held, :old, true), at.(nil, :old, true)]
            end
    copied = old && !renames ? [at.(:old, :part), at.(:old, :old)] : []
    return first + copied + built.map { |h, k| at.(h, k) } + [at.(:new, nil)]
  end

  # SPEC: -C builds an install again where it is, with nothing set aside. So
  # there is no old one to come back: from before the first change until the
  # last it is not whole, and it stays so if the run is killed, fails or is
  # stopped. What builds it then does it from the sources (`ends`, as after
  # any other). The implementation left what make had come to, with the
  # record of the old one, and that was an install as any other.
  def killed_in_place = %i[old part new].map { |x| Place.new(x, nil, false) }

  # SPEC: the next build of the install settles first what a killed one had
  # set aside. What is in place stays if it is whole: the kill came when the
  # new one was accepted already, or before the old one was touched. Else it
  # goes, and the old one is back. The implementation deleted the old one,
  # and with it the only install that there was.
  def settled(place)
    return place if place.kept.nil?
    return place.with(kept: nil) if place.whole?
    return place.with(here: :old, kept: nil)
  end

  # SPEC: what a build leaves, from any of those. Accepted, the new install.
  # However else it ends -- it fails, it is refused, it is stopped -- the one
  # that was there before it, whole or not, if there was any: an install
  # leaves the toolchain only for a new one that is accepted. Nothing stays
  # set aside. And the tree of a build that fails stays for its logs, until
  # the next build of the same install deletes it before anything else: so
  # there is one, however many builds have failed.
  #
  # `how`: :accepted; :failed, in the middle of the build; :refused or
  # :stopped, when it is in its place already.
  def ends(place, how)
    return Place.new(:new, nil, false) if how == :accepted
    return settled(place).with(staged: how == :failed)
  end

  # --- argv -----------------------------------------------------------------

  # The enumerated grammar, parsed independently of OptionParser so
  # that main.rb's own reading of it is under test too.
  #
  #   -s X[:V] (repeatable)  -u X[:V]  -S ARCH  -U ARCH  -f  -d
  #   -a ARCH|ALL  -b BOARD|ALL  -c VER  -H STACK  --upgrade  --clean
  #   -C X[:V]
  #   -l  --check-for-updates  --list-installable  --list-inputs
  #   --print-layout  --needed-by-tilck
  #   (nothing)  -> the default install
  def parse(argv)

    mode = :default
    targets = []
    force = dry = host_packages = needed = false
    arch = board = cc = stack = nil
    a = argv.dup

    split = ->(s) {
      n, v = s.split(":", 2)
      [n == "ALL" ? :all : n, v.nil? ? nil : (v == "ALL" ? :all : Ver(v))]
    }

    # A mode that names packages takes every bare word that follows:
    # `-s a b` is two targets, as main.rb's get_multiple_args reads it.
    named = ->() {
      targets << split.call(a.shift)
      targets << split.call(a.shift) while a.first && !a.first.start_with?("-")
    }

    while !a.empty?
      t = a.shift
      case t
      when "-s" then mode = :install;   named.call
      when "-u" then mode = :uninstall; named.call
      when "-S" then mode = :install;   targets << ["gcc-#{a.shift}-musl", nil]
      when "-U" then mode = :uninstall; targets << ["gcc-#{a.shift}-musl", nil]
      when "-C" then mode = :configure; named.call
      when "-f" then force = true
      when "-d" then dry = true
      when "-a"
        x = a.shift
        arch = x == "ALL" ? :all : ALL_ARCHS[x]
      when "-b"
        x = a.shift
        board = x == "ALL" ? :all : x
      when "-c"
        x = a.shift
        cc = x == "ALL" ? :all : Ver(x)
      when "-H" then stack = Coords.parse_stack_ver(a.shift)
      when "--upgrade"           then mode = :upgrade
      when "--rebuild"           then mode = :rebuild
      when "--autoremove"        then mode = :autoremove
      when "--mark-manual"       then mode = :mark_manual; named.call
      when "--mark-auto"         then mode = :mark_auto;   named.call
      when "--clean"             then mode = :clean
      when "-l"                  then mode = :list
      when "--check-for-updates" then mode = :check_updates
      when "--list-installable"  then mode = :installable
      when "--list-inputs"       then mode = :inputs
      when "--print-layout"      then mode = :layout
      when "-j"                  then mode = :context
      when "--with-host-packages" then host_packages = true
      when "--needed-by-tilck"   then needed = true
      when "-q", "--ascii", "-n" then nil          # change nothing
      when "-g"                  then a.shift      # -l grouping
      else raise "model: unknown argv token #{t}"
      end
    end

    return Request.make(mode, targets: targets, force: force, dry: dry,
                        arch: arch, board: board, cc: cc, stack: stack,
                        contrib: false, host_packages: host_packages,
                        needed: needed)
  end

  # --- worlds ---------------------------------------------------------------

  def key(name, ver, coords, record: :ok, origin: :default, mark: :manual,
          against: {})
    Key.new(name: name, ver: Ver(ver), coords: coords, record: record,
            origin: origin, mark: mark,
            against: against.transform_values { |v| Ver(v) })
  end

  def world(*keys) = keys.to_set
end
