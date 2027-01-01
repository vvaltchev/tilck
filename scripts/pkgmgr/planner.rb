# SPDX-License-Identifier: BSD-2-Clause
#
# THE PLANNER: from a request to a Plan, deciding everything and
# doing nothing.
#
# Every function here takes the registry, a World, what was asked
# and a Scope, and returns a Plan or a Refusal. It reads no global,
# opens no block, holds no state, and touches no disk: the answer is
# a function of its arguments, and a test can hand it a World built
# in memory and read the Plan back. The executor runs what it
# returns; the model (tests/model/model.rb) says what it should
# return, and the two are compared on values.
#
# It knows no package. Where an install goes, which versions a package
# offers, what it depends on: those are the package's answers, asked
# of it bound to the scope in hand (Package#at). The one rule of its
# own is the -f rule: what a forced install replaces is exactly what
# it would write, decided from the same scope and the same world as
# the rest of the plan (at_the_place_of).
#

require 'set'
require_relative 'plan'
require_relative 'world'
require_relative 'install_selector'
require_relative 'dep_resolver'
require_relative 'version_solver'

module Planner

  module_function

  # --- dependencies, at a scope ---------------------------------------------

  # What `pkg` at `ver` depends on, under `scope`: what it declares,
  # plus the cross compiler of the scope's arch for a target package,
  # since that is what it is built with. ONE answer, read by the graph
  # and by the version binder alike: a dependency the graph knew and
  # the binder did not left the compiler with no version bound, and
  # a build with none.
  def deps_of(registry, pkg, ver, scope)
    at = pkg.at(scope)
    deps = at.check_dep_pins(at.dep_list_for(ver))
    cc = scope.arch.cross_cc_pkg
    if pkg.target? && registry.get(cc) && deps.none? { |d| d.name == cc }
      deps += [Dep(cc, true)]
    end
    return deps
  end

  # { "name" => ["dep", ...] } for every registered package. stacks:
  # false leaves the Tilck stacks' meta-packages with no dependencies,
  # for the one derivation that must not ask them (the host world).
  #
  # Remembered by the registry per (scope, stacks): the graph is the
  # declared structure -- dep_list_for(nil), the same whatever is
  # installed -- so it changes only when the registry does, and one
  # listing asks for it from ten places.
  def graph(registry, scope, stacks: true)
    return registry.remembered_graph(scope, stacks) {
      registry.all_packages.to_h { |pkg|
        next [pkg.name, []] if !stacks && pkg.metapackage?
        [pkg.name, deps_of(registry, pkg, nil, scope).map(&:name)]
      }.freeze
    }
  end

  # --- versions ------------------------------------------------------------

  # The version bound to every package in the closure of `requested`
  # ([[name, ver-or-nil], ...]), pins and defaults resolved together:
  # two roots pinning one dependency to different versions is a
  # conflict, found here and not by whichever was merged last. Returns
  # [bound, notes]; notes say where a pin displaced a default. Raises
  # VersionSolver's errors.
  def bind(registry, requested, scope)

    notes = []
    bound = VersionSolver.resolve(
      requested,
      deps_of: ->(n, v) {
        pkg = registry.get(n)
        pkg ? deps_of(registry, pkg, v, scope) : []
      },
      default_of: ->(n) { registry.get(n)&.at(scope)&.default_ver },
      on_override: ->(n, default_ver, pinned, path) {
        notes << "#{n}: using #{pinned}, not the default #{default_ver} " \
                 "(pinned via #{path.join(' -> ')})"
      },
    )

    return [bound, notes]
  end

  # The version of each direct dependency `pkg` at `ver` is built
  # against: what the request bound it to. What .install records as
  # `against`.
  # Every caller binds the closure first (bind), and a direct
  # dependency is in the closure, so there is no other rung. `pkg`
  # is bound: a stack's dependencies are asked at a scope.
  def against_of(pkg, ver, bound)
    return pkg.dep_list_for(ver).to_h { |d| [d.name, bound.fetch(d.name)] }
  end

  # --- the install plan ------------------------------------------------------

  # What `-s requested` does, in order: the re-marks, then every
  # requested package that is not installed at its bound version, and
  # everything that these need and that is not, dependencies first. So
  # each build finds its whole closure there.
  #
  #   requested   [[name, ver-or-nil], ...]
  #   force       build what is requested where it is installed too: as
  #               one that is asked for now, and in place of the one that
  #               is there (Replace), which is not removed for it
  #   claimed     names the request speaks for: asked for by name, or
  #               the default set. Manual when built, and re-marked
  #               manual when already here as somebody's dependency
  #   upgrades    names in it for having an older version here: they
  #               inherit the mark of what they replace
  #
  # What is built besides is a dependency.
  #
  def plan_install(registry, world, requested, scope, force: false,
                   claimed: nil, upgrades: [])

    claimed ||= requested.map(&:first)

    # Every name asked for is a package; an orphan on disk is -u's
    # business, not something to build.
    if (unknown = requested.map(&:first).find { |n| registry.get(n).nil? })
      return Refusal.new(message: "Package not found: #{unknown}")
    end

    begin
      bound, notes = bind(registry, requested, scope)
    rescue VersionSolver::ConflictError, VersionSolver::UnstableError => e
      return Refusal.new(message: "Version conflict: #{e.message}")
    end

    # Which host stack this request builds into: the host_gcc version
    # it resolves to. `-s host_gcc:13.4.0` therefore builds the 13.4.0
    # stack, headers and glibc included, rather than borrowing another
    # compiler's sysroot; a request that binds no compiler builds into
    # the stack in effect.
    scope = scope.with(stack: bound["host_gcc"] || scope.stack)

    actions = []

    # The world in which it is decided what to build: what -f builds again
    # is not there. At the version that the request means, which a pin
    # beside it may have moved.
    old = !force ? [] : requested.flat_map { |name, _|
      at_the_place_of(registry, world, name, bound[name], scope)
    }
    world = World.of(world.installs.reject { |i| old.include?(i) })

    # A package asked for by name is the user's from now on, even when
    # it was already here as somebody's dependency, at the version the
    # request means.
    for name in claimed do
      pkg = registry.get(name)
      inst = pkg.at(scope, world: world).find_install(bound[name])
      actions << Mark.new(install: inst, manual: true) if inst && !inst.manual
    end

    # What is already installed, at the version bound for it. Only the
    # closure is asked: a package outside it cannot be in the plan.
    installed = bound.select { |n, v|
      registry.get(n)&.at(scope, world: world)&.installed?(v)
    }.keys.to_set

    # A meta-package is made of its dependencies: walked through even
    # when installed, so that a member added to it since is planned.
    walked = installed.select { |n| registry.get(n).metapackage? }

    order = DepResolver.resolve(requested.map(&:first),
                                graph(registry, scope), installed, walked)

    # The versions that the user asked for: a root that nobody claims has
    # one for the plan's own reasons (plan_rebuild).
    named = requested.select { |n, v| v && claimed.include?(n) }
                     .map(&:first).to_set

    for name in order do
      pkg = registry.get(name)
      ver = bound[name]
      moved = ver != pkg.at(scope).default_ver
      origin = named.include?(name) || moved ? :pinned : :default
      mark = if claimed.include?(name) then :manual
             elsif upgrades.include?(name) then inherited_mark(world, name)
             else :auto
             end

      # Built because the one that is there is not whole, it is that one
      # again, there for the same reasons. A package that the user asked
      # for would else be somebody's dependency after a killed rebuild,
      # and --autoremove's to take.
      here = at_the_place_of(registry, world, name, ver, scope)
      if !here.empty?
        origin = here.all?(&:default_install) ? :default : :pinned
        mark = :manual if here.any?(&:manual)
      end

      build = Build.new(
        name: name, ver: ver, scope: scope, origin: origin, mark: mark,
        bound: bound, against: against_of(pkg.at(scope), ver, bound)
      )
      # One build for all that it writes, the installs of two archs too.
      there = old.find { |i| i.pkgname == name }
      actions << (there ? Replace.new(install: there, build: build) : build)
    end

    return Plan.new(actions: actions, scope: scope, bound: bound,
                    notes: notes)
  end

  # What is where an install of `name` at `ver` would go, whole or not:
  # exactly those coordinates, and nothing about the compiler or the arch
  # on their own -- the coordinates ARE the compiler and the arch. An arch
  # is not enough: a forced zlib for one board once took the other board's
  # away. And it is that one version: with -f, one GCC once took all six.
  # One per arch the install writes (gnuefi's for i386 writes two).
  def at_the_place_of(registry, world, name, ver, scope)
    at = coords_of_install_for(registry.get(name), ver, scope)
    return world.of(name).select { |i|
      i.ver == ver && at.include?(i.coords)
    }
  end

  # The mark an upgrade inherits: manual if any default install of the
  # name is the user's, since that is what the new version replaces.
  def inherited_mark(world, name)
    manual = world.of(name).any? { |i| i.default_install && i.manual }
    return manual ? :manual : :auto
  end

  # --- what a question about the installs is about ----------------------------

  # THE TARGETS of --check-for-updates, --rebuild and --upgrade, each as
  # the scope that names it: the arch and board of the invocation, with
  # -a and -b in place of the shell's; every board of the arch for -b
  # ALL; every board of every arch for -a ALL. What they answer about
  # several targets is what they answer about each, together.
  def targets_of(req, scope)
    return ALL_ARCHS.values.flat_map { |a| boards_of(a, scope) } \
      if req.every_arch?
    arch = req.arch || scope.arch
    return boards_of(arch, scope) if req.every_board?
    return [scope.with(arch: arch, board: req.board)]
  end

  # An arch with no board, which is one with no target packages so far,
  # is still one the host's tools can be for.
  def boards_of(arch, scope)
    return (arch.boards || [nil]).map { |b| scope.with(arch: arch, board: b) }
  end

  # THE INSTALLS OF ONE TARGET: what a build for it uses, and what an
  # install made for it would write again.
  #
  # The package has to build for the target. A host tool or a source-only
  # package is then every target's, wherever it is: a tool built in
  # another stack is judged, and rebuilt, where it is. The install of a
  # target package is the target's when it is at the coordinates that
  # one made now would take -- gnuefi's for i386 is two, since the one
  # loader is 64-bit. So the installs for another arch, for another board,
  # or made by another version of the cross compiler are not: the build
  # at hand does not link them, and a run is in one GCC_TC_VER and can
  # build none of another.
  def of_target?(inst, scope)
    pkg = inst.pkg
    return false if !pkg.at(scope).supported?
    return true if !pkg.target?
    return coords_of_install_for(pkg, inst.ver, scope).include?(inst.coords)
  end

  # ...and of those, the ones that `stack`, the host stack that -H names, is
  # a question about: of what belongs to a stack, what belongs to that one.
  # What belongs to none is asked about whichever the stack is, and so is
  # everything when -H names none (nil).
  def of_stack?(inst, stack)
    own = inst.pkg.stack_of_install(inst)
    return stack.nil? || own.nil? || own == stack
  end

  # ...and with --needed-by-tilck (`needed`), only those of the packages that a
  # build of Tilck uses. It is how CMake asks. It asked as a person does who
  # looks at the whole toolchain, and no build could be configured while the GCC
  # of a host stack was stale, which is there to build a QEMU.
  def asked_about?(pkg, needed) = !needed || pkg.needed_by_tilck?

  # --- upgrades, staleness, rebuilds ---------------------------------------

  # Packages with an install at the scope's coordinates that was made
  # as the default version, which has since moved, and where the new one
  # is not there yet. The package says (needs_upgrade?): the stack
  # compiler never does.
  def upgradable(registry, world, scope)
    return registry.all_packages.select { |p|
      b = p.at(scope, world: world)
      b.supported? && b.needs_upgrade?
    }
  end

  # --upgrade: the upgradable packages at their new defaults, claimed
  # by nobody -- the new version is the user's exactly as much as the
  # old was, and inherits its mark. `needed`: asked_about?.
  def plan_upgrade(registry, world, scope, needed: false)
    names = upgradable(registry, world, scope)
              .select { |p| asked_about?(p, needed) }.map(&:name)
    return plan_install(registry, world, names.map { |n| [n, nil] }, scope,
                        claimed: [], upgrades: names)
  end

  # The installs of the scope's target that are not whole, or not from
  # the sources we have now: a patch was added, a flag changed, or the
  # recipe did. Read off a JUDGED world (World#judged): every install
  # carries its record's verdict, made at ITS coordinates. [package,
  # install] pairs, dependencies first: a stale glibc is rebuilt before
  # the gcc that links it. `stack`: of_stack?.
  #
  # And one that was built against something that is gone and that nobody
  # can put back (absent): it is built again against what there is now.
  #
  # One at a version that this tree does not know is not among them, whole
  # or not: it is not judged, and nothing here could build it again.
  def stale_installs(registry, world, scope, stack: nil)

    away = absent(registry, world, scope)
    pairs = registry.all_packages.flat_map { |p|
      world.of(p.name).select { |i|
        raise ArgumentError, "#{p.name}: an unjudged world" if i.record.nil?
        next false if !of_target?(i, scope) || !of_stack?(i, stack)
        next false if i.record == :unknown
        i.record != :ok || !away[i].last.empty?
      }.map { |i| [p, i] }
    }

    return dependencies_first(registry, pairs, scope)
  end

  # `found`, a list of [package, ...], in the order to build them in.
  def dependencies_first(registry, found, scope)
    order = DepResolver.resolve(found.map { |p, _| p.name }.uniq,
                                graph(registry, scope))
    return found.sort_by { |p, _| order.index(p.name) }
  end

  # Why `pkg` cannot be built at `scope`, or nil: the host it needs
  # (its own, or the world it belongs to), else the arch, else the
  # board -- questions only a target package can answer "no" to.
  def unsupported_reason(registry, pkg, scope)

    closure = DepResolver.dep_closure(pkg.name, graph(registry, scope))
    for n in [pkg.name] + closure do
      p = registry.get(n)&.at(scope)
      next if p.nil? || p.host_supported?
      who = n == pkg.name ? "" : " (needs #{n}, which requires it)"
      return "host: #{pkg.name} requires #{p.host_requirement}#{who}"
    end

    b = pkg.at(scope)
    return "arch #{scope.arch.name}" if !b.arch_supported?
    return "board #{scope.board_of(scope.arch)}" if !b.board_supported?
    return nil
  end

  # --rebuild: every stale install of the targets rebuilt where it is, at
  # its version, against what it was built against, as it was asked for.
  # Planned as the install itself was, with what it was built against
  # asked for by name, so that a dependency the recipe has grown since
  # (QEMU learned libslirp) is put in first and nothing already there
  # moves. An install whose dependencies cannot be known -- no record,
  # two present -- refuses the whole run before anything moves.
  #
  # One that is not whole is not there to be used as it was. What it
  # does not say of itself is not guessed, and does not stop the run: it
  # is built as a new one would be in its place, in its stack.
  #
  # `stack`: of_stack?. `needed`: asked_about?.
  def plan_rebuild(registry, world, targets, stack: nil, needed: false)

    # Each once, and with the first target it is of: a host tool for one
    # board is built for that board, which its coordinates do not say.
    stale = targets.flat_map { |t|
      stale_installs(registry, world, t, stack: stack)
        .select { |pkg, _| asked_about?(pkg, needed) }
        .map { |pkg, inst| [pkg, inst, t] }
    }.uniq { |_, inst, _| inst }

    if stale.empty?
      where = targets.map(&:target).join(", ")
      where += " and the #{Coords.stack_name(stack)} stack" if stack
      where += " that a build of Tilck uses" if needed
      return Plan.new(actions: [], scope: targets.first, bound: {},
                      notes: ["Every install for #{where} was built from " \
                              "the sources we have"])
    end

    notes = ["Installs to rebuild, dependencies first:"]
    stale.each { |pkg, inst|
      notes << "  #{pkg.name}:#{inst.ver} at #{inst.coords}"
    }

    # Not against what is gone and nobody can put back: the version is then
    # the one that a new install would get.
    away = targets.to_h { |t| [t, absent(registry, world, t)] }
    lost = stale.to_h { |_, inst, scope| [inst, away[scope][inst].last] }
    actions = build_again(registry, world, stale, lost)
    return actions if actions.is_a?(Refusal)

    return Plan.new(actions: actions, scope: targets.first, bound: {},
                    notes: notes)
  end

  # The actions that build `found` again, each [package, install, scope] and
  # dependencies first, or a Refusal. `without`: the names, per install, of
  # what it was built against and is not to be asked for again.
  def build_again(registry, world, found, without)

    # What each was built against, all of it settled before anything
    # is planned around it.
    against = found.map { |pkg, inst, scope|
      versions, ambiguous = deps_of_install(registry, world, pkg, inst,
                                            scope)
      versions = versions.except(*without.fetch(inst))
      if inst.broken
        next versions.select { |n, _| inst.against.key?(n) }
      end
      if !ambiguous.empty?
        return Refusal.new(message:
          "#{pkg.name}:#{inst.ver} has no record of which " \
          "#{ambiguous.join(', ')} it was built against, and more than " \
          "one is installed. Rebuild it through the package that pinned " \
          "it: -s <that package>:<ver> -f")
      end
      versions
    }

    actions = []
    after = world

    found.zip(against).each do |(pkg, inst, scope), versions|
      sc = pkg.scope_at(inst, scope)
      # In the world as the rebuilds before it leave it, and without it,
      # since it is going to be built: all that it needs has to be there,
      # and not only what it was built against.
      rest = World.of(after.installs.reject { |i| i == inst })
      sub = plan_install(registry, rest, [[pkg.name, inst.ver],
                                          *versions.to_a], sc, claimed: [])
      return sub if sub.is_a?(Refusal)

      # The dependencies grown since, or gone. The install itself is not
      # among them: it is rebuilt where it is, by the Replace -- at its
      # own stack, whichever stack the request resolved to. An install of
      # a :stack package whose compiler is gone resolves to the stack in
      # effect, and a plan at that stack builds the package there: a
      # second copy at the wrong stack, pinned, with the old one set
      # aside and never put back.
      mine = sub.builds.reject { |b| b.name == pkg.name }

      mine << Replace.new(install: inst, build: Build.new(
        name: pkg.name, ver: inst.ver, scope: sc,
        origin: inst.default_install ? :default : :pinned,
        mark: inst.manual ? :manual : :auto, bound: sub.bound,
        against: against_of(pkg.at(sc), inst.ver, sub.bound)
      ))
      actions += mine
      after = sub.with(actions: mine).apply(registry, after)
    end

    return actions
  end

  # --- the observations -------------------------------------------------------

  # --check-for-updates: [rc, lines]. Three different problems with
  # three different remedies, reported separately: a bumped version
  # needs --upgrade; a package built from sources that have since
  # changed needs --rebuild; a package that an installed package was
  # built against and that is gone -- a stack's compiler removed with
  # its distro env, the case a tree that reads "not installed" for a
  # missing package could never say -- needs installing again (-s).
  # 0 when nothing is needed, 2 otherwise. `stack`: of_stack?. `needed`:
  # asked_about?.
  def check_updates(registry, world, targets, stack: nil, needed: false)
    needs = targets.map { |t|
      needs_of_target(registry, world, t, stack: stack)
    }.transpose
    names = needs.map { |of_each|
      of_each.flatten.uniq.sort
             .select { |n| asked_about?(registry.get(n), needed) }.join(" ")
    }
    lines = %w[UPGRADE REBUILD INSTALL].zip(names)
                                       .reject { |_, n| n.empty? }
                                       .map { |what, n| "NEEDS_#{what} #{n}" }
    return [lines.empty? ? 0 : 2, lines]
  end

  # The names under each of the three, for one target. A package is said
  # once, under the first that has it: its upgrade rebuilds it, and
  # either puts it there.
  def needs_of_target(registry, world, scope, stack:)
    upgrades = upgradable(registry, world, scope).map(&:name)
    stale = stale_installs(registry, world, scope, stack: stack)
              .map { |p, _| p.name }
    gone = missing_dependencies(registry, world, scope, stack: stack)
    return [upgrades, stale, gone - upgrades - stale]
  end

  # What each install needs and is not there, in two lists of names: what
  # can be installed again, and what nobody can put back, since it was at a
  # version that this tree does not build any more. The first is the
  # check's NEEDS_INSTALL, and nothing that was built against it has to be
  # built again. For the second the install itself has to be: NEEDS_REBUILD.
  #
  # Read from the tree each time: so it is the same whether somebody forced
  # a removal, or it was killed, or a directory was deleted by hand.
  def absent(registry, world, scope)
    known = registry.known_versions(scope: scope)
    return install_graph(registry, world, scope).last
      .transform_values { |gone|
        gone.group_by(&:first).partition { |n, all|
          all.any? { |_, v| known[n].include?(v) }
        }.map { |part| part.map(&:first) }
      }
  end

  # The packages some installed package was built against and that
  # can be installed again (absent), for the
  # installs of the scope's target. `stack`: of_stack?. In a judged world,
  # as nobody is asked to put back what only an install at a version that
  # this tree does not know was built against.
  def missing_dependencies(registry, world, scope, stack: nil)
    return absent(registry, world, scope).flat_map { |i, (again, _)|
      # mutation: equivalent -- an empty list is an empty list
      next [] if again.empty?
      next [] if !of_target?(i, scope) || !of_stack?(i, stack)
      next [] if i.record == :unknown
      again
    }.uniq
  end

  # --list-installable: [name, tag] in dependency order, the tag
  # "host-world" for what only the host world's roots need, "default"
  # for the default set and what it pulls in, "optional" otherwise.
  # Compilers are included: `-s <full-name>` works on them too.
  def installable(registry, scope)

    installable = registry.all_packages.reject { |p|
      p.at(scope).get_installable_list.empty?
    }
    g = graph(registry, scope)
    empty = Set.new
    defaults = registry.all_packages.select { |p| p.at(scope).default? }
    default_set = DepResolver.resolve(defaults.map(&:name), g, empty).to_set
    world = registry.host_world_names.to_set

    return DepResolver.resolve(installable.map(&:name), g, empty).map { |n|
      tag = if world.include?(n) then "host-world"
            elsif default_set.include?(n) then "default"
            else "optional"
            end
      [n, tag]
    }
  end

  # --- which installations -u means -------------------------------------------

  # What no removal may take: the interpreter this runs on.
  NEVER_REMOVE = ["ruby"].freeze

  # The coordinates an uninstall of `pkg` is about. Written out per
  # kind rather than derived, so that a reader can check each line
  # against the layout table in docs/package_manager.md.
  def uninstall_where(registry, pkg, all_pkgs, cc, arch, board, scope)

    # -c names the plain gcc stack of a version; ALL is :any, every
    # stack; "syscc" names no stack directory at all, and matches none.
    stack_of = ->(default) {
      next default if cc.nil?
      cc.is_a?(Version) ? Coords.stack_name(cc) : cc
    }

    # The board of an arch's coordinates: -b's, every one for ALL, the
    # scope's for the arch without it.
    env_of = ->(a) {
      next :any if board.eql?("ALL")
      board.nil? ? scope.board_of(a) : board
    }

    arch_of = ->(a) {
      x = a.is_a?(Architecture) ? a : ALL_ARCHS[a]
      raise ArgumentError, "Unknown arch: #{a}" if x.nil?
      x
    }

    target_at = ->(a, board, default_stack) {
      CoordsFilter.new(machine: Coords.target_machine(a), env: board,
                       stack: stack_of.call(default_stack))
    }

    # ALL: everything installed for this scope -- the target arch at
    # its current coordinates, and every host and noarch package --
    # or every arch and board with -a ALL. -c narrows to one stack.
    if all_pkgs
      st = stack_of.call(:any)
      return [CoordsFilter.new(machine: :any, env: :any, stack: st)] \
        if arch.eql?("ALL")

      a = arch.nil? ? scope.arch : arch_of.call(arch)
      return [
        CoordsFilter.new(machine: "noarch", env: :any, stack: st),
        CoordsFilter.new(machine: scope.host.machine, env: :any, stack: st),
        target_at.call(a, env_of.call(a), :any),
      ]
    end

    # An orphan has no package to say where it lives, so -a, -b and -c
    # are read directly as coordinates: an arch's machine, a board's
    # env, a stack. With none, every copy goes.
    if pkg.nil?
      st = stack_of.call(:any)
      env = (board.nil? || board.eql?("ALL")) ? :any : board
      return [CoordsFilter.new(machine: :any, env: env, stack: st)] \
        if arch.nil? || arch.eql?("ALL")
      a = arch_of.call(arch)
      return [CoordsFilter.new(machine: Coords.target_machine(a), env: env,
                               stack: st)]
    end

    at = pkg.at(scope)

    # Noarch: one place, and none of -a, -b and -c can mean anything.
    if pkg.noarch?
      return [] if !arch.nil? || !board.nil? || (!cc.nil? && cc != :any)
      return [CoordsFilter.exact(at.coords)]
    end

    # Host: -a and -b mean nothing. -c selects a stack, for a :stack
    # package.
    if pkg.on_host
      return [] if !arch.nil? || !board.nil?
      return [CoordsFilter.exact(at.coords)] if cc.nil? || cc == :any
      return [] if pkg.host_tier != :stack || !cc.is_a?(Version)
      return [CoordsFilter.exact(Coords.new(scope.host.machine, nil,
                                            Coords.stack_name(cc)))]
    end

    # Target.
    if arch.eql?("ALL")
      return ALL_ARCHS.values.map { |a| target_at.call(a, :any, :any) }
    end

    a = arch.nil? ? scope.arch : arch_of.call(arch)
    return [target_at.call(a, env_of.call(a),
                           Coords.stack_name(a.gcc_ver))]
  end

  # WHICH installations `-u` means, as one value.
  #
  # This is the argument-computing layer -- the one every -u bug lived
  # in -- so it is one function, with the coordinates written out per
  # kind of package, and the plan then asks each installation
  # `matches?` and nothing else.
  #
  #   ver       nil = the default version if it is HERE, else every
  #             version here; "ALL" = every version; a Version = that
  #             one, and if it is not here, nothing (and a note).
  #   compiler  nil = the compiler these coordinates imply; "ALL" =
  #             any; a version = the stack "gcc-<ver>".
  #   arch      nil = the scoped arch; "ALL" = every arch and board;
  #             a name = that arch at its board.
  #   board     nil = the arch's scoped board; "ALL" = every board of
  #             the arch; a name = that board.
  #
  # Returns the selector, or a Refusal saying why when a named version
  # is not there.
  def selector(registry, pkg, name, install_list, scope, ver: nil,
               compiler: nil, arch: nil, board: nil)

    all_pkgs = name.eql?("ALL")
    # The compiler as a Version where it is one; "syscc" as the word.
    cc = if compiler.eql?("ALL") then :any
         elsif compiler.blank?   then nil
         else SafeVer(compiler.to_s) || compiler
         end
    ver = nil if ver.blank?

    where = uninstall_where(registry, pkg, all_pkgs, cc, arch, board, scope)

    at_where = install_list.select { |e|
      (all_pkgs || e.pkgname == name) &&
      where.any? { |f| f.include?(e.coords) }
    }

    picked = if ver.eql?("ALL") || (ver.nil? && pkg.nil?)
      :all
    elsif ver
      if at_where.none? { |e| e.ver == ver }
        return Refusal.new(message: "#{name} #{ver} is not installed at " \
                                    "these coordinates")
      end
      ver
    else
      # No version named: the default if it is here, else everything
      # that is. Decided by what is at THESE coordinates -- the default
      # being installed somewhere else says nothing about here.
      d = pkg.at(scope).default_ver
      at_where.any? { |e| e.ver == d } ? d : :all
    end

    return InstallSelector.new(name: all_pkgs ? :all : name, ver: picked,
                               where: where)
  end

  # The installations `-u name ...` (or --mark) means, and what to say
  # about it: [installs, notes]. `except` names packages spared; ALL
  # spares the cross compilers unless `force`, and the host world
  # unless `host_packages` -- what -s ALL builds is what -u ALL
  # removes, and the big host packages are asked for by name, or by
  # the flag that names them all.
  def select(registry, world, name, scope, ver: nil, compiler: nil,
             arch: nil, board: nil, force: false, except: [],
             host_packages: false)

    raise ArgumentError, "Invalid package name: '#{name}'" if name.blank?

    all_pkgs = name.eql?("ALL")
    pkg = all_pkgs ? nil : registry.get(name)

    # A package's installs; everything for ALL; and for a name no
    # package has, what the scan found unclaimed -- said, since it
    # is usually a typo.
    install_list, notes =
      if pkg then [world.of(name), []]
      elsif all_pkgs then [world.installs, []]
      else [world.orphans, ["Not recognized package name: #{name}"]]
      end

    sel = selector(registry, pkg, name, install_list, scope, ver: ver,
                   compiler: compiler, arch: arch, board: board)
    return [[], notes << sel.message] if sel.is_a?(Refusal)

    picked = install_list.select { |e|
      sel.matches?(e) &&
      !except.include?(e.pkgname) &&
      !NEVER_REMOVE.include?(e.pkgname)
    }

    # Both ways of being a compiler count: the target metadata GCC's
    # installs carry, and the declaration alone. A plain -u ALL is
    # the one thing the no-force form exists to prevent.
    if all_pkgs && !force
      picked = picked.reject { |e| e.compiler? || e.pkg&.is_compiler }
    end

    if all_pkgs && !host_packages
      world_names = registry.host_world_names
      picked = picked.reject { |e| world_names.include?(e.pkgname) }
    end

    return [picked, notes]
  end

  # What else exists under a name, for the note that nothing matched:
  # the usual cause is asking about one set of coordinates while it
  # lives at another.
  def elsewhere(world, name)
    return world.installs.select { |e| e.pkgname == name }.first(8).map { |e|
      "  it is installed at #{e.coords}, version #{e.ver}"
    }
  end

  def plan_uninstall(registry, world, name, scope, ver: nil, compiler: nil,
                     arch: nil, board: nil, force: false, except: [],
                     host_packages: false)

    picked, notes = select(registry, world, name, scope, ver: ver,
                           compiler: compiler, arch: arch, board: board,
                           force: force, except: except,
                           host_packages: host_packages)

    # Nothing matched, and the caller named something specific: say
    # so, and where it is. ALL is exempt -- `-u ALL` on a clean tree
    # is a no-op by design, and so is --clean.
    silent = notes.any? { |n| n&.include?("not installed") }
    if picked.empty? && !name.eql?("ALL") && !silent
      notes << "#{name}: nothing matched, so nothing was removed"
      notes += elsewhere(world, name)
    end

    return Plan.new(actions: picked.map { |i| Remove.new(install: i) },
                    scope: scope, bound: {}, notes: notes.compact)
  end

  # What the removal of `gone` does to the installs that stay, or nil if it
  # does nothing to any. `again`: whether to find out how to build them
  # again without it.
  def breaks_of(registry, world, gone, scope, again: true)

    needs = install_graph(registry, world, scope)[1]
    direct = losses(needs, gone)
    return nil if direct.empty?

    all = direct.keys
    until (more = losses(needs, gone + all).keys - all).empty? do
      all += more
    end

    return Breaks.new(
      direct: direct, through: all - direct.keys,
      again: again ? plan_without(registry, world, gone, direct, scope) : nil
    )
  end

  # The installs that lose something with `gone`, each with what: they were
  # built against it, by their own record, and find no other install of it
  # that would do. Not one that goes itself, nor one that is not whole, which
  # is built again in any case. And not a Tilck stack: it is a list, and was
  # built against nothing.
  def losses(needs, gone)
    gone = gone.to_set
    return needs.filter_map { |i, there|
      next if gone.include?(i) || i.broken || i.pkg.metapackage?
      lost = there.group_by(&:pkgname).select { |n, all|
        i.against.key?(n) && all.all? { |d| gone.include?(d) }
      }.values.flatten
      [i, lost] if !lost.empty?
    }.to_h
  end

  # The actions that build the installs of `direct` (losses) again while
  # `gone` is still there, so that it can go then; or nil if that cannot be
  # done. It is the plan of --rebuild for the world without it. If that puts
  # any of it back it is needed: by a pin, or as today's default.
  def plan_without(registry, world, gone, direct, scope)

    known = registry.known_versions(scope: scope)
    found = direct.keys.map { |i| [i.pkg, i, scope] }
    return nil if !found.all? { |pkg, i, sc|
      registry.builds?(i, known) &&
        unsupported_reason(registry, pkg, pkg.scope_at(i, sc)).nil?
    }

    rest = World.of(world.installs - gone)
    away = absent(registry, rest, scope)
    without = direct.to_h { |i, lost|
      [i, lost.map(&:pkgname) | away[i].last]
    }
    actions = build_again(registry, rest,
                          dependencies_first(registry, found, scope),
                          without)
    return nil if actions.is_a?(Refusal)

    place = ->(i) { [i.pkgname, i.ver, i.coords] }
    after = Plan.new(actions: actions, scope: scope, bound: {}, notes: [])
                .apply(registry, rest)
    back = after.installs.map(&place) & gone.map(&place)
    return back.empty? ? actions : nil
  end

  # --mark-manual / --mark-auto: the same selection as -u, re-marked.
  def plan_mark(registry, world, name, manual, scope, ver: nil,
                compiler: nil, arch: nil, board: nil, force: false,
                host_packages: false)

    picked, notes = select(registry, world, name, scope, ver: ver,
                           compiler: compiler, arch: arch, board: board,
                           force: force, host_packages: host_packages)
    if picked.empty? && notes.none? { |n| n&.include?("not installed") }
      notes << "#{name}: nothing matched, so nothing was marked"
    end

    marks = picked.map { |i| Mark.new(install: i, manual: manual) }
    return Plan.new(actions: marks,
                    scope: scope, bound: {}, notes: notes.compact)
  end

  # --clean: every package, every version, every compiler, the host
  # world too -- and every arch, which is the one that has to be
  # said: without it, ALL means the scope's arch only.
  def plan_clean(registry, world, scope, except: [], force: false)
    return plan_uninstall(registry, world, "ALL", scope, arch: "ALL",
                          force: force, except: except,
                          host_packages: true)
  end

  # --- what each installation needs ------------------------------------------

  # What an install was built against, for a rebuild to build against
  # again. Recorded at install time; an install from before the record
  # is asked the only other way there is -- which version of each
  # dependency is present -- and cannot be answered when more than one
  # is. One present and none: the REQUEST's default, not the
  # install's. An install at a stack whose compiler is gone was built
  # by that compiler, but no record says so, and putting a compiler
  # back to rebuild an install nothing can use is not this question's
  # to decide: the model answers the default in effect, and so does
  # this. `scope` is the request's; the recipe is asked at the
  # install's own. Returns [versions, ambiguous], the second naming
  # the dependencies with two installs and no record.
  #
  # A Tilck stack was built against nothing: it is a list of packages, and
  # needs each at whichever version is there. What its record says is of the
  # day on which it was installed.
  def deps_of_install(registry, world, pkg, inst, scope)

    ambiguous = []
    sc = pkg.scope_at(inst, scope)

    said = pkg.metapackage? ? {} : inst.against
    versions = pkg.at(sc).dep_list_for(inst.ver).to_h { |d|
      next [d.name, said[d.name]] if said.key?(d.name)
      next [d.name, d.ver] if d.ver
      dep = registry.get(d.name)
      # One that is not whole was as much there when this was built.
      here = dep ? world.of(d.name).map(&:ver).uniq : []
      ambiguous << d.name if here.length > 1
      [d.name, here.first || dep&.at(scope)&.default_ver]
    }.compact

    return [versions, ambiguous]
  end

  # Where an install of `pkg` at `ver` would write, from `scope`: the
  # -f question, asked for a dependency.
  def coords_of_install_for(pkg, ver, scope)
    return pkg.at(scope).install_archs(ver).map { |a|
      pkg.at(a ? scope.with(arch: a) : scope).coords(ver)
    }
  end

  # The installations one install needs: its dependencies at the
  # versions it was built against, each at the coordinates it would be
  # found at from this install's own scope, plus the cross compiler a
  # target install is built by. A dependency whose version cannot be
  # known -- no record, two present -- keeps every version present:
  # --autoremove must never take the one that was meant. So each is
  # [name, versions, coordinates], and any of the versions will do.
  #
  # What the install says that it was built against is among them where
  # today's recipe has no use for it too: this one was built with it. But
  # for a name that is no package any more, of which nobody can say where
  # it would be.
  def needs_of(registry, world, inst, scope)

    pkg = inst.pkg
    sc = pkg.scope_at(inst, scope)
    versions, ambiguous = deps_of_install(registry, world, pkg, inst, scope)

    if !pkg.metapackage?
      versions = inst.against.select { |n, _| registry.get(n) }
                             .merge(versions)
    end

    wanted = versions.map { |n, v|
      vers = ambiguous.include?(n) ? world.of(n).map(&:ver).uniq : [v]
      dep = registry.get(n)
      [n, vers, vers.flat_map { |dv|
        coords_of_install_for(dep, dv, sc)
      }.uniq]
    }

    if pkg.target? && (cc = registry.get(sc.arch.cross_cc_pkg))
      v = cc.at(sc).default_ver
      wanted << [cc.name, [v], coords_of_install_for(cc, v, sc)]
    end

    return wanted
  end

  # Every installation, and what each one needs among them: the graph
  # --autoremove walks and the listing counts. Built from the records
  # once per question, since a question about one root is a question
  # about every install it can reach.
  def install_graph(registry, world, scope)

    installs = world.claimed
    by_key = installs.group_by { |i| [i.pkgname, i.ver] }
    needs = {}
    missing = {}

    for i in installs do
      found = []
      gone = []

      for n, vers, coords in needs_of(registry, world, i, scope) do
        here = vers.flat_map { |v| by_key[[n, v]] || [] }
                   .select { |d| coords.include?(d.coords) }
        found.concat(here)
        gone.concat(vers.map { |v| [n, v] }) if here.empty?
      end

      needs[i] = found
      missing[i] = gone
    end

    return [installs, needs, missing]
  end

  # What `roots` hold: everything they need, transitively, roots
  # included. The set --autoremove keeps is what the manual installs
  # hold; what a stack's compiler or a QEMU holds is this for one.
  def held_by(roots, needs)
    held = roots.to_set
    queue = roots.to_a
    while (i = queue.shift)
      for d in needs[i] do
        queue << d if held.add?(d)
      end
    end
    return held
  end

  # Installations that cannot be used, and what they are waiting for.
  #
  # A package can be complete, current, and still unusable: something
  # it was built against is no longer installed. It travels: an
  # install whose dependency cannot be used cannot be used either.
  # Returns {install => [what it is waiting for, as words]}.
  def unusable(installs, needs, missing)

    condemned = missing.select { |_, gone| !gone.empty? }.keys.to_set

    # Every pass condemns at least one more install or is the last,
    # and there are only so many installs: bounded by construction,
    # so no mutant of the guard below can hang the suite.
    installs.length.times do
      grew = false

      for i in installs do
        # mutation: equivalent -- a set holds what it holds
        next if condemned.include?(i)
        next if needs[i].none? { |d| condemned.include?(d) }
        condemned << i
        grew = true
      end

      break if !grew
    end

    # What each is waiting for: what is gone, else what it needs that
    # cannot be used.
    return condemned.to_h { |i|
      gone = missing[i]
      words = if !gone.empty? then gone.map { |n, v| "#{n} #{v}" }
              else needs[i].select { |d| condemned.include?(d) }
                           .map { |d| "#{d.pkgname} #{d.ver}" }.uniq
              end
      [i, words]
    }
  end

  # Every automatically installed installation that nothing kept still
  # needs -- apt's autoremove. Kept: the manual installs, and whatever
  # they need, and whatever that needs; a broken install is kept or
  # taken by the same rule, since what it is worth is not what
  # decides. Dependents go before their dependencies.
  def plan_autoremove(registry, world, scope)

    installs, needs = install_graph(registry, world, scope)
    kept = held_by(installs.select(&:manual), needs)
    removable = installs.reject { |i| kept.include?(i) }

    if removable.empty?
      return Plan.new(actions: [], scope: scope, bound: {},
                      notes: ["Nothing to remove: every automatic " \
                              "install is still needed"])
    end

    ordered = []
    pending = removable.dup
    while !pending.empty?
      free = pending.select { |i|
        pending.none? { |o| needs[o].include?(i) }
      }
      free = [pending.first] if free.empty?    # a cycle: any order will do
      ordered += free
      pending -= free
    end

    return Plan.new(actions: ordered.map { |i| Remove.new(install: i) },
                    scope: scope, bound: {}, notes: [])
  end

  # --- one request ----------------------------------------------------------

  # What `req` comes to, from `world` under `scope`: the plans, in the
  # order they run, and the world they leave. This is main.rb's
  # dispatch made a function: main parses the command line, hands the
  # Request here, prints what comes back and runs the plans; the
  # exhaustive lane hands it a world built in memory and compares the
  # world it returns with the model's. `world` is judged (World#judged)
  # for --rebuild and --check-for-updates, whose answers read the
  # records; the caller judges, since a world built in memory carries
  # its records already. The observations (-l and its kin) change
  # nothing and return the world as it was: what they print is main's.
  def step(registry, world, req, scope)
    if (why = board_refusal(req, scope) || host_packages_refusal(req) ||
              force_refusal(req) || needed_refusal(req))
      return Outcome.refused(world, why)
    end
    case req.mode

    when :install       then step_install(registry, world, req, scope)
    when :default       then step_default(registry, world, req, scope)
    when :upgrade       then step_upgrade(registry, world, req, scope)
    when :rebuild       then step_rebuild(registry, world, req, scope)
    when :uninstall     then step_uninstall(registry, world, req, scope)
    when :mark_manual   then step_mark(registry, world, req, scope, true)
    when :mark_auto     then step_mark(registry, world, req, scope, false)
    when :autoremove    then step_autoremove(registry, world, req, scope)
    when :clean         then step_clean(registry, world, req, scope)
    when :configure     then step_configure(registry, world, req, scope)
    when :check_updates
      rc, lines = check_updates(registry, world, targets_of(req, scope),
                                stack: req.stack, needed: req.needed)
      Outcome.ok(world, notes: lines).with(rc: rc)
    when :list, :installable, :inputs, :layout, :context, :other
      Outcome.ok(world)
    else
      raise ArgumentError, "unknown mode #{req.mode.inspect}"
    end
  end

  # The contributor-only extras --contrib appends to the default set.
  # Skipped silently when not registered: the list is ours.
  CONTRIB_EXTRAS = %w[host_mconf].freeze

  # A name as typed to the registered one: exact, else the one package
  # whose name contains it. [name, note-or-nil], or a Refusal.
  def resolve_name(registry, input)
    full, matches = registry.resolve_name(input)
    return [full, nil] if full == input
    return [full, "Matched '#{input}' -> '#{full}'"] if full
    if matches.empty?
      return Refusal.new(message: "Package not found: #{input}")
    end
    shown = matches.first(3).join(", ")
    suffix = matches.length > 3 ? ", ..." : ""
    return Refusal.new(message: "Ambiguous package name '#{input}' " \
                                "matches: #{shown}#{suffix}")
  end

  # A requested version, against what the package can install. Most
  # packages install one version, their default, and a request for
  # another is taken as written: nothing here knows the answer before
  # the download does. The few that offer a choice declare it in
  # installable_versions, and there a request has to name one of them
  # -- exactly, or by a series that picks one: `host_qemu:6` is
  # 6.2.0. Anything else is refused here, at the door: `host_qemu:6`
  # used to pass as the version "6", build the right compiler out of
  # its series and the whole GTK stack beneath it, and then ask for
  # qemu-6.tar.xz. The version, nil for the default, or a Refusal.
  #
  # `world` is for a request about what is installed, as -u and the marks
  # are: there a version that is installed is one too, offered or not. An
  # old one could not be removed by its name.
  def resolve_version(registry, name, ver, world: nil)
    return nil if ver.nil?
    offered = registry.get(name).installable_versions
    here = world ? world.of(name).map(&:ver).uniq.sort : []
    choices = offered | here
    return ver if offered.empty? || choices.include?(ver)
    hits = choices.select { |v| v.to_s.start_with?("#{ver}.") }
    return hits.first if hits.length == 1

    why = "#{name}:#{ver} is not a version #{name} can install"
    if world
      why += ", nor one that is installed\nInstalled: " +
             (here.empty? ? "none" : here.join(", "))
    end
    return Refusal.new(message: "#{why}\nAvailable: #{offered.join(", ")}")
  end

  # [name, ver] as typed to [registered name, version], with the note
  # a short name earns; or a Refusal. `world`: resolve_version.
  def resolve_target(registry, name, ver, world: nil)
    full = resolve_name(registry, name)
    return full if full.is_a?(Refusal)
    full, note = full
    v = if ver == :all then :all
        else resolve_version(registry, full, ver, world: world)
        end
    return v if v.is_a?(Refusal)
    return [full, v, note]
  end

  # ALL, expanded under `scope`: every installable package that is
  # not a cross compiler and not of the host world -- Tilck's packages
  # and the host tools they need. Per scope, since what is installable
  # depends on the arch and the board. Compilers are reached by -S, or
  # as the dependencies they are. The host world -- our own compiler,
  # the QEMU built with it, and everything only they need -- is
  # reached by --with-host-packages, which adds the world's ROOTS at
  # their default versions and lets resolution bring the rest: one
  # QEMU, the one compiler it is built by (validate_versions holds the
  # configured default to it), one of everything underneath. Never
  # every version of every stack: that is hours of building for a
  # question nobody asked, and `-s host_qemu:ALL` is there for whoever
  # does ask.
  def expand_all(registry, targets, scope, host_packages: false)
    world = registry.host_world_names
    return targets.flat_map { |name, ver|
      next [[name, ver]] if name != :all
      own = registry.all_packages
                    .reject(&:is_compiler)
                    .reject { |p| world.include?(p.name) }
                    .reject { |p| p.at(scope).get_installable_list.empty? }
      roots = host_packages ? registry.host_world_roots : []
      roots = roots.reject { |p| p.at(scope).get_installable_list.empty? }
      own.map { |p| [p.name, ver] } + roots.map { |p| [p.name, nil] }
    }
  end

  # -a is a SCOPE for the modes that build, a FILTER for -u and the
  # marks: what the selector is handed for the latter, as words. The
  # arch by name: an Architecture answers `== "ALL"` with true, which
  # made every -a <arch> read as -a ALL.
  def arch_word(req) = req.every_arch? ? "ALL" : req.arch&.name
  def board_word(req) = req.every_board? ? "ALL" : req.board

  # -b, read at the door for every mode: a board belongs to one arch,
  # so a name is refused with -a ALL, and refused for an arch that
  # does not have it -- before anything is planned, filtered or read.
  # Why, or nil.
  def board_refusal(req, scope)
    return nil if !req.board.is_a?(String)
    return "-b #{req.board} names one arch's board: with -a ALL, " \
           "use -b ALL" if req.every_arch?
    a = req.arch || scope.arch
    return nil if a.all_boards.include?(req.board)
    return "Unknown board #{req.board} for #{a.name}"
  end

  # The modes in which -f says something: build again what is there, take
  # the compilers too. In any other it would be ignored, and --rebuild -f
  # reads as if everything were to be built again.
  FORCED = %i[install uninstall mark_manual mark_auto].freeze

  def force_refusal(req)
    return nil if !req.force || FORCED.include?(req.mode)
    if req.mode == :rebuild
      return "-f means nothing with --rebuild, which builds again what is " \
             "stale or not whole. To build a package again whatever its " \
             "state: -s <pkg> -f"
    end
    return "-f means nothing in this mode: it is for -s, -u, " \
           "--mark-manual and --mark-auto"
  end

  # The modes that --needed-by-tilck narrows: the check, what decides its
  # answer, and the two remedies. In any other it would be ignored.
  NARROWED = %i[check_updates inputs rebuild upgrade].freeze

  def needed_refusal(req)
    return nil if !req.needed || NARROWED.include?(req.mode)
    return "--needed-by-tilck is for --check-for-updates, --list-inputs, " \
           "--rebuild and --upgrade"
  end

  # --with-host-packages widens ALL and nothing else: given with a
  # name, it would either be ignored or mean something unsaid.
  def host_packages_refusal(req)
    return nil if !req.host_packages
    return nil if req.targets.any? { |n, _| n == :all }
    return "--with-host-packages applies to ALL: -s ALL, -u ALL, " \
           "--mark-manual ALL, --mark-auto ALL"
  end

  def cc_word(req)
    return "ALL" if req.cc == :all
    return req.cc.is_a?(Version) ? req.cc.to_s : req.cc
  end

  # `-s`: once per arch (-a ALL threads the world through, an arch that
  # cannot build a root is skipped and said), each arch planned from
  # the world the one before it leaves. -b ALL is once per board of
  # each arch, the same way; a named board is the board the arch is
  # built for.
  def step_install(registry, world, req, scope)

    every = req.every_arch? || req.every_board?
    archs = req.every_arch? ? ALL_ARCHS.values : [req.arch || scope.arch]
    acts = []

    targets = archs.flat_map { |a|
      (req.every_board? ? a.all_boards : [req.board]).map { |b| [a, b] }

    }

    for target, board in targets do
      sc = scope.with(arch: target, board: board)
      notes = []
      label = every ? target : nil
      blabel = req.every_board? ? board : nil

      # ALL expanded inside the arch's scope, so that what is
      # installable is read for the right arch; X:ALL to every
      # version X can install, or its default when it declares none.
      requested = []
      for name, ver in expand_all(registry, req.targets, sc,
                                  host_packages: req.host_packages) do
        t = resolve_target(registry, name, ver)
        return Outcome.refused(world, t.message, acts: acts) \
          if t.is_a?(Refusal)
        full, v, note = t
        notes << note if note
        vs = v == :all ? registry.get(full).installable_versions : [v]
        (vs.empty? ? [nil] : vs).each { |x| requested << [full, x] }
      end

      # Arch AND board support for each requested package, here,
      # before -f has removed anything: the board used to be checked
      # inside the install, after -f had removed the old one, and `-s ub -f`
      # on the wrong board deleted the install and then refused to
      # rebuild it.
      skipped = false
      for name, _ in requested do
        where = unsupported_reason(registry, registry.get(name), sc)
        next if where.nil?
        if every
          notes << "Skipping #{name}: not supported on #{where}"
          skipped = true
          break
        end
        return Outcome.refused(world, "Package #{name} is not supported " \
                                      "for #{where}", acts: acts)
      end

      if skipped
        acts << Act.make(nil, arch: label, board: blabel, notes: notes)
        next
      end

      # A package named at several versions is installed once per
      # version, in rounds, each planned from the world the one
      # before it leaves.
      rounds = rounds_of(requested)
      rounds.each_with_index { |round, i|
        if rounds.length > 1
          notes << "Round #{i + 1} of #{rounds.length}: " +
                   round.map { |n, v| v ? "#{n}:#{v}" : n }.join(" ")
        end
        plan = plan_install(registry, world, round, sc, force: req.force)
        return Outcome.refused(world, plan.message, acts: acts) \
          if plan.is_a?(Refusal)

        acts << Act.make(plan, roots: round.map(&:first), arch: label,
                         board: blabel, notes: notes)
        notes = []
        world = plan.apply(registry, world) if !req.dry
      }
    end

    return Outcome.ok(world, acts: acts)
  end

  # The rounds of a request: a package named more than once -- twice
  # by version, or through X:ALL -- goes once per version, the first
  # round taking every package's first version, the next the second
  # ones, and so on. One plan cannot hold two versions of a package:
  # each pins its own dependencies (a QEMU its compiler), and two
  # pins of one dependency are a conflict -- `-s host_qemu:6.2.0
  # host_qemu:7.2.0` planned once, into one stack, with one QEMU.
  def rounds_of(targets)
    rounds = []
    for t in targets do
      r = rounds.find { |x| x.none? { |n, _| n == t.first } }
      r ? r << t : rounds << [t]
    end
    return rounds
  end

  # No mode at all: the Tilck stack of this target -- the meta-package
  # whose dependencies are the default set -- and every installed
  # package whose version was bumped. The default set (and what
  # --contrib adds to it) is claimed -- being a default is being
  # wanted -- so one of them already here as a dependency becomes the
  # user's; the upgrades beside it are upgrades, and inherit the mark
  # of what they replace.
  def step_default(registry, world, req, scope)

    # -a <arch> and -b <board> name the target whose stack this is;
    # ALL on either is the shell's target, as the model reads it.
    scope = scope.with(
      arch: req.arch.is_a?(Architecture) ? req.arch : scope.arch,
      board: req.board.is_a?(String) ? req.board : nil
    )

    defaults = registry.tilck_stacks.select { |m| m.at(scope).supported? }
    upgrades = upgradable(registry, world, scope)
    notes = []
    if defaults.empty?
      notes << "No Tilck stack is defined for #{scope.arch.name}/" \
               "#{scope.board_of(scope.arch)}: nothing to install " \
               "by default"
    end

    all = (defaults + upgrades).uniq(&:name)
    if req.contrib
      for name in CONTRIB_EXTRAS do
        pkg = registry.get(name)
        all << pkg if pkg && all.none? { |p| p.name == name }
      end
    end

    upgrades = upgrades.map(&:name)
    claimed = all.map(&:name) - (upgrades - defaults.map(&:name))
    plan = plan_install(registry, world, all.map { |p| [p.name, nil] },
                        scope, claimed: claimed, upgrades: upgrades)
    return Outcome.refused(world, plan.message, notes: notes) \
      if plan.is_a?(Refusal)

    act = Act.make(plan, roots: all.map(&:name), upgrades: upgrades)
    world = plan.apply(registry, world) if !req.dry
    return Outcome.ok(world, acts: [act], notes: notes)
  end

  # `--upgrade`: once per target that has something behind, each planned
  # from the world the one before it leaves, in a dry run too, so that a
  # host tool two of them need is said once.
  def step_upgrade(registry, world, req, scope)
    targets = targets_of(req, scope)
    acts = []
    after = world
    for t in targets do
      plan = plan_upgrade(registry, after, t, needed: req.needed)
      return Outcome.refused(req.dry ? world : after, plan.message,
                             acts: acts) if plan.is_a?(Refusal)
      next if plan.empty?
      names = plan.builds.map(&:name)
      label = targets.length > 1 ? { arch: t.arch, board: t.board } : {}
      acts << Act.make(plan, roots: names, upgrades: names, **label)
      after = plan.apply(registry, after)
    end
    where = targets.map(&:target).join(", ")
    where += " that a build of Tilck uses" if req.needed
    notes = acts.empty? ? ["All packages installed for #{where} are up to " \
                           "date"] : []
    return Outcome.ok(req.dry ? world : after, acts: acts, notes: notes)
  end

  def step_rebuild(registry, world, req, scope)
    plan = plan_rebuild(registry, world, targets_of(req, scope),
                        stack: req.stack, needed: req.needed)
    return Outcome.refused(world, plan.message) if plan.is_a?(Refusal)
    world = plan.apply(registry, world) if !req.dry
    return Outcome.ok(world, acts: [Act.make(plan)])
  end

  # `-u`, one target at a time, each from the world the one before
  # leaves. ALL is a keyword; a name no package has but the scan found
  # -- left behind by a rename -- is removable by that name, as -l
  # lists it; anything else resolves, and all of it before anything goes.
  #
  # If installs that stay were built against what goes, all the targets
  # taken together, that is not done by itself: the outcome has them
  # (Outcome#breaks), and exit code 1. Whoever can ask the user does, and
  # comes back with the answer in the request:
  #
  #   :rebuild  they are built again first, without what goes;
  #   :remove   they go too, with all that was built against them in turn,
  #             those first: a run that is stopped has broken nothing;
  #   :nothing  nothing is done.
  #
  # With -f it is done, and with -d nothing is, and both say the same.
  def step_uninstall(registry, world, req, scope)
    acts = []
    after = world
    for name, ver in req.targets do
      if name == :all
        n, v = "ALL", ver
      elsif world.orphans.any? { |o| o.pkgname == name }
        n, v = name, ver
      else
        t = resolve_target(registry, name, ver, world: world)
        return Outcome.refused(world, t.message) if t.is_a?(Refusal)
        n, v, note = t
        acts << Act.make(nil, notes: [note]) if note
      end
      plan = plan_uninstall(registry, after, n, scope,
                            ver: v == :all ? "ALL" : v,
                            compiler: cc_word(req), arch: arch_word(req),
                            board: board_word(req), force: req.force,
                            host_packages: req.host_packages)
      acts << Act.make(plan)
      after = plan.apply(registry, after)
    end

    gone = acts.filter_map(&:plan).flat_map(&:removes).map(&:install)
    breaks = breaks_of(registry, world, gone, scope, again: !req.force)
    return Outcome.ok(world, acts: acts, breaks: breaks) if req.dry
    return Outcome.ok(after, acts: acts, breaks: breaks) \
      if breaks.nil? || req.force

    if req.answer == :nothing
      return Outcome.ok(world, notes: ["Nothing was removed"],
                        breaks: breaks).with(rc: 1)
    end
    first = answered(registry, breaks, req.answer, scope)
    return Outcome.refused(world, "Nothing was removed", breaks: breaks) \
      if first.nil?
    return Outcome.ok(first.apply(registry, after),
                      acts: [Act.make(first), *acts], breaks: breaks)
  end

  # What the answer to the question of -u does before the removal, or nil if
  # there is to be none.
  def answered(registry, breaks, answer, scope)
    actions = case answer
      when :rebuild then breaks.again
      when :remove
        dependencies_first(registry, breaks.installs.map { |i| [i.pkg, i] },
                           scope)
          .reverse.map { |_, i| Remove.new(install: i) }
      end
    return actions && Plan.new(actions: actions, scope: scope, bound: {},
                               notes: [])
  end

  # --mark-manual / --mark-auto: the same selection as -u, re-marked.
  def step_mark(registry, world, req, scope, manual)
    acts = []
    after = world
    for name, ver in req.targets do
      if name == :all
        n, v = "ALL", ver
      else
        t = resolve_target(registry, name, ver, world: world)
        return Outcome.refused(world, t.message) if t.is_a?(Refusal)
        n, v, note = t
        acts << Act.make(nil, notes: [note]) if note
      end
      plan = plan_mark(registry, after, n, manual, scope,
                       ver: v == :all ? "ALL" : v,
                       compiler: cc_word(req), arch: arch_word(req),
                       board: board_word(req), force: req.force,
                       host_packages: req.host_packages)
      acts << Act.make(plan)
      after = plan.apply(registry, after)
    end
    return Outcome.ok(req.dry ? world : after, acts: acts)
  end

  def step_autoremove(registry, world, req, scope)
    plan = plan_autoremove(registry, world, scope)
    world = plan.apply(registry, world) if !req.dry
    return Outcome.ok(world, acts: [Act.make(plan)])
  end

  # --clean keeps the cross compilers: `-u ALL -f -a ALL -c ALL` is the
  # line that takes them.
  def step_clean(registry, world, req, scope)
    plan = plan_clean(registry, world, scope)
    world = plan.apply(registry, world) if !req.dry
    return Outcome.ok(world, acts: [Act.make(plan)])
  end

  # -C: nothing to plan -- the package's own configuration tool runs,
  # and main runs it -- but the same refusals at the door as
  # everywhere else, and a dry run that says what it would do.
  def step_configure(registry, world, req, scope)
    name, ver = req.targets.first
    t = resolve_target(registry, name, ver)
    return Outcome.refused(world, t.message) if t.is_a?(Refusal)
    full, v, note = t
    return Outcome.refused(world, "-C #{full}:ALL: name one version") \
      if v == :all
    pkg = registry.get(full)
    if !pkg.configurable?
      return Outcome.refused(world, "Package #{pkg.name} does not support " \
                                    "reconfiguration", notes: [note].compact)
    end
    notes = [note].compact
    if req.dry
      notes << "Dry run (-d): would reconfigure #{pkg.name} " \
               "#{v || pkg.at(scope).default_ver}, rewriting its build " \
               "configuration"
    end
    return Outcome.ok(world, acts: [Act.make(nil, roots: [full, v])],
                      notes: notes)
  end
end
