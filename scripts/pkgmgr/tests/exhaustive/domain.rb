# SPDX-License-Identifier: BSD-2-Clause
#
# THE DOMAIN: every small world, every context, every command line.
#
# Not a sample. For each registry shape in the catalogue, the lane
# enumerates every world of at most three installations that shape
# can have, every invocation context, and every command line in the
# grammar, and asks the planner and the model the same question. The
# claim it establishes is bounded and exact: for these shapes and
# these worlds and these lines, the two agree.
#
# Two installations was the bound while a case cost a tree on disk.
# Every logic bug this package manager has had manifested with
# exactly two of something -- two boards, two versions, two stacks,
# two arches -- and a fixture with one of each cannot tell "the right
# one" from "the only one". A case is a value now, and three costs
# what two did before, so three it is: the two the bugs need, and one
# beside them to be the wrong one nobody meant. Where one is not whole
# there are two in the shapes about one package (tables_for).
#
# Shapes are small on purpose: one feature each, so a failure names
# the feature. A shape for a new package feature is added when the
# feature is.
#

require 'set'
require 'zlib'
require_relative '../test_helper'
require_relative '../../tilck_stack'
require_relative '../model/model'

module Exhaustive

  I386 = ALL_ARCHS["i386"]
  RV   = ALL_ARCHS["riscv64"]

  STACK_A = Ver("7.7.7")
  STACK_B = Ver("8.8.8")

  # ...and one whose compiler the tree does not build any more.
  STACK_GONE = Ver("6.6.6")

  # The version of the cross compiler the lane runs with, and another
  # one: what an install made under GCC_TC_VER=12.4.0 is of.
  CROSS = TestHelper::FAKE_GCC_VER
  OTHER_CROSS = Ver("12.4.0")

  # A fake with a version list: the first is the default. And, for the
  # shapes that are about it, one that can have been installed by another
  # cross compiler too, or at a version that it offers no longer (gone), and
  # the host stacks that one of a stack's packages can be in.
  class Pkg < TestHelper::FakePackage

    attr_reader :cross, :gone, :stacks

    def initialize(name, versions: ["1.0.0"], cross: [CROSS], gone: [],
                   stacks: [STACK_A, STACK_B], **kw)
      super(name, **kw)
      @versions = versions.map { |v| Ver(v) }
      @cross = cross
      @gone = gone.map { |v| Ver(v) }
      @stacks = stacks
    end

    def default_ver = @versions.first
    def installable_versions = @versions
  end

  # The stack compiler, as the shapes need it: its default version is
  # the stack in effect and it can be asked for A or B, which is what
  # -H checks against and what a :stack package's dependency resolves
  # through. Mirrors HostGccPackage in the three things that matter.
  class FakeHostGcc < TestHelper::FakePackage

    attr_reader :gone

    def initialize(dep_list: [], gone: [])
      super("host_gcc", on_host: true, host_tier: :distro,
            arch_list: ALL_HOST_ARCHS.values, dep_list: dep_list)
      @gone = gone
    end

    def default_ver = scope.stack
    def installable_versions = [STACK_A, STACK_B]
    def stack_gcc_ver(ver = nil) = ver || scope.stack
    # ...and the third: an install of it belongs to the stack it
    # defines, which is where what it needs is looked for.
    def stack_of_install(inst) = stack_gcc_ver(inst.ver)
  end

  module_function

  def host(name, tier, **kw)
    Pkg.new(name, on_host: true, host_tier: tier,
            arch_list: ALL_HOST_ARCHS.values, **kw)
  end

  def stack_pkg(name, **kw)
    deps = kw.delete(:dep_list) || []
    host(name, :stack, dep_list: deps + [Dep("host_gcc", true)], **kw)
  end

  # --- the catalogue --------------------------------------------------------

  # name => a block returning fresh packages. Fresh per case: the
  # registry is reset between cases and a package must carry nothing
  # over.
  #
  # Of the host packages, some are needed by a build of Tilck. So there are
  # worlds with one that is and one that is not, and either can need the
  # other.
  SHAPES = {
    "target"       => -> { [Pkg.new("t")] },
    "target_2v"    => -> { [Pkg.new("t", versions: %w[2.0.0 1.0.0])] },
    "target_rv"    => -> { [Pkg.new("rv", arch_list: [RV])] },
    "target_board" => -> { [Pkg.new("ub", arch_list: [RV],
                                    board_list: ["qemu-virt"])] },
    # Installs made by two versions of the cross compiler, side by side.
    "target_cross" => -> { [Pkg.new("t", arch_list: [I386],
                                    cross: [CROSS, OTHER_CROSS])] },
    # A host tool for one board (the SOPHGO toolchain): offered at
    # that board, whatever arch the tool itself runs on.
    "host_board"   => -> { [host("host_hb", :portable,
                                 board_list: ["licheerv-nano"])] },

    "noarch"       => -> { [Pkg.new("n", arch_list: nil)] },
    "portable"     => -> { [host("host_p", :portable)] },
    "distro"       => -> { [host("host_d", :distro, needed_by_tilck: true)] },
    "compiler"     => -> { [host("host_c", :compiler)] },
    "stack"        => -> { [stack_pkg("host_s", needed_by_tilck: true),
                            FakeHostGcc.new] },
    # What an install of one host stack needs is in that stack, and an
    # install of the same in the other stack is no help.
    "two_stacks"   => -> { [stack_pkg("host_s",
                                      dep_list: [Dep("host_x", true)]),
                            stack_pkg("host_x"), FakeHostGcc.new] },
    # A stack whose compiler the tree has moved on from, beside today's.
    "old_stack"    => -> { [stack_pkg("host_s",
                                      stacks: [STACK_A, STACK_GONE]),
                            FakeHostGcc.new(gone: [STACK_GONE])] },
    # The relation the real stack compiler has with its glibc: the
    # compiler lives in the distro's env and needs a package that
    # lives in the stack the compiler itself defines.
    "stack_cc_dep" => -> { [host("host_libc", :stack, needed_by_tilck: true),
                            FakeHostGcc.new(dep_list: [Dep("host_libc",
                                                           true)])] },
    "stack_pin"    => -> { [stack_pkg("host_s",
                                      dep_list: [Dep("host_x", true,
                                                     ver: Ver("2.0.0"))]),
                            stack_pkg("host_x", versions: %w[1.0.0 2.0.0]),
                            FakeHostGcc.new] },
    # A Tilck stack: the real meta-package over fake members, one
    # default and one not, at one arch -- the other contexts are
    # where it does not apply.
    "meta"         => -> { [Pkg.new("dflt", default: true), Pkg.new("t"),
                            TilckStackPackage.new(I386, "pc")] },
    "cross_cc"     => -> { [Pkg.new("t"),
                            Pkg.new("gcc-i386-musl", on_host: true,
                                    is_compiler: true, host_tier: :portable,
                                    arch_list: ALL_HOST_ARCHS.values,
                                    target_arch: I386,
                                    needed_by_tilck: true)] },
    # The host world, in small: a root (host_q, as host_qemu is) and
    # what only it needs (host_only); a target package beside them.
    # ALL is the target and nothing of the world; with the flag, the
    # root at its default and host_only through it.
    "world"        => -> { [Pkg.new("t"),
                            host("host_only", :portable),
                            host("host_q", :portable, world_root: true,
                                 dep_list: [Dep("host_only", true)])] },
    # A cross compiler offering two GCCs, as the real ones do: an
    # install of the one that is not the default is not behind. One of a
    # GCC that it offered once is, until the default is there.
    "cross_cc_two" => -> { [Pkg.new("gcc-i386-musl", on_host: true,
                                    is_compiler: true, host_tier: :portable,
                                    arch_list: ALL_HOST_ARCHS.values,
                                    target_arch: I386,
                                    versions: ["1.0.0", "2.0.0"],
                                    gone: ["0.9.0"])] },
    # A package that has moved on from a version, as most do at some time,
    # and what it needs: the old install beside the new one, alone, and
    # with nothing behind it.
    "gone"         => -> { [Pkg.new("a", arch_list: [I386], gone: ["0.9.0"],
                                    dep_list: [Dep("b", false)]),
                            Pkg.new("b", arch_list: [I386])] },
    # ...and what was built with the version that is gone, two levels of
    # it: b was built against c, and a against b.
    "built_with"   => -> { [Pkg.new("a", arch_list: [I386],
                                    dep_list: [Dep("b", false)]),
                            Pkg.new("b", arch_list: [I386],
                                    dep_list: [Dep("c", false)]),
                            Pkg.new("c", arch_list: [I386],
                                    gone: ["0.9.0"])] },
    "chain"        => -> { [Pkg.new("a", dep_list: [Dep("b", false)]),
                            Pkg.new("b", dep_list: [Dep("c", false)]),
                            Pkg.new("c")] },
    "diamond"      => -> { [Pkg.new("a", dep_list: [Dep("b", false),
                                                    Dep("c", false)]),
                            Pkg.new("b", dep_list: [Dep("d", false)]),
                            Pkg.new("c", dep_list: [Dep("d", false)]),
                            Pkg.new("d")] },
    "conflict"     => -> { [host("host_a", :distro, needed_by_tilck: true,
                                 dep_list: [Dep("host_x", true,
                                                ver: Ver("1.0.0"))]),
                            host("host_b", :distro,
                                 dep_list: [Dep("host_x", true,
                                                ver: Ver("2.0.0"))]),
                            host("host_x", :distro,
                                 versions: %w[1.0.0 2.0.0])] },
    "default"      => -> { [Pkg.new("dflt", default: true), Pkg.new("t")] },
  }.freeze

  # --- where an installation of a package could be ---------------------------

  def tgt(arch, board, cross = CROSS)
    Coords.new("tilck-#{arch.name}", board, "gcc-#{cross}")
  end

  def stack(v) = Coords.new(HOST_OS_ARCH, nil, Coords.stack_name(v))

  def coords_for(pkg)
    if !pkg.on_host && pkg.arch_list.nil?
      [pkg.coords]
    elsif !pkg.on_host
      at = []
      at << [I386, "pc"] if pkg.arch_list.include?(I386)
      if pkg.arch_list.include?(RV)
        at << [RV, "qemu-virt"] << [RV, "licheerv-nano"]
      end
      cross = pkg.is_a?(Pkg) ? pkg.cross : [CROSS]
      at.product(cross).map { |(arch, board), v| tgt(arch, board, v) }
    elsif pkg.host_tier == :stack
      pkg.stacks.map { |v| stack(v) }
    else
      [pkg.at(Exhaustive.harness.scope).coords]
    end
  end

  # One installation that could exist: what fake_install needs.
  Candidate = Struct.new(:name, :ver, :coords, :record, :origin,
                         :mark, :against) do
    def same_place?(o) = name == o.name && ver == o.ver && coords == o.coords
    def to_s
      with = against.map { |n, v| " #{n}:#{v}" }.join
      return "#{name}@#{ver} #{coords} #{record}/#{origin}/#{mark}" \
             "#{" against#{with}" if !with.empty?}"
    end
  end

  # Each shape enumerates the axis it is about. A single-package shape
  # is about coordinates -- every board, every stack, every record --
  # and gets them all. A multi-package shape is about the dependency
  # structure between its packages; giving it every coordinate of
  # every package as well multiplies cases by twenty for questions the
  # single-package shapes already ask, and made one shape (diamond)
  # cost more than the other fourteen together.
  NARROW = %w[stack_pin stack_cc_dep cross_cc cross_cc_two chain diamond
              conflict default meta world gone built_with
              two_stacks old_stack].freeze

  # ...but for the records of a chain: a rebuild is of an install whose
  # record says that it is stale, and what it needs may be missing behind
  # one that is there. Or it may be there beside one that nobody judges.
  STALE_TOO = %w[chain gone].freeze

  # ...and for the places of those that are about two stacks.
  PLACES_TOO = %w[two_stacks old_stack].freeze

  # The shapes in which an install says what it was built against, and that
  # is any version of it that there can have been. In the others none says
  # it, as if all were from before that was written down: what they are
  # about does not depend on it, and each version makes one case more.
  RECORDED = %w[built_with two_stacks old_stack].freeze

  # The versions that an install of `p` can be at: those that it can be
  # built at now, and those that it has moved on from.
  def versions_of(p)
    b = p.at(Exhaustive.harness.scope)
    offered = b.installable_versions
    return [offered.empty? ? [b.default_ver] : offered,
            p.respond_to?(:gone) ? p.gone : []]
  end

  # Whether the tree has moved on from what such an install is: from its
  # version, or from the compiler of the stack that it is in.
  def moved_on?(p, ver, coords)
    return versions_of(p).last.include?(ver) ||
           p.host_tier == :stack && coords.stack_ver == STACK_GONE
  end

  # What an install of `p` at `coords` can say about that: one version or
  # another of each package that it needs, and of the compiler that made
  # its stack, that one.
  def againsts(p, pkgs, coords)
    choices = p.dep_list.map { |d|
      dep = pkgs.find { |x| x.name == d.name }
      vers = versions_of(dep).flatten
      vers = [coords.stack_ver] if dep.is_a?(FakeHostGcc)
      vers.map { |v| [d.name, v] }
    }
    return choices.empty? ? [{}] : choices[0].product(*choices[1..])
                                             .map(&:to_h)
  end

  def candidates(pkgs, places: true, stale: true, recorded: false)
    out = []
    for p in pkgs do
      b = p.at(Exhaustive.harness.scope)
      now, gone = versions_of(p)
      for v in now + gone do
        # The default version asked for by name is another origin only where
        # it matters why it is there: beside one that is behind for good.
        by_name = v != b.default_ver || !gone.empty?
        origins = by_name ? [:default, :pinned] : [:default]
        coords = places ? coords_for(p) : coords_for(p).first(1)
        records = stale ? [:ok, :changed] : [:ok]
        marks = [:manual, :auto]
        said = coords.flat_map { |c|
          (recorded ? againsts(p, pkgs, c) : [{}]).map { |a| [c, a] }
        }
        for c, a in said do
          for r in moved_on?(p, v, c) ? [:unknown] : records do
            for o in origins do
              for m in marks do
                out << Candidate.new(p.name, v, c, r, o, m, a)
              end
            end
          end
          # ...and one that is not whole, for either reason to be there.
          # Its origin is the one that a request by version would not give
          # it, so that a build which does not keep it is seen.
          for m in marks do
            out << Candidate.new(p.name, v, c, :broken, :default, m, a)
          end
        end
      end
    end
    return out
  end

  # How many installations a world may hold.
  BOUND = 3

  # Every world of at most `max` installations: the empty one, and
  # every set of up to `max` candidates no two of which are records
  # of one place. At most one is not whole: a run is killed at one build,
  # and whoever asks after it finds one install so. And there are at most
  # `with_broken` with it, itself included.
  def worlds(cands, max: BOUND, with_broken: max)
    out = [[]]
    for n in 1..max do
      cands.combination(n).each { |w|
        broken = w.count { |c| c.record == :broken }
        next if broken > 1 || broken == 1 && n > with_broken
        out << w if w.combination(2).none? { |a, b| a.same_place?(b) }
      }
    end
    return out
  end

  # --- contexts -------------------------------------------------------------

  Ctx = Struct.new(:arch, :board) do
    def to_s = "#{arch.name}/#{board}"
  end

  CONTEXTS = [
    Ctx.new(I386, "pc"),
    Ctx.new(RV, "qemu-virt"),
    Ctx.new(RV, "licheerv-nano"),
  ].freeze

  # The invocation's scope for a context: what Scope.env builds from
  # the shell's ARCH and BOARD, built from the context instead, in the
  # lane's stack. No constant is swapped: the scope IS the context.
  def scope_for(ctx, stack: STACK_A)
    return Scope.new(arch: ctx.arch, board: ctx.board, stack: stack,
                     env_arch: ctx.arch, env_board: ctx.board,
                     host: Host.env)
  end

  # --- a world in memory ----------------------------------------------------

  # The scope at which `pkg` installs at `c`, from `scope`: coords_for
  # run backwards. A target's machine and env name its arch and
  # board; a :stack install's stack names its stack.
  def scope_of_coords(pkg, c, scope)
    if c.machine.start_with?("tilck-")
      arch = ALL_ARCHS.fetch(c.machine.delete_prefix("tilck-"))
      return scope.with(arch: arch, board: c.env)
    end
    return scope.with(stack: c.stack_ver) if pkg.on_host &&
                                              pkg.host_tier == :stack
    return scope
  end

  # One candidate as the installation it stands for, in memory: read
  # the way the scan reads one fake_install made (the self-test holds
  # the two to equality), its record as the candidate says. Of a version
  # that is gone nothing is known, whole or not (World#judged).
  def install_of(cand, pkg, scope)
    sc = scope_of_coords(pkg, cand.coords, scope)
    return with_the_cross_compiler_of(cand.coords) {
      pkg.at(sc).future_install(
        cand.ver, default_install: cand.origin == :default,
        manual: cand.mark == :manual, against: cand.against
      ).with_broken(cand.record == :broken)
       .with_record(moved_on?(pkg, cand.ver, cand.coords) ? :unknown
                                                          : cand.record)
    }
  end

  # The block run in the GCC_TC_VER an install at `c` was made in, which
  # is an arch's and not a scope's.
  def with_the_cross_compiler_of(c)
    arch = Coords.target_arch_of(c.machine)
    return yield if arch.nil?
    held = arch.gcc_ver
    arch.gcc_ver = c.stack_ver
    return yield
  ensure
    arch.gcc_ver = held if arch
  end

  # A case's world, as the product's own value, with no tree behind
  # it. `by_name` is the case's registry.
  def world_of(cands, by_name, scope)
    return World.of(cands.map { |x|
      install_of(x, by_name.fetch(x.name), scope)
    })
  end

  # --- the grammar ----------------------------------------------------------

  # The targets --check-for-updates, --rebuild and --upgrade can be asked
  # about: the shell's, another, every board of an arch, and all of
  # them; and the two that name no target.
  ABOUT = ["", "-a riscv64", "-b licheerv-nano", "-a riscv64 -b licheerv-nano",
           "-b ALL", "-a riscv64 -b ALL", "-a ALL", "-a ALL -b pc"].freeze

  QUERIES = ["-l", "--list-installable", "--list-inputs", "--print-layout",
             *ABOUT.map { |t| "--check-for-updates #{t}".strip }].freeze

  def argv_lines(pkgs, recorded: false)

    lines = []

    for p in pkgs do
      n = p.name
      b = p.at(Exhaustive.harness.scope)
      vers = b.installable_versions.empty? ? [b.default_ver]
                                           : b.installable_versions
      lines << "-s #{n}" << "-s #{n} -f" << "-u #{n}" << "-u #{n}:ALL" \
            << "-u #{n} -a riscv64" << "-u #{n} -a ALL" << "-C #{n}" \
            << "--mark-auto #{n}" << "--mark-manual #{n}" \
            << "--mark-auto #{n} -a riscv64" << "--mark-auto #{n}:ALL"
      vers.each { |v|
        lines << "-s #{n}:#{v}" << "-s #{n}:#{v} -f" << "-u #{n}:#{v}" \
              << "--mark-auto #{n}:#{v}"
      }
      # One that it has moved on from, which is what a clean-up is about.
      for v in versions_of(p).last do
        lines << "-u #{n}:#{v}" << "-u #{n}:#{v} -f" \
              << "-u #{n}:#{v.series}" << "--mark-auto #{n}:#{v}"
      end
      # Every version at once, by ALL and by name: once per version.
      lines << "-s #{n}:ALL" << "-C #{n}:ALL"
      lines << "-s #{n}:#{vers[0]} #{n}:#{vers[1]}" if vers.length > 1
      # The dependency asked for beside the root that pins it: the
      # request means the pinned version, not the default.
      b.dep_list.select(&:ver).each { |d| lines << "-s #{n} #{d.name}" }
      # A version the package does not offer, and a series alone.
      # Every package here declares its versions, so the first is
      # refused at the door and the second names the one release of
      # its series -- or is refused too, when the series has two.
      if !b.installable_versions.empty?
        lines << "-s #{n}:9.9.9" << "-u #{n}:9.9.9"
        vers.map(&:series).uniq.each { |sr| lines << "-s #{n}:#{sr}" }
      end
      if !p.on_host && !p.arch_list.nil?
        lines << "-s #{n} -a riscv64" << "-s #{n} -a ALL" \
              << "-u #{n} -c #{TestHelper::FAKE_GCC_VER}"
        # -b: a scope for -s (one board, every board, of one arch or
        # of every arch), a filter for -u and the marks; a board the
        # arch does not have, and a name beside -a ALL, are refused.
        lines << "-s #{n} -b licheerv-nano" << "-s #{n} -b ALL" \
              << "-s #{n} -a riscv64 -b ALL" << "-s #{n} -a ALL -b ALL" \
              << "-s #{n} -b pc" << "-s #{n} -a ALL -b pc" \
              << "-u #{n} -b ALL" << "-u #{n} -b licheerv-nano" \
              << "-u #{n} -a riscv64 -b licheerv-nano" \
              << "--mark-auto #{n} -b ALL"
      end
      if p.on_host && p.host_tier == :stack
        lines << "-s #{n} -H #{STACK_B}" << "-u #{n} -c #{STACK_B}" \
              << "-u #{n} -H #{STACK_B}" << "--mark-auto #{n} -c #{STACK_B}" \
              << "-u #{n} -c ALL" << "--mark-auto #{n} -c ALL"
      end
    end

    # Two asked for at once. With -f both are built again, neither as if it
    # were there, and one may need the other through a third that is there.
    pkgs.reject(&:metapackage?).map(&:name).combination(2) { |x, y|
      lines << "-s #{x} #{y}" << "-s #{x} #{y} -f"
    }

    lines << "-s ALL" << "-u ALL" << "-u ALL -f" << "-u ALL -a ALL" \
          << "-s ALL --with-host-packages" << "-u ALL --with-host-packages" \
          << "-s ALL:ALL --with-host-packages" \
          << "--mark-auto ALL --with-host-packages" \
          << "-s t --with-host-packages" \
          << "-u ALL -c #{TestHelper::FAKE_GCC_VER}" \
          << "--autoremove" << "--mark-auto ALL" \
          << "--mark-manual ALL" << "--mark-auto ALL -f" << "--clean" \
          << "--clean -f" << "" << "-u ALL -b ALL" \
          << "-u ALL -a riscv64 -b licheerv-nano" \
          << "-a riscv64" << "-b licheerv-nano" \
          << "-a riscv64 -b licheerv-nano"
    lines += %w[--upgrade --rebuild].product(ABOUT).map { |x| x.join(" ").strip }

    lines = lines.uniq
    lines += lines.map { |l| "#{l} -d".strip }
    lines += QUERIES

    # -f where it means nothing is refused at the door, whatever the world
    # is: once, in one of the smallest shapes.
    if pkgs.length == 1 && pkgs.first.noarch?
      lines += %w[--upgrade --rebuild --check-for-updates --autoremove -l
                  --list-installable --list-inputs --print-layout]
                 .flat_map { |mode| ["#{mode} -f", "#{mode} -f -d"] }
      lines << "-f" << "-f -d" << "-C #{pkgs.first.name} -f"
    end

    # The same three about one host stack, which is not the one in effect.
    if pkgs.any? { |p| p.is_a?(FakeHostGcc) || p.host_tier == :stack }
      lines += %w[--upgrade --rebuild --check-for-updates]
                 .map { |mode| "#{mode} -H #{STACK_B}" }
      lines << "--rebuild -H #{STACK_B} --needed-by-tilck"
    end

    # ...and about what a build of Tilck uses, which is a question for the
    # host's packages. In the other modes it is refused: once, as -f is.
    if pkgs.any?(&:on_host)
      lines += ["--upgrade", "--upgrade -d", "--rebuild", "--rebuild -d",
                "--check-for-updates", "--check-for-updates -a ALL"]
                 .map { |line| "#{line} --needed-by-tilck" }
    end
    if pkgs.length == 1 && pkgs.first.noarch?
      n = pkgs.first.name
      lines += ["", "-d", "-s #{n}", "-u #{n}", "-C #{n}", "--mark-auto #{n}",
                "--autoremove", "--clean", "-l", "--list-installable",
                "--print-layout", "--list-inputs", "--check-for-updates"]
                 .map { |line| "#{line} --needed-by-tilck".strip }
    end

    # Two names in one line are one request.
    if pkgs.length > 1
      two = pkgs.first(2).map(&:name).join(" ")
      lines << "-u #{two}" << "-u #{two} -f" << "--mark-auto #{two}"
    end

    # Each as it is where nobody can be asked. And where installs say what
    # they were built against, -u of one, of two and of all, with what the
    # user says to its question.
    said = []
    if recorded
      one = pkgs.flat_map { |p|
        [p.name, *versions_of(p).last.map { |v| "#{p.name}:#{v}" }]
      }
      asks = one + pkgs.map(&:name).combination(2).map { |x| x.join(" ") }
      asks += ["ALL", "ALL -a ALL"]
      said = asks.map { |x| "-u #{x}" }.product(%i[rebuild remove])
    end
    return (lines.map { |l| [l, nil] } + said).map { |l, answer|
      [l.split + ["-q"], answer]
    }
  end

  # --- cases ----------------------------------------------------------------

  # A command line, and what the user says if it asks (Request#answer). The
  # same object for every case that has it, as a world and a context are.
  Line = Struct.new(:argv, :answer)

  # `at`: the indexes of the three in the shape's tables.
  Case = Struct.new(:shape, :at, :world, :ctx, :line) do
    def id = [shape, *at].join("/")
    def argv = line.argv
    def answer = line.answer

    def to_s
      "#{id}\n  world: #{world.empty? ? "(empty)" : world.join(", ")}\n" \
      "  ctx:   #{ctx}\n  argv:  #{argv.join(' ')}" \
      "#{"\n  answer: #{answer}" if answer}"
    end
  end

  # The per-shape tables, built once per process.
  Tables = Struct.new(:worlds, :lines)

  # Built under the lane's own context -- the stack every case runs
  # with -- because the candidates read it: the stack compiler's
  # default version IS the stack in effect, and which of its versions
  # counts as pinned follows. Built under whatever stack the process
  # happened to be in, the tables held 233 worlds for `stack` in one
  # run and 165 in another, by test order alone. And on the lane's host, the
  # one of a fake toolchain: the places of a host package name it.
  def tables_for(shape)
    @tables ||= {}
    @tables[shape] ||= in_the_lanes_context {
      pkgs = SHAPES.fetch(shape).call
      narrow = NARROW.include?(shape)
      places = !narrow || PLACES_TOO.include?(shape)
      cands = candidates(pkgs, places: places,
                         stale: !narrow || STALE_TOO.include?(shape),
                         recorded: RECORDED.include?(shape))
      # One that is not whole and one beside it, where the shape is about
      # the places of one package: with two beside it these shapes, the
      # biggest, had twice the cases (which were run once, and agreed). What
      # is about dependencies needs all three.
      Tables.new(worlds(cands, with_broken: places ? 2 : BOUND),
                 argv_lines(pkgs, recorded: RECORDED.include?(shape))
                   .map { |argv, answer| Line.new(argv, answer) })
    }
  end

  def in_the_lanes_context(&block)
    h = Exhaustive.harness
    return h.with_fake_host { h.with_host_stack(STACK_A, &block) }
  end

  def forget_tables!
    @tables = nil
    Exhaustive.forget_fixtures!   # the worlds it holds are the tables'
  end

  def count(shape)
    t = tables_for(shape)
    return t.worlds.length * CONTEXTS.length * t.lines.length
  end

  # ids are "shape/world/ctx/argv" with the three indexes, so that a
  # failure is replayable from its id alone. `part` of `parts`: the cases of
  # every PARTS-th world, all of them, since what costs is to make a world:
  # a part of the cases of each world would make them all.
  def each_case(shapes = SHAPES.keys, part: 0, parts: 1)

    return to_enum(:each_case, shapes, part: part, parts: parts) \
      if !block_given?

    for shape in shapes do
      t = tables_for(shape)
      t.worlds.each_with_index { |w, wi|
        next if wi % parts != part
        CONTEXTS.each_with_index { |c, ci|
          t.lines.each_with_index { |l, li|
            yield Case.new(shape, [wi, ci, li], w, c, l)
          }
        }
      }
    end
  end

  def case_by_id(id)
    shape, *at = id.split("/")
    at = at.map(&:to_i)
    t = tables_for(shape)
    return Case.new(shape, at, t.worlds.fetch(at[0]), CONTEXTS.fetch(at[1]),
                    t.lines.fetch(at[2]))
  end

  # A fixed-seed sample of `n` ids across every shape, evenly; of those,
  # the ones of `shapes`. Each shape has numbers of its own, so that its part
  # is the same alone, and the tables of the others are not needed for it.
  def sample_ids(n, seed:, shapes: SHAPES.keys)
    per = (n.to_f / SHAPES.length).ceil
    ids = []
    for shape in shapes do
      rng = Random.new(seed + Zlib.crc32(shape))
      t = tables_for(shape)
      per.times {
        ids << "#{shape}/#{rng.rand(t.worlds.length)}/" \
               "#{rng.rand(CONTEXTS.length)}/#{rng.rand(t.lines.length)}"
      }
    end
    return ids.uniq.first(n)
  end
end
