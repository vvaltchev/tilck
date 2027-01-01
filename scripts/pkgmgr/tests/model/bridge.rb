# SPDX-License-Identifier: BSD-2-Clause
#
# THE BRIDGE: the live package manager, read as the model's terms.
#
# The model speaks in shapes, keys and an invocation; the package
# manager speaks in Package objects, InstallInfos and constants. This
# is the translation, and it goes ONE way -- from the implementation
# to the model -- so that a comparison is between what the tree holds
# and what the contract says it should, never between two views the
# implementation produced itself.
#
# Read-only. It refreshes the package manager's scan and asks each
# package about each of its installs; it changes nothing.
#

require 'find'
require 'set'
require_relative 'model'

module Bridge

  module_function

  # --- registry -------------------------------------------------------------

  # The bridge reads at the environment's scope: what the model's Inv
  # describes, and what a run with no flags resolves to. A lane that
  # builds its own scope (the exhaustive lane, one per context) hands
  # it in.
  def env = pkgmgr.env_scope

  def registry(env = self.env)
    return Model::Registry.new(pkgmgr.all_packages.map { |p|
      shape_of(p, env)
    })
  end

  def shape_of(pkg, env = self.env)

    # A cross compiler is the one host package whose installs carry a
    # target arch. GccPackage keeps it in @target_arch; the fake keeps
    # it in @fake_target_arch. Both are ivars because neither is part
    # of the package's public contract -- only its installs say it.
    ta = pkg.instance_variable_get(:@fake_target_arch) ||
         pkg.instance_variable_get(:@target_arch)

    kind = if !pkg.on_host
      pkg.arch_list.nil? ? :noarch : :target
    elsif ta || pkg.is_compiler
      # Both ways of being one count, as they do for -u ALL: the
      # target metadata GCC's installs carry, or the declaration alone.
      :cross_cc
    elsif pkg.name == "host_gcc"
      :stack_cc
    else
      pkg.host_tier
    end

    ia = pkg.at(env).install_archs(pkg.at(env).default_ver)
    ia = nil if ia == [nil]

    return Model::Shape.new(
      name: pkg.name,
      kind: kind,
      versions: pkg.installable_versions,
      default_ver: pkg.at(env).default_ver,
      deps: pkg.at(env).dep_list.map { |d| [d.name, d.ver] },
      arch_list: arch_names(pkg.arch_list),
      board_list: pkg.board_list,
      default: pkg.marked_default?,
      install_archs: ia&.map(&:name),
      target_arch: ta&.name,
      host_os: pkg.host_os_list,
      host_arch: pkg.host_arch_list,
      world_root: pkg.host_world_root?,
      meta: pkg.metapackage?,
      needed: pkg.on_host && pkg.needed_by_tilck?,
    )
  end

  # arch_list is an Array of Architectures for most packages and a
  # Hash of name => Architecture for a few; the model wants names.
  def arch_names(list)
    return nil if list.nil?
    return list.keys if list.is_a?(Hash)
    return list.map { |a| a.is_a?(Architecture) ? a.name : a.to_s }
  end

  # --- world ----------------------------------------------------------------

  # Every installation on disk, as keys, the ones that are not whole
  # among them.
  # `fresh` reads the tree again whatever the lists remember of it.
  def world(fresh: true)

    if fresh
      pkgmgr.installs_changed!
      pkgmgr.refresh
    end

    keys = pkgmgr.all_packages.flat_map { |p|
      p.get_install_list
       .select { |i| !i.path.nil? }
       .map { |i| key_of(p, i) }
    }

    keys += pkgmgr.orphan_installs.map { |i| key_of(nil, i) }
    return keys.to_set
  end

  # :old_format is :changed to the model: what moved is how a recipe
  # is fingerprinted rather than the recipe, but every decision
  # downstream -- rebuild, report stale, refuse to build against it --
  # is the same one.
  RECORDS = { ok: :ok, changed: :changed, old_format: :changed,
              broken: :broken, unknown: :unknown }.freeze

  def key_of(pkg, inst)

    record = if pkg
      RECORDS.fetch(pkg.at(env, world: pkgmgr.world)
                       .build_inputs_state_of(inst))
    else
      Whole.said?(inst.path) ? :ok : :broken
    end

    return key_with(inst, record)
  end

  def key_with(inst, record)
    return Model::Key.new(
      name: inst.pkgname,
      ver: inst.ver,
      coords: inst.coords,
      record: record,
      origin: inst.default_install ? :default : :pinned,
      mark: inst.manual ? :manual : :auto,
      against: inst.against,
    )
  end

  # A World as keys, each install's record as the world carries it:
  # for a judged world (World#judged) what its record says, for one a
  # plan was applied to (Plan#apply) what the plan left. No disk is
  # read: this is how a world the planner computed is compared.
  def keys_of_world(world)
    return world.installs.map { |i|
      raise ArgumentError, "#{i.pkgname}: an unjudged world" if i.record.nil?
      key_with(i, i.broken ? :broken : RECORDS.fetch(i.record))
    }.to_set
  end

  # What a removal breaks (Breaks), in the words of the model.
  def breaks_said(breaks)
    return "" if breaks.nil?
    keys = ->(installs) { installs.map { |i| key_with(i, :ok) } }
    return Model.breaks(keys.(breaks.direct.keys), keys.(breaks.through),
                        !breaks.again.nil?)
  end

  # --- invocation -----------------------------------------------------------

  # The stack is the one in effect -- a with_host_stack around the
  # run, or an earlier -H -- which is what the implementation reads.
  def inv(env = self.env)
    return Model::Inv.new(env_arch: env.env_arch, env_board: env.env_board,
                          default_stack: env.stack, host: env.host)
  end

  # Every installation that is not where its package says an install
  # of that version goes, judged at the installation's own scope. The
  # implementation asked about itself; the laws only report it.
  def misplaced

    out = []

    for p in pkgmgr.all_packages do
      for i in p.get_install_list do
        next if i.path.nil? || i.broken
        # A stack the tool cannot build into -- a variant, a foreign
        # compiler -- has no placement rule yet: the invocation's
        # stack is a plain gcc version (Scope#stack), so the package
        # cannot be asked where an install in gcc-14.4.0-lto goes.
        # Such an install is identified by its coordinates alone.
        next if i.coords&.stack_id && !i.coords.stack_id.plain?
        want = p.at(p.scope_at(i, env)).coords(i.ver)
        # A target install can be of another version of the cross
        # compiler, which is the run's (GCC_TC_VER) and in no scope: it
        # is where it says it is, at the machine and board it should be.
        want = Coords.new(want.machine, want.env, i.coords.stack) if p.target?
        next if want == i.coords
        out << "#{p.name}@#{i.ver} is at #{i.coords}, its package says #{want}"
      end
    end

    return out
  end

  # Every file and directory of the toolchain, and what a change to one
  # would change: {path => [its type, its size, its time]}. Empty where
  # there is no toolchain. The time of a directory is that of its
  # entries, so one made and removed again is seen too.
  def tree
    return {} if !TC.directory?
    return Find.find(TC.to_s).to_h { |p|
      st = File.lstat(p)
      [p.sub(TC.to_s, "$TC"), [st.ftype, st.size, st.mtime]]
    }
  end

  # Everything the laws need, at one instant. `stale` is what the
  # package manager's install lists held that the disk does not say,
  # and the reverse: the trace of a writer that moved, removed or
  # rewrote an installation and did not say installs_changed!.
  # `installs` is the same world as the product's own value, judged:
  # what the planner is handed to answer the same command line. `tree`
  # is the disk itself, what is no installation included.
  Snapshot = Struct.new(:registry, :world, :inv, :misplaced, :stale,
                        :installs, :tree, keyword_init: true)

  def snapshot
    held = world(fresh: false)
    fresh = world
    judged = pkgmgr.world.judged(pkgmgr, env)
    stale = if held == fresh then []
            else ["the install lists disagree with the disk:\n" \
                  "  held, not on disk: #{(held - fresh).map(&:to_s).sort}\n" \
                  "  on disk, not held: #{(fresh - held).map(&:to_s).sort}"]
            end
    return Snapshot.new(registry: registry, world: fresh, inv: inv,
                        misplaced: misplaced, stale: stale,
                        installs: judged, tree: tree)
  end
end
