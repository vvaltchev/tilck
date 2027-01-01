# SPDX-License-Identifier: BSD-2-Clause
#
# THE COMMAND LINE, NOT THE LIBRARY UNDER IT.
#
# test_uninstall.rb is one of the larger files here and it never
# caught any of the three -u bugs this tree has had, because it calls
# pkgmgr.uninstall(...) directly -- below the layer where all three
# lived. The whole suite drives Main.main 26 times, and not once with
# -u:
#
#   -s ...        9 invocations
#   -l ...        3
#   --upgrade     3
#   --check-for-updates  2
#   -C ...        2
#   -u ...        0
#
# The bugs were in the argument-computing layer: a forced rebuild passing
# nil where it meant "any compiler", uninstall defaulting the compiler
# through a "syscc" test that stopped being true, -f running outside
# the stack scope. Every one of them is invisible from below and
# obvious from above.
#
# So these tests run the CLI and then look at the TREE. Not at what
# was printed -- at which installations still exist. A command that
# claims success while removing the wrong directory fails here.
#

require_relative 'test_helper'
require_relative '../main'
require 'stringio'

class TestCliMatrix < Minitest::Test

  include TestHelper

  RV = "riscv64"

  def setup
    reset_pkgmgr!
  end

  # Every installation on disk, by path. The assertions below compare
  # these sets, because "what survived" is the only question that
  # matters after a removal.
  def snapshot
    pkgmgr.refresh
    pkgmgr.all_packages.flat_map { |p|
      p.get_install_list.reject { |i| i.path.nil? }.map { |i| i.path.to_s }
    }.sort
  end

  # A target package installed for three arches, one of which has two
  # boards, plus a second version. Four coordinates and two versions,
  # which is enough for every filter to be wrong in a visible way.
  def install_target_spread(name = "spread")
    pkg = FakePackage.new(name)
    pkgmgr.register(pkg)

    with_context(ARCH: ALL_ARCHS["i386"], BOARD: nil) {
      pkgmgr.install(name)
    }
    with_context(ARCH: ALL_ARCHS["x86_64"], BOARD: nil) {
      pkgmgr.install(name)
    }
    with_context(ARCH: ALL_ARCHS[RV], BOARD: "qemu-virt") {
      pkgmgr.install(name)
    }
    with_context(ARCH: ALL_ARCHS[RV], BOARD: "licheerv-nano") {
      pkgmgr.install(name)
    }

    pkgmgr.refresh
    return pkg
  end

  def paths_for(pkg, &filter)
    pkgmgr.refresh
    pkg.get_install_list.reject { |i| i.path.nil? }
       .select { |i| filter.nil? || filter.call(i) }
       .map { |i| i.path.to_s }
  end

  # --- -u, the mode with no CLI test at all -------------------------

  # The default is the coordinates the invocation names, and nothing
  # else. `-u zlib` on riscv64 took the licheerv-nano copy with it for
  # as long as this tree has had two boards.
  def test_u_removes_only_the_current_coordinates
    with_fake_tc do
      with_stubbed_externals do
        pkg = install_target_spread
        before = snapshot

        rc, out = with_context(ARCH: ALL_ARCHS[RV], BOARD: "qemu-virt") {
          run_cli("-u", "spread", "-q")
        }
        assert_equal 0, rc, out

        gone = before - snapshot
        assert_equal 1, gone.length,
                     "removed #{gone.length} trees, not one:\n#{gone.join("\n")}"
        assert_includes gone.first, "qemu-virt"
      end
    end
  end

  def test_u_with_all_arches_removes_every_coordinate
    with_fake_tc do
      with_stubbed_externals do
        install_target_spread
        rc, _ = run_cli("-u", "spread", "-a", "ALL", "-q")

        assert_equal 0, rc
        assert_empty snapshot.select { |p| p.include?("/spread/") },
                     "-a ALL left something behind"
      end
    end
  end

  # -b narrows the same way -a does: every board of the arch for ALL,
  # one board by name -- and only the arch's, since a board belongs
  # to one arch.
  def test_u_with_b_ALL_removes_every_board_of_the_arch
    with_fake_tc do
      with_stubbed_externals do
        install_target_spread
        before = snapshot

        rc, _ = with_context(ARCH: ALL_ARCHS[RV], BOARD: "qemu-virt") {
          run_cli("-u", "spread", "-b", "ALL", "-q")
        }
        assert_equal 0, rc

        gone = before - snapshot
        assert_equal 2, gone.length,
                     "removed #{gone.length} trees, not two:\n" + gone.join("\n")
        assert gone.all? { |p| p.include?("tilck-riscv64/") },
               "-b ALL reached another arch:\n#{gone.join("\n")}"
      end
    end
  end

  def test_u_with_a_named_board_removes_that_board_only
    with_fake_tc do
      with_stubbed_externals do
        install_target_spread
        before = snapshot

        # From an i386 shell: -a names the arch, -b its board.
        rc, _ = run_cli("-u", "spread", "-a", "riscv64",
                        "-b", "licheerv-nano", "-q")
        assert_equal 0, rc

        gone = before - snapshot
        assert_equal 1, gone.length,
                     "removed #{gone.length} trees, not one:\n" + gone.join("\n")
        assert_includes gone.first, "tilck-riscv64/licheerv-nano/"
      end
    end
  end

  # An orphan has no package to say where it lives, so -b is read as
  # a coordinate: the board's env, every env for ALL.
  def test_u_of_an_orphan_reads_b_as_a_coordinate
    with_fake_tc do
      with_stubbed_externals do
        install_target_spread
        reset_pkgmgr!                       # unclaimed: four orphans now
        pkgmgr.refresh

        # No package claims them, so they are counted on disk.
        on_disk = -> { Dir.glob("#{TC}/tilck-*/*/*/pkgs/spread/*").sort }
        before = on_disk.call
        assert_equal 4, before.length, before.join("\n")

        rc, _ = run_cli("-u", "spread", "-a", "riscv64",
                        "-b", "licheerv-nano", "-q")
        assert_equal 0, rc
        gone = before - on_disk.call
        assert_equal 1, gone.length, gone.join("\n")
        assert_includes gone.first, "tilck-riscv64/licheerv-nano/"

        rc, _ = run_cli("-u", "spread", "-a", "riscv64", "-b", "ALL", "-q")
        assert_equal 0, rc
        gone = before - on_disk.call
        assert_equal 2, gone.length, gone.join("\n")
        assert gone.all? { |p| p.include?("tilck-riscv64/") }
      end
    end
  end

  # A board means nothing to a package that has no board: -b names
  # nothing of theirs, so it selects nothing -- as -a does.
  def test_u_with_b_selects_no_host_or_noarch_package
    with_fake_tc do
      with_stubbed_externals do
        pkgmgr.register(FakePackage.new("noarch_foo", arch_list: nil))
        pkgmgr.register(FakePackage.new("host_thing", on_host: true,
                                        host_tier: :distro))
        pkgmgr.install("noarch_foo")
        pkgmgr.install("host_thing")
        before = snapshot

        for name in %w[noarch_foo host_thing] do
          rc, out = run_cli("-u", name, "-b", "ALL", "-q")
          assert_equal 0, rc
          assert_match(/nothing matched/, out)
          rc, out = run_cli("-u", name, "-b", "pc", "-q")
          assert_equal 0, rc
          assert_match(/nothing matched/, out)
        end
        assert_equal before, snapshot, "-b took a package with no board"
      end
    end
  end

  def test_u_ALL_with_b_ALL_takes_every_board_of_the_arch_only
    with_fake_tc do
      with_stubbed_externals do
        install_target_spread
        before = snapshot

        rc, _ = with_context(ARCH: ALL_ARCHS[RV], BOARD: "qemu-virt") {
          run_cli("-u", "ALL", "-b", "ALL", "-q")
        }
        assert_equal 0, rc

        gone = before - snapshot
        spread = gone.select { |p| p.include?("/spread/") }
        assert_equal 2, spread.length, gone.join("\n")
        assert spread.all? { |p| p.include?("tilck-riscv64/") }
      end
    end
  end

  # A dry run is a question, not a command.
  def test_u_dry_run_removes_nothing
    with_fake_tc do
      with_stubbed_externals do
        install_target_spread
        before = snapshot

        rc, out = run_cli("-u", "spread", "-a", "ALL", "-d", "-q")

        assert_equal 0, rc
        assert_equal before, snapshot, "-d removed something"
        assert_match(/DRY RUN/, out)
      end
    end
  end

  # Naming a version that is not installed must remove nothing. It
  # once removed every version of the package instead.
  def test_u_with_an_absent_version_removes_nothing
    with_fake_tc do
      with_stubbed_externals do
        install_target_spread
        before = snapshot

        rc, out = run_cli("-u", "spread:9.9.9", "-q")

        assert_equal 0, rc
        assert_equal before, snapshot,
                     "a version that is not installed took the ones that are"
        assert_match(/not installed|nothing matched/, out)
      end
    end
  end

  # A host :stack package lives under the compiler that built it, so
  # -H picks which installation the command means.
  def test_u_of_a_stack_package_follows_the_stack
    with_fake_tc do
      with_stubbed_externals do
        pkg = FakePackage.new("host_thing", on_host: true,
                              host_tier: :stack,
                              arch_list: ALL_HOST_ARCHS.values)
        pkgmgr.register(pkg)

        a = Ver("7.7.7")
        b = Ver("8.8.8")

        # -H names a stack, and a stack is named by a compiler: the
        # option checks the version against what the compiler package
        # says it can build.
        gcc = FakePackage.new("host_gcc", on_host: true,
                              host_tier: :distro,
                              arch_list: ALL_HOST_ARCHS.values)
        gcc.define_singleton_method(:installable_versions) { [a, b] }
        pkgmgr.register(gcc)
        with_host_stack(a) { pkgmgr.install("host_thing") }
        with_host_stack(b) { pkgmgr.install("host_thing") }
        pkgmgr.refresh

        before = snapshot
        rc, _ = run_cli("-H", a.to_s, "-u", "host_thing", "-q")
        assert_equal 0, rc

        gone = before - snapshot
        assert_equal 1, gone.length, "removed #{gone.length} trees, not one"
        assert_includes gone.first, "gcc-7.7.7"
      end
    end
  end

  # -c takes a version, ALL, or "syscc": the system compiler, which
  # names no stack directory, so it selects nothing among the installs
  # our stacks hold -- and never selects by accident what a missing
  # -c would.
  def test_u_with_c_syscc_selects_nothing_built_by_our_stacks
    with_fake_tc do
      with_stubbed_externals do
        pkgmgr.register(FakePackage.new("host_s", on_host: true,
                                        host_tier: :stack,
                                        arch_list: ALL_HOST_ARCHS.values))
        pkgmgr.register(FakePackage.new("t"))
        pkgmgr.install("host_s")
        pkgmgr.install("t")
        before = snapshot

        for name in %w[host_s t] do
          rc, out = run_cli("-u", name, "-c", "syscc", "-q",
                            laws: false, because: "the model has no syscc")
          assert_equal 0, rc, out
          assert_match(/nothing matched/, out)
        end
        assert_equal before, snapshot, "-c syscc took a stack's install"
      end
    end
  end

  # --- -s ------------------------------------------------------------

  # A plan the planner refuses -- two roots pinning one dependency at
  # two versions -- is refused at the command line too: rc 1, the
  # reason said, nothing installed. The full lane has this case; the
  # sampled one need not, and the mutant that dropped the refusal
  # survived on CI for exactly that reason.
  # A package at every version it offers: one round per version,
  # said as such, each planned from the world the one before leaves.
  def test_s_ALL_installs_every_version_in_rounds
    with_fake_tc do
      with_stubbed_externals do
        pkg = FakePackage.new("host_q", on_host: true, host_tier: :distro)
        pkg.define_singleton_method(:installable_versions) {
          [Ver("1.0.0"), Ver("2.0.0")]
        }
        pkgmgr.register(pkg)

        rc, out = run_cli("-s", "host_q:ALL", "-q")
        assert_equal 0, rc, out
        assert_match(/Round 1 of 2: host_q:1.0.0/, out)
        assert_match(/Round 2 of 2: host_q:2.0.0/, out)
        assert_equal %w[1.0.0 2.0.0],
                     pkg.get_install_list.map { |i| i.ver.to_s }.sort

        rc, out = run_cli("-C", "host_q:ALL", "-q")
        assert_equal 1, rc
        assert_match(/name one version/, out)

        # ALL of a package declaring no versions is its default, once.
        plain = FakePackage.new("plain")
        pkgmgr.register(plain)
        rc, out = run_cli("-s", "plain:ALL", "-q")
        assert_equal 0, rc, out
        refute_match(/Round/, out)
        assert_equal ["1.0.0"], plain.get_install_list.map { |i| i.ver.to_s }
      end
    end
  end

  def test_s_refuses_a_version_conflict_and_installs_nothing
    with_fake_tc do
      with_stubbed_externals do
        x = FakePackage.new("host_x", on_host: true, host_tier: :distro)
        x.define_singleton_method(:installable_versions) {
          [Ver("1.0.0"), Ver("2.0.0")]
        }
        a = FakePackage.new("host_a", on_host: true, host_tier: :distro,
                            dep_list: [Dep("host_x", true, ver: Ver("1.0.0"))])
        b = FakePackage.new("host_b", on_host: true, host_tier: :distro,
                            dep_list: [Dep("host_x", true, ver: Ver("2.0.0"))])
        [x, a, b].each { |p| pkgmgr.register(p) }

        rc, out = run_cli("-s", "host_a", "host_b", "-q")
        assert_equal 1, rc
        assert_match(/Version conflict/, out)
        assert_empty snapshot, "a refused plan installed something"
      end
    end
  end

  # -f builds again what is installed. While it was a removal followed by
  # an install, both halves had to mean the same installation; when they
  # did not, the run announced a removal and then said "already
  # installed" -- twice, for two different reasons.
  def test_s_force_actually_reinstalls
    with_fake_tc do
      with_stubbed_externals do
        pkg = FakePackage.new("foo")
        pkgmgr.register(pkg)
        pkgmgr.install("foo")
        pkgmgr.refresh

        FakePackage.clear_log!
        rc, out = run_cli("-s", "foo", "-f", "-q")

        assert_equal 0, rc
        assert_includes FakePackage.install_log, "foo",
                        "-f reported success without building anything"
        refute_match(/already installed/, out)
      end
    end
  end

  # --- the modes that had no CLI test at all --------------------------

  # -L answers "which stacks do I have", which -l cannot: -l groups
  # BY stack and buries the question under every package in each.
  def test_L_lists_stacks_built_and_not
    with_fake_tc do
      with_stubbed_externals do
        a = Ver("7.7.7")
        b = Ver("8.8.8")

        gcc = FakePackage.new("host_gcc", on_host: true,
                              host_tier: :distro,
                              arch_list: ALL_HOST_ARCHS.values)
        gcc.define_singleton_method(:installable_versions) { [a, b] }
        gcc.define_singleton_method(:default_ver) { a }
        pkgmgr.register(gcc)
        pkgmgr.install("host_gcc", a)
        pkgmgr.refresh

        _, out = run_cli("-L", "-q")
        plain = out.gsub(/\e\[[0-9;]*m/, "")

        assert_match(/gcc-7\.7\.7\s+\[\s*built\s*\]/, plain)
        # Not built is not a fault: the cell is empty, not red.
        assert_match(/^gcc-8\.8\.8\s+\[\s+\]\s+\d+ pkgs/, plain)
        refute_match(/gcc-8\.8\.8.*built/, plain)
      end
    end
  end

  # --print-layout is what CMake asks at every configure. It must
  # print KEY=value and nothing that needs interpreting.
  def test_print_layout_is_machine_readable
    with_fake_tc do
      _, out = run_cli("--print-layout", "-q")
      lines = out.lines.map(&:chomp).reject(&:empty?)
                 .select { |l| l =~ /\A[A-Z_0-9]+=/ }

      keys = lines.map { |l| l.split("=", 2).first }
      for k in %w[ARCH BOARD TCROOT PKGS_TARGET PKGS_NOARCH] do
        assert_includes keys, k, "#{k} is not in --print-layout"
      end

      # Every emitted path must be inside the toolchain being asked
      # about, or CMake builds against a tree nobody created.
      for l in lines.select { |x| x.start_with?("PKGS_") } do
        assert_includes l.split("=", 2).last, TC.to_s
      end
    end
  end

  # --list-installable feeds tooling: one name per line, no decoration.
  def test_list_installable_is_bare_names
    with_fake_tc do
      with_stubbed_externals do
        pkgmgr.register(FakePackage.new("alpha"))
        pkgmgr.register(FakePackage.new("beta"))

        _, out = run_cli("--list-installable", "-q")
        names = out.lines.map { |l| l.split.first }

        assert_includes names, "alpha"
        assert_includes names, "beta"
        refute_match(/\e\[/, out, "decoration in machine-readable output")
      end
    end
  end

  # -D prints the dependency tree, and the whole point is that it
  # shows the transitive ones.
  def test_D_shows_the_transitive_tree
    with_fake_tc do
      with_stubbed_externals do
        pkgmgr.register(FakePackage.new("leaf"))
        pkgmgr.register(FakePackage.new("mid", dep_list: [Dep("leaf", false)]))
        pkgmgr.register(FakePackage.new("top", dep_list: [Dep("mid", false)]))

        _, out = run_cli("-D", "top", "--ascii", "-q")

        assert_match(/top/, out)
        assert_match(/mid/, out, "the direct dependency is missing")
        assert_match(/leaf/, out, "the transitive dependency is missing")
      end
    end
  end

  # --clean takes everything a rebuild would recreate, and leaves the
  # things a rebuild cannot: the prebuilt compilers, and Ruby, which
  # the package manager is running on.
  def test_clean_empties_the_tree_but_spares_ruby
    with_fake_tc do
      with_stubbed_externals do
        pkgmgr.register(FakePackage.new("ordinary"))
        pkgmgr.install("ordinary")

        # Ruby is not a registered package: it is the interpreter the
        # package manager bootstrapped itself with, found on disk. It
        # is protected by name, which is the only handle there is.
        ruby_path = distro_pkgs / "ruby" / "3.4.7"
        FileUtils.mkdir_p(ruby_path)
        pkgmgr.refresh

        rc, _ = run_cli("--clean", "-q")
        assert_equal 0, rc

        assert_empty snapshot.select { |p| p.include?("/ordinary/") },
                     "--clean left an ordinary package behind"
        assert ruby_path.directory?,
               "--clean removed the Ruby it is running on"
      end
    end
  end

  # -S and -U name an ARCH, and an unknown one has to be refused
  # rather than resolved to something nearby.
  def test_S_and_U_refuse_an_unknown_arch
    with_fake_tc do
      for flag in ["-S", "-U"] do
        rc, out = run_cli(flag, "notanarch", "-q")
        refute_equal 0, rc, "#{flag} accepted an arch that does not exist"
        assert_match(/rch/, out, "#{flag} did not say what was wrong")
      end
    end
  end

  # --- -a and -b of the modes about what is installed ------------------

  # The records of the installs a pattern matches, made to say other
  # sources; and the installs whose record still says so.
  def make_stale(pattern)
    for f in Dir.glob("#{TC}/#{pattern}/#{BuildInputs::FILE}") do
      Record.write(f, [["format", BuildInputs::FORMAT],
                       ["recipe", "sha256:other"]])
    end
    pkgmgr.installs_changed!
  end

  def still_stale
    return Dir.glob("#{TC}/*/*/*/pkgs/*/*/#{BuildInputs::FILE}")
              .select { |f| File.read(f).include?("sha256:other") }
              .map { |f| f.delete_prefix("#{TC}/").split("/")[0, 2].join("/") }
              .sort
  end

  # All four installs of a package are stale, and each command line is
  # about its own: what it says, what it rebuilds, and what it leaves.
  def test_check_and_rebuild_are_about_the_target_that_a_and_b_name
    i386, x64 = "tilck-i386/pc", "tilck-x86_64/pc"
    virt, nano = "tilck-riscv64/qemu-virt", "tilck-riscv64/licheerv-nano"
    all = [i386, nano, virt, x64]
    lines = {
      []                                      => [i386],
      ["-a", "x86_64"]                        => [x64],
      ["-a", RV]                              => [virt],
      ["-a", RV, "-b", "licheerv-nano"]       => [nano],
      ["-a", RV, "-b", "ALL"]                 => [virt, nano],
      ["-a", "ALL"]                           => all,
    }
    for flags, about in lines do
      with_fake_tc do
        with_stubbed_externals do
          reset_pkgmgr!
          install_target_spread
          make_stale("*/*/*/pkgs/*/*")
          assert_equal all, still_stale

          assert_equal [2, "NEEDS_REBUILD spread\n"],
                       run_cli("--check-for-updates", *flags, "-q")
          _, out = run_cli("--rebuild", *flags, "-d", "-q")
          assert_equal about, out.scan(/ at (tilck-\S+)\/gcc-/).flatten
                                 .sort_by { |c| about.index(c) || 9 }

          assert_equal 0, run_cli("--rebuild", *flags, "-q").first
          assert_equal all - about, still_stale, flags.join(" ")
          assert_equal [0, ""], run_cli("--check-for-updates", *flags, "-q")
          rc, = run_cli("--check-for-updates", "-a", "ALL", "-q")
          assert_equal about == all ? 0 : 2, rc
        end
      end
    end
  end

  # A board the arch does not have is refused, and said: an exit code
  # alone would read as a check that broke.
  def test_check_for_a_board_of_another_arch_is_refused_in_words
    with_fake_tc do
      assert_equal [1, "ERROR: Unknown board licheerv-nano for i386\n"],
                   run_cli("--check-for-updates", "-b", "licheerv-nano", "-q")
    end
  end

  # Two installs of i386's, by two versions of the cross compiler. The
  # one that GCC_TC_VER does not name is left where it is: it was taken
  # away, and nothing put in its place.
  def test_rebuild_leaves_the_installs_of_another_cross_compiler
    with_fake_tc do
      with_stubbed_externals do
        pkg = FakePackage.new("t")
        pkgmgr.register(pkg)
        old = Coords.target(ARCH, "pc", Ver("12.4.0"))
        here = fake_install(pkg, record: :changed)
        there = fake_install(pkg, at: old, record: :changed)
        for flags in [[], ["-a", "ALL"]] do
          rc, out = run_cli("--rebuild", *flags, "-q")
          assert_equal 0, rc, out
          assert here.directory? && there.directory?, out
          assert_equal [0, ""], run_cli("--check-for-updates", *flags, "-q")
        end
        assert_match(/sha256:not-what/, File.read(there / BuildInputs::FILE))
      end
    end
  end

  # A host tool for one board, rebuilt from the shell of another arch:
  # built for its own board, or it would refuse.
  def test_rebuild_of_a_host_tool_for_one_board
    with_fake_tc do
      with_stubbed_externals do
        tool = FakePackage.new("host_nano", on_host: true, host_tier: :portable,
                               arch_list: ALL_HOST_ARCHS.values,
                               board_list: ["licheerv-nano"])
        pkgmgr.register(tool)
        dir = fake_install(tool, record: :changed)
        assert_equal [0, ""], run_cli("--check-for-updates", "-q")
        rc, out = run_cli("--rebuild", "-a", "ALL", "-q")
        assert_equal 0, rc, out
        refute_match(/sha256:not-what/, File.read(dir / BuildInputs::FILE))
      end
    end
  end

  # An upgrade of every target says which, and what is behind for none
  # is not said; a host tool is upgraded once, in the dry run as well.
  def test_upgrade_is_about_the_target_that_a_and_b_name
    with_fake_tc do
      with_stubbed_externals do
        t = FakePackage.new("t")
        h = FakePackage.new("host_h", on_host: true, host_tier: :portable,
                            arch_list: ALL_HOST_ARCHS.values)
        [t, h].each { |p| pkgmgr.register(p) }
        at = ->(arch, board) {
          Coords.target(ALL_ARCHS[arch], board, FAKE_GCC_VER)
        }
        behind = [at["i386", "pc"], at[RV, "licheerv-nano"]]
        behind.each { |c| fake_install(t, Ver("0.9.0"), at: c) }
        fake_install(h, Ver("0.9.0"))
        new = -> { Dir.glob("#{TC}/*/*/*/pkgs/*/1.0.0").length }

        _, out = run_cli("--upgrade", "-a", RV, "-d", "-q")
        assert_match(/Packages to upgrade: host_h$/, out)
        _, out = run_cli("--upgrade", "-a", "ALL", "-d", "-q")
        assert_equal ["Architecture: i386, board: pc",
                      "Packages to upgrade: host_h, t",
                      "Architecture: riscv64, board: licheerv-nano",
                      "Packages to upgrade: t"],
                     out.scan(/^INFO: ((?:Arch|Pack).*)$/).flatten
        assert_equal 0, new.call

        rc, out = run_cli("--upgrade", "-q")
        assert_equal 0, rc
        refute_match(/Architecture:/, out, "one target needs no label")
        assert_equal 2, new.call
        assert_equal 0, run_cli("--upgrade", "-a", "ALL", "-q").first
        assert_equal 3, new.call
        _, out = run_cli("--upgrade", "-a", RV, "-q")
        assert_match(%r{All packages installed for riscv64/qemu-virt are up},
                     out)
      end
    end
  end

  # --- -f where it means nothing --------------------------------------

  # It was taken and ignored: --rebuild -f reads as if everything were to
  # be built again, and said that all is up to date. A mode that has no
  # use for it refuses it, with -d too, and says what has one.
  def test_f_is_refused_where_it_means_nothing
    with_fake_tc do
      with_stubbed_externals do
        foo = FakePackage.new("foo")
        foo.define_singleton_method(:configurable?) { true }
        pkgmgr.register(foo)
        fake_install(foo, record: :changed)
        modes = %w[--rebuild --upgrade --check-for-updates --autoremove
                   --clean --list-installable --list-inputs --print-layout
                   -l -L -j].map { |m| [m] }
        modes += [[], %w[-C foo], %w[--deps foo]]
        for mode, dry in modes.product([[], %w[-d]]) do
          line = [*mode, "-f", *dry, "-q"]
          before = Bridge.tree
          rc, out = run_cli(*line)
          assert_equal 1, rc, line.to_s
          assert_match(/^ERROR: -f means nothing/, out, line.to_s)
          assert_equal before, Bridge.tree, line.to_s
        end
        assert_match(/builds again what is stale.*-s <pkg> -f/,
                     run_cli("--rebuild", "-f").last)
        for line in [%w[--mark-auto foo], %w[-s foo], %w[-u foo]] do
          assert_equal 0, run_cli(*line, "-f", "-q").first, line.to_s
        end
      end
    end
  end

  # So does one that --needed-by-tilck does not narrow, and nothing is done.
  def test_needed_by_tilck_is_refused_where_it_means_nothing
    with_fake_tc do
      with_stubbed_externals do
        pkgmgr.register(FakePackage.new("foo"))
        fake_install(pkgmgr.get("foo"), record: :changed)
        modes = %w[--autoremove --clean --list-installable --print-layout
                   -l -L -j].map { |m| [m] }
        modes += [[], %w[-C foo], %w[--deps foo], %w[-s foo], %w[-u foo],
                  %w[--mark-auto foo]]
        for mode in modes do
          before = Bridge.tree
          rc, out = run_cli(*mode, "--needed-by-tilck", "-q")
          assert_equal 1, rc, mode.to_s
          assert_match(/^ERROR: --needed-by-tilck is for/, out, mode.to_s)
          assert_equal before, Bridge.tree, mode.to_s
        end
        for mode, rc in { "--check-for-updates" => 2, "--list-inputs" => 0,
                          "--upgrade" => 0, "--rebuild" => 0 } do
          assert_equal rc, run_cli(mode, "--needed-by-tilck", "-q").first, mode
        end
      end
    end
  end

  # --- dry run touches nothing ----------------------------------------

  DESTRUCTIVE = {
    "install"            => ["-s", "spread"],
    "install forced"     => ["-s", "spread", "-f"],
    "install all arches" => ["-s", "spread", "-a", "ALL"],
    "uninstall"          => ["-u", "spread"],
    "uninstall version"  => ["-u", "spread:1.0.0"],
    "uninstall all"      => ["-u", "spread", "-a", "ALL"],
    "clean"              => ["--clean"],
    "upgrade"            => ["--upgrade"],
    "rebuild"            => ["--rebuild"],
    "mark manual"        => ["--mark-manual", "spread"],
    "mark auto"          => ["--mark-auto", "spread"],
    "autoremove"         => ["--autoremove"],
    "default install"    => [],
  }.freeze

  QUESTIONS = {
    "help"              => ["-h"],
    "list"              => ["-l"],
    "stacks"            => ["-L"],
    "dependencies"      => ["-D", "spread"],
    "context"           => ["-j"],
    "installable"       => ["--list-installable"],
    "check for updates" => ["--check-for-updates"],
    "inputs"            => ["--list-inputs"],
    "layout"            => ["--print-layout"],
  }.freeze

  # Every command line that must not write: each destructive mode with
  # -d, and each mode that answers a question.
  ONLY_ASKING = DESTRUCTIVE.to_h { |what, argv|
    ["#{what} -d", argv + ["-d"]]
  }.merge(QUESTIONS).freeze

  # THE rule this file exists to enforce.
  #
  # -d is what you run before doing something you cannot undo, so it
  # has to be trustworthy in every mode, not most of them. -C ignored
  # it outright until this test went looking; the others are checked
  # here so that the next mode to grow a write is caught by the same
  # net rather than by someone's memory.
  #
  # The whole tree is compared, its directories too. This used to look
  # at the files alone and say that a dry run may create an empty
  # directory, because every run made one for each arch before it knew
  # what it was asked, -l and --check-for-updates included.
  def test_every_destructive_mode_touches_nothing_in_dry_run
    for what, argv in ONLY_ASKING do
      with_fake_tc do
        with_stubbed_externals do
          reset_pkgmgr!
          install_target_spread
          # ...and one install nothing needs, marked auto, so that an
          # --autoremove that ignored -d would have something to take.
          pkgmgr.register(FakePackage.new("stray"))
          pkgmgr.install("stray", manual: false)
          # ...and what a stopped build of each left, which the next
          # build removes, and one that is only planned does not.
          for name in %w[spread stray] do
            FileUtils.mkdir_p(TC_STAGING / name / "1.0.0" / "build")
          end
          # ...and what a removal that was killed had still to delete.
          FileUtils.mkdir_p(TC_STAGING / "removed" / "noarch" / "x")
          pkgmgr.refresh
          before = Bridge.tree
          assert_operator before.length, :>, 40

          rc, _ = run_cli(*argv, "-q")

          assert_equal 0, rc, "#{what} failed"
          assert_equal before, Bridge.tree, "#{what} changed the tree"
        end
      end
    end
  end

  # A toolchain that is not there is not made by asking about it: the
  # root Makefile takes the directory for a toolchain that was built.
  # The first install makes all it needs.
  def test_only_an_install_makes_the_tree
    with_fake_tc do
      with_stubbed_externals do
        FileUtils.rm_rf(TC)
        pkgmgr.register(FakePackage.new("spread"))
        for what, argv in ONLY_ASKING do
          rc, _ = run_cli(*argv, "-q")
          assert_equal 0, rc, "#{what} failed"
          refute TC.exist?, "#{what} made the toolchain"
        end

        rc, _ = run_cli("-s", "spread", "-q")
        assert_equal 0, rc
        assert_equal 1, snapshot.length
      end
    end
  end

  # -C runs a package's own configuration tool and rewrites its build
  # configuration, which is exactly the kind of thing -d is for. It
  # ignored the flag entirely.
  def test_reconfigure_honours_dry_run
    with_fake_tc do
      with_stubbed_externals do
        pkg = FakePackage.new("confy")
        pkg.define_singleton_method(:configurable?) { true }
        pkg.define_singleton_method(:configure) { |ver = nil|
          raise "configure ran during a dry run"
        }
        pkgmgr.register(pkg)
        pkgmgr.install("confy")
        pkgmgr.refresh

        rc, out = run_cli("-C", "confy", "-d", "-q")

        assert_equal 0, rc
        assert_match(/Dry run/, out)
      end
    end
  end

  # --- the host world ------------------------------------------------

  # The compiler we build ourselves and the QEMU built with it are
  # expensive and rarely wanted. The system tests exist to prove that
  # the packages Tilck is built FROM build on this machine, so they
  # skip that world -- and --list-installable is what tells them
  # which packages it is.
  def test_list_installable_marks_the_host_world
    with_fake_tc do
      with_stubbed_externals do
        base = FakePackage.new("ordinary")
        gcc = FakePackage.new("host_gcc", on_host: true,
                              host_tier: :distro,
                              arch_list: ALL_HOST_ARCHS.values)
        dep = FakePackage.new("host_only_for_gcc", on_host: true,
                              host_tier: :distro,
                              arch_list: ALL_HOST_ARCHS.values)
        gcc.define_singleton_method(:host_world_root?) { true }
        gcc.define_singleton_method(:dep_list) { [Dep("host_only_for_gcc", true)] }

        [base, gcc, dep].each { |p| pkgmgr.register(p) }

        _, out = run_cli("--list-installable", "-q")
        tags = out.lines.map(&:split).select { |f| f.length == 2 }.to_h

        assert_equal "host-world", tags["host_gcc"]
        assert_equal "host-world", tags["host_only_for_gcc"],
                     "a package only the root needs is part of its world"
        refute_equal "host-world", tags["ordinary"],
                     "an ordinary package was swept into the host world"
      end
    end
  end

  # ...and a package the host world shares with something Tilck needs
  # is NOT part of it. Otherwise the first target package to want zlib
  # would quietly stop being installed by the system tests.
  def test_a_shared_dependency_is_not_host_world
    with_fake_tc do
      with_stubbed_externals do
        shared = FakePackage.new("host_shared", on_host: true,
                                 host_tier: :distro,
                                 arch_list: ALL_HOST_ARCHS.values)
        gcc = FakePackage.new("host_gcc", on_host: true,
                              host_tier: :distro,
                              arch_list: ALL_HOST_ARCHS.values)
        gcc.define_singleton_method(:host_world_root?) { true }
        gcc.define_singleton_method(:dep_list) { [Dep("host_shared", true)] }

        tilck = FakePackage.new("target_thing",
                                dep_list: [Dep("host_shared", true)])

        [shared, gcc, tilck].each { |p| pkgmgr.register(p) }

        refute_includes pkgmgr.host_world_names, "host_shared",
                        "a dependency Tilck also needs was called host-world"
        assert_includes pkgmgr.host_world_names, "host_gcc"
      end
    end
  end

  # --clean leaves what it is told to leave. The system tests wipe the
  # tree to reinstall it, and rebuilding a compiler and a GTK stack to
  # prove that busybox builds is hours spent on a different question.
  def test_clean_can_spare_the_host_world
    with_fake_tc do
      with_stubbed_externals do
        keep = FakePackage.new("host_keeper", on_host: true,
                               host_tier: :distro,
                               arch_list: ALL_HOST_ARCHS.values)
        drop = FakePackage.new("ordinary")
        pkgmgr.register(keep)
        pkgmgr.register(drop)
        pkgmgr.install("host_keeper")
        pkgmgr.install("ordinary")
        pkgmgr.refresh

        kept = keep.get_install_list.find { |i| !i.path.nil? }.path
        pkgmgr.clean(false, except: ["host_keeper"])
        pkgmgr.refresh

        assert kept.directory?, "--clean removed what it was told to keep"
        assert_empty snapshot.select { |p| p.include?("/ordinary/") }
      end
    end
  end

  # --- -l --------------------------------------------------------------  # --- -l --------------------------------------------------------------

  def test_l_shows_every_arch_an_install_exists_for
    with_fake_tc do
      with_stubbed_externals do
        install_target_spread
        _, out = run_cli("-l", "-q")
        plain = out.gsub(/\e\[[0-9;]*m/, "")

        line = plain.lines.find { |l| l.start_with?("spread") }
        refute_nil line, "the package is not listed at all"

        for arch in ["i386", "x86_64", RV] do
          assert_includes line, arch, "#{arch} is missing from the line"
        end
      end
    end
  end

  def test_l_group_by_ver_keeps_the_versions_distinct
    with_fake_tc do
      with_stubbed_externals do
        install_target_spread
        _, out = run_cli("-l", "-g", "ver", "-q")
        plain = out.gsub(/\e\[[0-9;]*m/, "")

        line = plain.lines.find { |l| l.start_with?("spread") }
        assert_includes line, "1.0.0"
      end
    end
  end
end
