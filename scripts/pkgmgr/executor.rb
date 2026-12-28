# SPDX-License-Identifier: BSD-2-Clause
#
# THE EXECUTOR: the one thing that changes the tree.
#
# It runs a Plan (plan.rb), action by action, in order: removals,
# re-marks, builds. Everything imperative about installing lives here
# -- the build itself, the records written beside it, the sysroot
# recomposed after it, the portability audit -- and nothing here
# decides anything: what to build and where was settled by the
# planner, and a Build carries every version it needs. A dry run is a
# plan that is printed and never handed to this.
#
# Each build is made by the package BOUND to the plan's scope, to the
# world as it stands when the build starts (the previous build may
# have installed what this one links), and to the versions the
# request bound. Nothing it reads comes from a block open somewhere
# up the stack.
#
#

require_relative 'base_env'
require_relative 'build_env'
require_relative 'plan'
require_relative 'recipe'
require_relative 'stack_manifest'
require_relative 'stops'
require_relative 'sysroot'
# InstallRecord is package.rb's, loaded by the time anything here
# runs.

module Executor

  # What is raised for whoever runs this to read: by a recipe that cannot
  # find a dependency, two packages that disagree, the system that is out
  # of space. Anything else is a bug of ours, and ends in its traceback.
  FAILURES = [RuntimeError, SystemCallError, Recipe::Error,
              BuildEnv::ConflictError, Sysroot::ConflictError].freeze

  module_function

  # Run every action, up to the first that fails. Returns whether all went
  # through; what did not has been said.
  def run(registry, plan)

    # A tree from before the records catches up BEFORE the actions: a
    # re-mark rewrites an install's record from what it holds, and a
    # legacy pair holds no name to keep. And so does one where a run was
    # killed.
    ok = attempt("bring the toolchain up to date") {
      write_missing_records(registry)
      sweep_the_garbage
      mend_the_sysroots
    }

    for removals, actions in plan.actions.chunk { |a| a.is_a?(Remove) } do
      break if !ok
      ok = if removals then remove_all(registry, actions)
           else actions.all? { |a| act(registry, a) }
           end
    end

    return attempt("write the manifests of the stacks") {
      write_missing_manifests(registry)
    } && ok
  end

  #
  # REMOVALS, AND THE SYSROOTS WITHOUT WHAT IS GONE. A sysroot is a view over
  # what is installed, so a removal invalidates it exactly as an install does
  # -- every stack, since a stale symlink is the failure mode hardest to
  # notice. They are composed once, when the removals are done and before
  # anything is built against them, and whatever the end was: what is gone is
  # in no sysroot either.
  #
  # A stop waits for all of that, so it leaves nothing half done: it is heard
  # after the removal that it comes in and after the sysroots, which take most
  # of the time, and that is a few seconds. The removals that are left are not
  # begun. Before the first is, while a stop still ends the run, nobody is
  # building any of them any more (forget_the_kept).
  #
  def remove_all(registry, removals)
    return false if !removals.all? { |a|
      attempt("remove: #{a.install.pkgname}") { forget_the_kept(a.install) }
    }
    return Stops.later { |stop|
      ok = removals.all? { |a| !stop.came? && act(registry, a) }
      recompose_after_removals && ok
    }
  end

  def act(registry, a)
    case a
    when Build
      attempt("install: #{a.name}") { build(registry, a) }
    when Replace
      attempt("rebuild: #{a.install.pkgname}") { replace(registry, a) }
    when Remove
      attempt("remove: #{a.install.pkgname}") { remove(a) }
    when Mark
      attempt("mark: #{a.install.pkgname}") { mark(a) }
    else raise ArgumentError, "unknown action #{a.inspect}"
    end
  end

  def recompose_after_removals
    return attempt("compose the sysroots") { recompose_all }
  end

  #
  # THE ONE PLACE WHERE A FAILURE IS CAUGHT AND SAID, whatever the command
  # line was. The block has failed when it raises one of FAILURES, which
  # says why, or when it answers false, having said why itself. What it had
  # changed is back by then, if it is to be: that is done on the way here
  # (undoing). Returns whether it went through.
  #
  def attempt(what)
    begin
      return true if yield != false
    rescue *FAILURES => e
      error e.message
    end
    error "Could not #{what}"
    return false
  end

  # What an install is, beside it (InstallRecord): identity as
  # written, the marks, the host that wrote it, the stack it belongs
  # to, and what it was built against.
  def write_install_record(pkg, inst, default_install:, manual:, against:)
    stack = pkg.stack_of_install(inst) ||
            (pkg.target? ? inst.coords&.stack_id&.ver : nil)
    InstallRecord.write(inst.path, name: pkg.name, ver: inst.ver,
                        coords: inst.coords, default_install: default_install,
                        manual: manual, host: pkgmgr.env_scope.host,
                        stack: stack && Coords.stack_name(stack),
                        against: against)
  end

  # An install from before .install gets one, from what its legacy
  # pair says and what the scan derived from its path -- the host
  # left unsaid, since nobody wrote it down -- and a .build_inputs of
  # an older spelling is rewritten in the current one, its digests as
  # they are, and given the sources it was built from where the cache
  # can still say (sources_now). Once per run, before the actions, so
  # that a tree from before the records catches up the first time
  # anything is written to it and never needs telling. A tree that is
  # not there has nothing to catch up on: the first install makes it.
  def write_missing_records(registry)
    return if !TC.directory?
    seen = {}
    sourced = 0
    for pkg in registry.all_packages do
      for inst in pkgmgr.world.of(pkg.name) do
        next if inst.path.nil? || inst.broken
        if !InstallRecord.current?(inst.path)
          stack = pkg.stack_of_install(inst) ||
                  (pkg.target? ? inst.coords&.stack_id&.ver : nil)
          InstallRecord.write(inst.path, name: pkg.name, ver: inst.ver,
                              coords: inst.coords,
                              default_install: inst.default_install,
                              manual: inst.manual, host: nil,
                              stack: stack && Coords.stack_name(stack),
                              against: InstallRecord.against(inst.path))
        end
        BuildInputs.rewrite_in_place(inst.path)
        sourced += 1 if add_missing_sources(pkg, inst.path, inst.ver, seen)
      end
    end

    # ...and the installs the world does not claim: another env of
    # this host, where a distro move stranded them (exactly the ones
    # a record is FOR), or a package this registry no longer has.
    # What the record says of them is what the path and the legacy
    # pair say; the package's name is the directory's, which for a
    # host package is the name less its host_ prefix -- the one fact
    # a path cannot give back, so it is written as the directory says
    # and the registry's word is preferred when it has one.
    machines = Dir.children(TC).select { |m|
      !NON_INSTALL_DIRS.include?(m) && (TC / m).directory?
    }
    by_dir = registry.all_packages.to_h { |p| [p.pkg_dirname, p] }
    for m in machines do
      Dir.glob("#{TC / m}/*/*/pkgs/*/*/").each { |d|
        dir = Pathname(d)
        next if InstallRecord.current?(dir)
        next if !(dir / InstallRecord::LEGACY_ORIGIN).file? &&
                !(dir / InstallRecord::LEGACY_DEPS).file?
        coords = Coords.new(*dir.relative_path_from(TC).to_s.split("/")[0, 3])
        ver = SafeVer(dir.basename.to_s)
        next if ver.nil?
        pkg = by_dir[dir.parent.basename.to_s]
        # The stack is the coordinate's third level where that names
        # one of OURS: a :stack package's, or a target's. A :compiler
        # tier install carries the host's compiler there, which is no
        # stack of ours, and a package the registry does not know is
        # not guessed about.
        ours = pkg && (pkg.target? || pkg.host_tier == :stack)
        name = pkg ? pkg.name : dir.parent.basename.to_s
        InstallRecord.write(dir, name: name, ver: ver, coords: coords,
                            default_install:
                              InstallRecord.default_install?(dir),
                            manual: InstallRecord.manual?(dir), host: nil,
                            stack: ours && coords.stack_id ? coords.stack : nil,
                            against: InstallRecord.against(dir))
        BuildInputs.rewrite_in_place(dir)
        sourced += 1 if pkg && add_missing_sources(pkg, dir, ver, seen)
      }
    end
    info "Recorded the sources of #{sourced} installation(s)" if sourced > 0
  end

  # The record in `dir` given its sources, if it lacks them. The cache is
  # looked at only then: a look is the digest of a whole file, and one of
  # every file that the installs were built from took longer than many
  # builds, at each run.
  def add_missing_sources(pkg, dir, ver, seen)
    return BuildInputs.add_sources(dir) { sources_now(pkg, ver, seen) }
  end

  # The sources of an install from before they were recorded, as the
  # cache holds them now: a file that is what its pin names is taken
  # to be the one the install was built from -- the only file this
  # cache has ever kept under that name, which is what the cache
  # assumes of every file in it -- and is recorded in the cache's own
  # table on the way (Cache.vouch). A file that is missing, unpinned
  # or not what the pin names is left unsaid, and the record is
  # judged without it. `seen` remembers each file's verdict across
  # installs: a hundred installs share a few dozen files.
  def sources_now(pkg, ver, seen)
    return {} if pkg.source.nil?
    return pkg.source.cache_files(ver).to_h { |n|
      pin = pkg.source.pin(n)
      next [n, nil] if pin.nil? || !(TC_CACHE / n).file?
      ok = seen.fetch(n) {
        seen[n] = Cache.vouch(n, pin, kind: pin.kind).state == :ok
      }
      [n, ok ? pin : nil]
    }.compact
  end

  # A stack from before manifests gets one, derived the way the code
  # used to guess: from the compiler install whose version it names,
  # wherever that install is now. Once per run, after the actions,
  # so that a tree from before the record catches up the first time
  # anything is written to it and never needs telling.
  def write_missing_manifests(registry)
    scope = pkgmgr.env_scope
    for pkg in registry.all_packages do
      for inst in pkgmgr.world.of(pkg.name) do
        next if inst.broken
        bound = pkg.at(scope, world: pkgmgr.world)
        pairs = bound.stacks_defined(inst.ver,
                                     InstallRecord.against(inst.path),
                                     compiler_at: inst.coords)
        for c, m in pairs do
          next if !c.root.directory? || StackManifest.read(c)
          StackManifest.write(c, m)
        end
      end
    end

    # A host stack whose compiler the world no longer sees -- the
    # distro env moved, and the compiler is under the old one -- is
    # exactly the stack that needs its manifest most. Its compiler is
    # looked for under every env of this host, by the version the
    # stack names, and recorded where it is found.
    gcc = pkgmgr.stack_compiler
    return if gcc.nil?
    bound = gcc.at(scope, world: pkgmgr.world)
    for id in pkgmgr.host_stacks(host: scope.host) do
      stack = pkgmgr.stack_coords(id, host: scope.host)
      next if StackManifest.read(stack)
      at = compiler_anywhere(bound, id.ver, scope.host)
      next if at.nil?
      dir = bound.pkg_dir_at(at) / bound.ver_dirname(id.ver)
      for c, m in bound.stacks_defined(id.ver, InstallRecord.against(dir),
                                       compiler_at: at) do
        StackManifest.write(c, m) if !StackManifest.read(c)
      end
    end
  end

  # The coordinates under `host`'s machine, whatever the env, holding
  # a complete install of `pkg` at `ver`; nil when none does.
  def compiler_anywhere(pkg, ver, host)
    for env in Dir.children(TC / host.machine).sort do
      c = Coords.new(host.machine, env, nil)
      dir = pkg.pkg_dir_at(c) / pkg.ver_dirname(ver)
      return c if pkg.whole?(dir, ver)
    end
    return nil
  end

  # The sysroot of every stack, as its installs are now. The ones that
  # are right already, which is all but one after most removals, are not
  # touched (Sysroot.compose).
  def recompose_all = pkgmgr.host_stacks.each { |id| recompose(id) }

  # The sysroot of one stack. The one there was comes back if this does
  # not come to its end.
  def recompose(id)
    return holding_the_sysroot(id) {
      undoing { |undo|
        pkgmgr.compose_stack_sysroot(id) { |old| undo.keep(old) }
        true
      }
    }
  end

  # The sysroots that a killed run left behind, composed. Nothing works in a
  # stack that has none, a program of it can miss a library that one has a
  # link for, and no question about the installs would say so: they are all
  # there, or gone as they should be.
  def mend_the_sysroots
    for id in pkgmgr.host_stacks.select(&:plain?) do
      recompose(id) if pkgmgr.sysroot_left_behind?(id)
    end
  end

  #
  # THE SYSROOT OF A STACK IS ONE PROCESS'S AT A TIME, from what is read of
  # the tree to compose it until the install it was composed for is
  # accepted, or taken back out and the old one is there again. Else two
  # package managers that install into one stack would each compose what it
  # had seen before the other: the last one would leave out an install that
  # is there, or put back a sysroot from before it. So the world is read
  # again by whoever gets here.
  #
  # A lock of its own beside the one of the build (Lock), and taken after
  # it: whoever holds this one waits for no build. What is set aside of the
  # sysroot is then of nobody who still runs, and goes.
  #
  def holding_the_sysroot(stack, &block)
    at = pkgmgr.stack_coords(stack)
    return Lock.held(Cache.locks_dir, "sysroot-#{at.to_s.tr("/", "-")}",
                     what: "the sysroot of #{at}") {
      discard(Undo.aside_of(pkgmgr.stack_sysroot(stack)))
      pkgmgr.installs_changed!
      block.call
    }
  end

  # --- the actions ----------------------------------------------------------

  # An install rebuilt where it is: a build that is not skipped because
  # there is one already. The old one goes aside first, as anything does
  # that a build writes over, so that the build sees no install; and it is
  # back if the new one is not accepted, whatever stopped it.
  def replace(registry, action)
    return build(registry, action.build, again: true)
  end

  # One installation gone.
  def remove(action)
    take_out(action.install.path)
    pkgmgr.installs_changed!
    return true
  end

  # What a killed build had set aside of an install that is to be removed
  # goes too: it would be back when a later build of the same fails, and the
  # user has removed it. Where there is any the build is held, as ever
  # (settle): it can be of a package manager that still builds it, and then
  # is not there any more when that is done.
  def forget_the_kept(inst)
    aside = Undo.aside_of(inst.path)
    return if !aside.exist?
    return discard(aside) if inst.pkg.nil?
    inst.pkg.holding_the_build(inst.ver) { discard(aside) }
  end

  # Where a removal deletes, under staging.
  GARBAGE = "removed"

  #
  # What is at `path` gone, whole and at once, and the empty parents it
  # leaves (the package's directory, the arch's) with it, so that stale
  # empty trees do not confuse the listing.
  #
  # It is renamed out to staging, and deleted there, which for a GCC takes
  # seconds. A run that was killed while it deleted an install in its place
  # left the part that it had not come to, the records and the files that
  # say that an install is complete among it: 8 files of 24 read as
  # installed, and up to date. Now it leaves garbage, which is no install,
  # and the next run that writes deletes it (sweep_the_garbage).
  #
  # Where the toolchain came with the image of a container, a directory of
  # the image cannot be renamed (EXDEV, from overlayfs): that one is still
  # deleted in its place, what says that it is whole first of all.
  #
  # One removal at a time, whoever's: one would otherwise find what another
  # is deleting in its way.
  #
  def take_out(path)

    refuse_outside(path, TC)

    Lock.held(Cache.locks_dir, GARBAGE, what: "a removal") {
      if path.exist?
        out = TC_STAGING / GARBAGE / path.relative_path_from(TC)
        remove_tree(out)
        FileUtils.mkdir_p(out.dirname)
        begin
          File.rename(path, out)
        rescue Errno::EXDEV
          Whole.unsay(path)
          remove_tree(path)
        end
      end
      remove_empty_parents(path, TC)
      discard(TC_STAGING / GARBAGE)
    }
  end

  # What is at `from` is at `to`, where there is nothing. Where it cannot be
  # renamed (EXDEV, see take_out) it is copied, and then deleted. A run that
  # is killed meanwhile leaves two, and one of them is whole: the first says
  # so until all of it is copied, and never again after that.
  def move(from, to)
    FileUtils.mkdir_p(to.dirname)
    File.rename(from, to)
  rescue Errno::EXDEV
    FileUtils.copy_entry(from, to, true)
    Whole.unsay(from)
    remove_tree(from)
  end

  # What a removal that was killed has left to delete.
  def sweep_the_garbage
    return if !(TC_STAGING / GARBAGE).exist?
    Lock.held(Cache.locks_dir, GARBAGE, what: "a removal") {
      discard(TC_STAGING / GARBAGE)
    }
  end

  # What is at `path` under staging deleted, since it is nobody's any
  # more, and the empty directories above it. What cannot be deleted is in
  # nobody's way there: it is said, and is no reason to stop.
  def discard(path)
    refuse_outside(path, TC_STAGING)
    begin
      remove_tree(path)
    rescue SystemCallError => e
      warning "Could not delete all of #{path}: #{e.message}"
    end
    remove_empty_parents(path, TC_STAGING)
  end

  # Nothing is removed that is not under the toolchain, or under staging
  # where that is meant. An install whose path is elsewhere is a bug of
  # ours (a Coords built wrong, a test's tree), and refused before
  # anything is touched.
  def refuse_outside(path, root)
    return if path.to_s.start_with?("#{root}/")
    raise "INTERNAL ERROR (a bug in the package manager): refusing to " \
          "remove #{path}, which is not under the toolchain #{root}"
  end

  # The one loop in the package manager whose end is set by the filesystem
  # rather than by a value: for a path that is not under `root` it would
  # stop at / -- and take every empty directory on the way.
  def remove_empty_parents(path, root)
    parent = path.parent
    while parent != root && parent.directory? && Dir.empty?(parent)
      Dir.rmdir(parent)
      parent = parent.parent
    end
  end

  # Silent: what a mark is FOR is the caller's to say (a claim, a
  # --mark), and it says it.
  def mark(action)
    i = action.install
    InstallRecord.remark(i.path, i.default_install, action.manual)
    pkgmgr.installs_changed!
    return true
  end

  #
  # AN INSTALL THAT CAN STILL BE REFUSED IS NOT INSTALLED YET, and this is
  # where it is said to be.
  #
  # What refuses a build last has to look at it where it lives: a program
  # has its final paths baked in, and finds its loader and its libraries in
  # a sysroot that is composed with it. So a build is moved into place,
  # looked at there, and taken back out if it is refused; and what was
  # there before comes back.
  #
  # That is the executor's, for whatever stops a build, because it is the
  # one that sees all of what a build changes: the package moves its
  # installs into place, and does not know of the manifest and the sysroot
  # of the stack, nor of the old install; the audit knows of no install but
  # the one it looks at. Each path goes through one Undo before anything
  # else is written there, and there is one place where the Undo is told
  # how it ended.
  #
  # All of it in the environment of a build, the shell's left outside
  # (BaseEnv), and with the build held, checks included: another package
  # manager that waits for the same build finds one that was accepted, or
  # none.
  #
  def build(registry, action, again: false)
    return BaseEnv.enter {
      registry.get(action.name).at(action.scope)
              .holding_the_build(action.ver) { |waited|
        # What was done until now by somebody else is in the tree, and not
        # in the world that was read before.
        pkgmgr.installs_changed!
        again |= settle(registry, action)
        if waited && !again && bound(registry, action).installed?(action.ver)
          info "Installed by another package manager while waiting: skip"
          next true
        end
        undoing { |undo| put_in_place(registry, action, again, undo) }
      }
    }
  end

  #
  # WHAT A KILLED BUILD OF THE SAME HAD SET ASIDE COMES BACK, before anything
  # else of the next one. Where the new install is whole the kill came after
  # it was accepted, and the old one goes. Else the old one takes its place
  # again, from what is no install: the record that held the place, or a new
  # one that nothing had accepted. From here on this build is as any other,
  # and has the old install to put back if it fails too.
  #
  # So of an install there is never more than one that is set aside, and it
  # is not lost: before, the next build deleted it, and if that failed there
  # was neither. Only who holds the build comes here (holding_the_build), and
  # what is set aside of it is then of nobody who still runs.
  #
  # The manifest of a stack goes with its compiler. The sysroot does not
  # come back: it is composed again, with the install that is there now, and
  # no stop comes in between. Returns whether an old install is back.
  #
  def settle(registry, action)

    pkg = bound(registry, action)
    installs = per_install(pkg, action.ver)
    whole = installs.map { |p| !p.find_install(action.ver).nil? }
    places = installs.map { |p| p.install_dir(action.ver) }
    manifests = pkg.stacks_defined(action.ver, action.against)
                   .map { |c, _| StackManifest.path(c) }
    # mutation: equivalent -- a compiler is one install
    accepted = whole.all?
    found = (places.zip(whole) + manifests.map { |m| [m, accepted] })
            .select { |path, _| Undo.aside_of(path).exist? }
    return false if found.empty?

    Stops.later {
      for path, stays in found do
        aside = Undo.aside_of(path)
        if !stays
          info "Back from a build that was killed: #{path}"
          take_out(path)
          move(aside, path)
        end
        discard(aside)               # the old one, or where it was
      end
      pkgmgr.installs_changed!
      stack = pkg.stack_gcc_ver(action.ver)
      recompose(stack) if
        !bound(registry, action).sysroot_fragments(stack).empty?
    }
    return found.any? { |_, stays| !stays }
  end

  # The block's answer, once the tree is what it says: true, and what the
  # block wrote over is dropped; anything else -- false, nil for nothing
  # done, or an exception on its way out -- and it is put back. Whole, too:
  # a stop that comes meanwhile, as the second Ctrl-C of somebody who is in
  # a hurry, is heard after it. `part_of` is the Undo of what this is a part
  # of (Undo#accept).
  def undoing(part_of = nil)
    undo = Undo.new(part_of)
    begin
      done = yield(undo)
      undo.accept if done
    ensure
      Stops.later {
        undo.accepted? ? undo.drop : undo.put_back
        pkgmgr.installs_changed!
      }
    end
    return done != false
  end

  # The package of a build, bound to its plan and to the world as it is.
  def bound(registry, action, world = pkgmgr.world)
    return registry.get(action.name).at(action.scope, world: world,
                                        versions: action.bound)
  end

  # The package once per install that a build of `ver` writes, bound to the
  # arch of each: gnuefi builds for i386, x86_64 AND noarch from one call.
  def per_install(pkg, ver)
    return pkg.install_archs(ver).map { |a|
      sc = a ? pkg.scope.with(arch: a) : pkg.scope
      pkg.at(sc, world: pkg.world, versions: pkg.versions)
    }
  end

  # One build, and everything an install carries beside what was
  # built: the manifest of the stack it defines, if any, the sysroot
  # recomposed when the package contributes to it, how the version was
  # chosen and why it is here, what it was built against (.install), and
  # what it was built from (.build_inputs, every arch the install writes).
  # True once it is installed, false when the build failed or was refused,
  # nil when there was nothing to do.
  def put_in_place(registry, action, again, undo)

    ver = action.ver
    pkg = bound(registry, action)

    # What a build writes over goes aside, all of it: a package that is
    # there for one of its two archs is built for both. A package that is
    # whole is left alone, and says so itself. The place of each is held
    # meanwhile, by a record alone (InstallRecord.hold_place).
    wanted = per_install(pkg, ver)
    places = wanted.map { |p| p.install_dir(ver) }
    if again || !wanted.all? { |p| p.find_install(ver) }
      for p, dir in wanted.zip(places) do
        if dir.exist? && !p.find_install(ver)
          warning "#{p.name}: the install at #{dir} is broken: it is built " \
                  "again"
        end
        old = undo.keep(dir)
        InstallRecord.hold_place(dir, from: old) if old
      end
      pkgmgr.installs_changed!
      pkg = bound(registry, action)
    end

    ok = pkg.install_impl(ver)
    return ok if !ok                # failed, or already installed
    record(pkg, action)

    # The tree changed, whoever wrote it: the package that moved one
    # install there, or one that installs itself whole (gnuefi). Said here,
    # once, for every kind of install, and the world read again. The new
    # install is not whole until it is accepted, and counts as if it were
    # for what accepts it.
    pkgmgr.installs_changed!
    judged = -> { bound(registry, action, pkgmgr.world.counting(places)) }
    pkg = judged.call

    # What changes of the stack for it is put back or dropped right here,
    # while the sysroot is still held.
    judge = -> {
      undoing(undo) { |of_the_stack|
        pkg = judged.call
        next false if !accept(pkg, action, of_the_stack)
        say_it_is_whole(pkg, action)
        true
      }
    }
    stack = pkg.stack_gcc_ver(ver)
    accepted = if pkg.sysroot_fragments(stack).empty? then judge.call
               else holding_the_sysroot(stack, &judge)
               end

    if !accepted
      error "#{pkg.name} #{ver}: built, and refused: it is not installed"
      return false
    end

    info "Installed package #{pkg.name} at version #{ver}"
    return true
  end

  # What an install is and why it is there, right when it is in its place: a
  # run that is killed meanwhile leaves one to build again, as what it is.
  # Before the tree is even read for it, which takes long enough for a kill
  # to fall there.
  #
  # Every install that was written, not just the first: recording only
  # what find_install happened to return left two thirds of gnuefi
  # unverifiable -- and an install with no origin reads as the default,
  # manual, which is right only by chance.
  def record(pkg, action)
    why = { default_install: action.origin == :default,
            manual: action.mark == :manual }
    for p in per_install(pkg, action.ver) do
      write_install_record(p, p.future_install(action.ver, **why),
                           against: action.against, **why)
    end
  end

  # ...and that it is whole, which is the last thing that is written.
  def say_it_is_whole(pkg, action)
    for p in per_install(pkg, action.ver) do
      Whole.say(p, p.find_install(action.ver))
    end
  end

  # All that can refuse an install that is in place, in the order in which
  # each finds what it needs: the package's own checks, the sysroot, what
  # only the sysroot lets the package check, and the portability audit.
  # A new one goes here, and needs nothing else.
  def accept(pkg, action, undo)

    ver = action.ver

    for p in per_install(pkg, ver) do
      if !p.verify_postconditions(p.install_dir(ver), ver)
        error "#{p.name}: the install does not pass its own checks"
        return false
      end
    end

    # The stacks this install defines, if any -- a compiler's -- said
    # where they live, so that nothing has to guess a stack's compiler
    # from its name. Before the sysroot, which asks where the compiler is.
    for c, m in pkg.stacks_defined(ver, action.against) do
      undo.keep(StackManifest.path(c))
      StackManifest.write(c, m)
    end

    # The sysroot is a view over what is installed, so it is stale the
    # moment that changes. Recomposed whenever the package contributes
    # to it -- host_gcc is :distro and still contributes its target
    # runtime -- for the stack this install belongs to, which for
    # host_gcc is its own version rather than the current default.
    #
    # The one there was is kept, and not composed again if it comes to
    # that: it is a view over the versions that the version file names,
    # and after a refused upgrade that would be neither the old one nor
    # the new one.
    stack = pkg.stack_gcc_ver(ver)

    if !pkg.sysroot_fragments(stack).empty?
      pkgmgr.compose_stack_sysroot(stack, world: pkg.world) { |old|
        undo.keep(old)
      }
      # Now that the sysroot includes this package, let it check
      # whatever it could not check before.
      return false if !pkg.post_sysroot_check(stack)
    end

    # Audited on being portable, not on contributing to the sysroot:
    # an application is exactly the thing whose linkage matters most.
    # After any composition, since a package whose paths name the
    # sysroot cannot be inspected until the sysroot is real.
    return pkg.stack_parts.empty? || pkgmgr.audit_portability(pkg, ver)
  end

  #
  # WHAT A BUILD WRITES OVER, KEPT UNTIL IT IS KNOWN HOW THE BUILD ENDS.
  #
  # Each path is given to it before anything else is written there. What is
  # there goes under staging, where nothing looks for installs, at the path
  # that it has in the toolchain; and if nothing is, that is what is
  # remembered. A rename each way: what comes back is the same tree, with
  # its records, and not one like it.
  #
  # The one of a stack's part of a build is `part_of` the build's.
  #
  class Undo

    DIR = "replaced"

    def initialize(part_of = nil)
      @kept = []
      @part_of = part_of
      @accepted = false
    end

    #
    # THE INSTANT FROM WHICH NOTHING IS PUT BACK: what was built is accepted,
    # and stays, whatever comes next. It is one, for an install and for what
    # it changes of its stack. With one for each, a stop between the two took
    # the new install out and left the sysroot that was composed with it.
    #
    def accept
      return @part_of.accept if @part_of
      @accepted = true
    end

    def accepted? = @part_of ? @part_of.accepted? : @accepted

    # Where what is at `path` is while it is kept.
    def self.aside_of(path)
      Executor.refuse_outside(path, TC)
      return TC_STAGING / DIR / path.relative_path_from(TC)
    end

    # There is nothing of this same path aside: what a killed run had left
    # there has been settled (Executor.settle, holding_the_sysroot), and is
    # nothing to write over. What was moved is known to have been: no stop
    # comes between the two. Returns where it is now, or nil when there was
    # nothing.
    def keep(path)
      return Stops.later {
        aside = Undo.aside_of(path) if path.exist?
        Executor.move(path, aside) if aside
        @kept << [path, aside]
        aside
      }
    end

    # Every path as it was: what is there now goes, first.
    def put_back
      for path, aside in @kept.reverse do
        Executor.take_out(path)
        Executor.move(aside, path) if aside
      end
      drop
    end

    # Nothing of this stays under staging, the empty directories included;
    # what another run left there is not ours to take.
    def drop
      for _, aside in @kept do
        Executor.discard(aside) if aside
      end
    end
  end
end
