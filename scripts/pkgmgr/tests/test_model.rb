# SPDX-License-Identifier: BSD-2-Clause
#
# THE MODEL, VALIDATED.
#
# A model that is wrong is the broken instrument: everything diffed
# against it looks right, and is not. So before the exhaustive lane
# trusts tests/model/model.rb, this file checks it two ways.
#
# First, against history. Every logic bug the package manager has had
# is a case here, with the answer written by hand from what the bug
# report said was RIGHT -- not from what the code does now. If the
# model cannot get these, it is describing the bugs rather than the
# contract.
#
# Second, on its own terms. select() is total (it never names an
# installation the world does not have), the transitions are
# deterministic, and a dry run changes nothing -- laws the model must
# obey before it can be asked to judge anything else.
#

require_relative 'test_helper'
require_relative 'model/model'

class TestModel < Minitest::Test

  include TestHelper

  I386 = ALL_ARCHS["i386"]
  X64  = ALL_ARCHS["x86_64"]
  RV   = ALL_ARCHS["riscv64"]

  GCC  = Ver("13.3.0")
  A    = Ver("14.4.0")
  B    = Ver("16.2.0")

  # Coordinates the cases talk about.
  def tgt(arch, board = nil)
    Coords.new("tilck-#{arch.name}", board || arch.default_board, "gcc-#{GCC}")
  end

  def stack(v) = Coords.new(HOST_OS_ARCH, nil, "gcc-#{v}")
  def distro   = Coords.new(HOST_OS_ARCH, HOST_DISTRO, nil)

  def inv(arch: I386, board: nil, stack: A, os: "linux", host: "x86_64")
    Model::Inv.new(env_arch: arch, env_board: board, default_stack: stack,
                   host: Host.new(os: os, arch: ALL_ARCHS.fetch(host),
                                  distro: "distro-1.0", cc: "gcc-0.0.0"))
  end

  def reg(*shapes) = Model::Registry.new(shapes)

  def go(registry, world, argv, inv)
    Model.step(registry, world, Model.parse(argv.split), inv)
  end

  def k(*a, **kw) = Model.key(*a, **kw)

  # Every arch has a compiler version in the fake world.
  def setup
    @saved = ALL_ARCHS.transform_values(&:gcc_ver)
    ALL_ARCHS.each_value { |a| a.gcc_ver = GCC }
  end

  def teardown
    @saved.each { |n, v| ALL_ARCHS[n].gcc_ver = v }
  end

  # --- the history ---------------------------------------------------------

  # `-H 14.4.0 -u host_qemu:6.2.0` removed nothing: the filter used
  # `default_cc == "syscc"` as a proxy for "host package", which is
  # false for a :stack one.
  def test_uninstall_in_one_stack_leaves_the_other
    r = reg(Model::Shape.make("host_qemu", :stack, versions: %w[6.2.0]))
    w = Model.world(k("host_qemu", "6.2.0", stack(A)),
                    k("host_qemu", "6.2.0", stack(B)))

    o = go(r, w, "-H 14.4.0 -u host_qemu:6.2.0", inv)
    assert_equal 0, o.rc
    assert_equal Model.world(k("host_qemu", "6.2.0", stack(B))), o.world
  end

  # `-f -s host_qemu:6.2.0` removed 6.2.0 AND 11.1.0: nil passed for
  # the compiler, which the filter read as "any".
  def test_force_rebuilds_one_version_and_keeps_the_other
    r = reg(Model::Shape.make("host_qemu", :stack, versions: %w[6.2.0 11.1.0]))
    w = Model.world(k("host_qemu", "6.2.0", stack(A), record: :changed),
                    k("host_qemu", "11.1.0", stack(A)))

    o = go(r, w, "-f -s host_qemu:6.2.0", inv)
    assert_equal 0, o.rc
    assert_equal Model.world(k("host_qemu", "6.2.0", stack(A), origin: :pinned),
                             k("host_qemu", "11.1.0", stack(A))),
                 o.world
  end

  # `-u zlib` on riscv64 removed qemu-virt AND licheerv-nano: it
  # matched on the arch, which is two thirds of a coordinate.
  def test_uninstall_takes_one_board_only
    r = reg(Model::Shape.make("zlib", :target, arch_list: %w[riscv64]))
    w = Model.world(k("zlib", "1.0.0", tgt(RV, "qemu-virt")),
                    k("zlib", "1.0.0", tgt(RV, "licheerv-nano")))

    o = go(r, w, "-u zlib", inv(arch: RV, board: "qemu-virt"))
    assert_equal Model.world(k("zlib", "1.0.0", tgt(RV, "licheerv-nano"))),
                 o.world
  end

  # --check-for-updates called 22 fresh packages stale: their recipe
  # was rendered at the CURRENT stack instead of at each install's.
  # In the model a record is a property of the key, so the scope's
  # stack cannot reach it -- the case pins that it does not.
  def test_staleness_is_a_property_of_the_install
    r = reg(Model::Shape.make("host_x11", :stack))
    w = Model.world(k("host_x11", "1.0.0", stack(A)),
                    k("host_x11", "1.0.0", stack(B), record: :changed))

    from_a = go(r, w, "--check-for-updates", inv(stack: A))
    from_b = go(r, w, "--check-for-updates", inv(stack: B))

    assert_equal 2, from_a.rc
    assert_equal from_a.out, from_b.out
    assert_equal "NEEDS_REBUILD host_x11", from_a.out

    fresh = Model.world(k("host_x11", "1.0.0", stack(A)),
                        k("host_x11", "1.0.0", stack(B)))
    assert_equal 0, go(r, fresh, "--check-for-updates", inv(stack: B)).rc
  end

  # The host GCC and its maths libraries were built with gcc. With
  # CC=clang the same installs were NEEDS_REBUILD, six GCCs among them:
  # their recipe said the command of the compiler, and so did its
  # digest. The install is one, so its verdict is one, whoever asks;
  # and an install whose steps did change is stale to both.
  def test_the_compiler_of_who_asks_is_no_part_of_the_verdict
    r = reg(Model::Shape.make("host_gcc", :stack_cc, versions: %w[14.4.0]))
    built = Model::Inputs.new(steps: "configure CC=$HOST_CC", files: {},
                              cc: "/usr/bin/gcc")

    for asking in ["/usr/bin/gcc", "/usr/bin/clang-23"] do
      now = built.with(cc: asking)
      w = Model.world(k("host_gcc", "14.4.0", distro,
                        record: Model.judge(built, now)))
      o = go(r, w, "--check-for-updates", inv)
      assert_equal [0, ""], [o.rc, o.out], asking

      now = now.with(steps: "configure --with-more CC=$HOST_CC")
      w = Model.world(k("host_gcc", "14.4.0", distro,
                        record: Model.judge(built, now)))
      o = go(r, w, "--check-for-updates", inv)
      assert_equal [2, "NEEDS_REBUILD host_gcc"], [o.rc, o.out], asking
    end
  end

  # A symbol changed in other/busybox.config, and --rebuild said that
  # every install was built from the sources we have: the recipe names
  # the file, and nothing had its content. busybox is built from it at
  # every target, so every install of it is stale, and is rebuilt
  # where it is.
  def test_a_changed_config_makes_every_install_built_from_it_stale
    r = reg(Model::Shape.make("busybox", :target, arch_list: %w[i386 riscv64]),
            Model::Shape.make("zlib", :target, arch_list: %w[i386 riscv64]))
    built = Model::Inputs.new(steps: "copy busybox.config, make",
                              files: { "busybox.config" => "JOBS is not set" },
                              cc: "gcc")
    now = built.with(files: { "busybox.config" => "JOBS=y" })
    at = [tgt(I386), tgt(RV, "qemu-virt"), tgt(RV, "licheerv-nano")]
    world = ->(verdict) {
      Model.world(*at.map { |c| k("busybox", "1.0.0", c, record: verdict) },
                  k("zlib", "1.0.0", tgt(I386)))
    }

    assert_equal 0, go(r, world.(Model.judge(built, built)),
                       "--check-for-updates -a ALL", inv).rc
    stale = world.(Model.judge(built, now))
    assert_equal "NEEDS_REBUILD busybox",
                 go(r, stale, "--check-for-updates", inv).out
    assert_equal world.(:ok), go(r, stale, "--rebuild -a ALL", inv).world
  end

  # A patch of tcc for riscv64 changed, and tcc was stale everywhere:
  # the record of each install had the patches of every architecture,
  # and i386's was rebuilt for one that is not applied to it. An
  # install is built from its own, and the two of riscv64 are stale.
  def test_a_patch_for_one_arch_makes_that_arch_stale_and_no_other
    r = reg(Model::Shape.make("tcc", :target, arch_list: %w[i386 riscv64]))
    before = { "c2str.diff" => "1", "i386/udiv.diff" => "1",
               "riscv64/reloc.diff" => "1" }
    at = { tgt(I386) => I386, tgt(RV, "qemu-virt") => RV,
           tgt(RV, "licheerv-nano") => RV }
    world = ->(after) {
      inputs = ->(patches, arch) {
        Model::Inputs.new(steps: "make", cc: "gcc",
                          files: Model.applied(patches, arch))
      }
      Model.world(*at.map { |c, arch|
        k("tcc", "1.0.0", c, record: Model.judge(inputs.(before, arch),
                                                 inputs.(after, arch)))
      })
    }
    stale = ->(w) { w.select { |x| x.record == :changed }.map(&:coords) }
    i386, *riscv = at.keys

    assert_empty stale.(world.(before))
    assert_equal riscv, stale.(world.(before.merge("riscv64/reloc.diff" => "2")))
    assert_equal riscv, stale.(world.(before.merge("riscv64/new.diff" => "1")))
    assert_equal [i386], stale.(world.(before.except("i386/udiv.diff")))
    assert_equal at.keys, stale.(world.(before.merge("c2str.diff" => "2")))
  end

  # `-a riscv64 -f -s uboot` from an i386 shell: "requires board
  # qemu-virt" -- board_supported? read the shell's BOARD -- after -f
  # had already removed the install.
  def test_a_board_package_is_rebuilt_through_the_arch_flag
    r = reg(Model::Shape.make("uboot", :target, arch_list: %w[riscv64],
                              board_list: %w[qemu-virt]))
    w = Model.world(k("uboot", "1.0.0", tgt(RV, "qemu-virt"),
                      record: :changed))

    o = go(r, w, "-a riscv64 -f -s uboot", inv(arch: I386, board: "pc"))
    assert_equal 0, o.rc, o.out
    assert_equal Model.world(k("uboot", "1.0.0", tgt(RV, "qemu-virt"))),
                 o.world
  end

  # A stale u-boot, which only riscv64 has: asked from an i386 shell,
  # the check has nothing to say, and nothing to rebuild either, and
  # both are right about what they were asked. CMake asked from the
  # shell's environment, with riscv64 in its own -DARCH, and every such
  # build used the stale one in silence. Who asks says for what.
  def test_the_check_is_about_the_target_it_is_asked_for
    r = reg(Model::Shape.make("uboot", :target, arch_list: %w[riscv64],
                              board_list: %w[qemu-virt]))
    w = Model.world(k("uboot", "1.0.0", tgt(RV, "qemu-virt"),
                      record: :changed))

    shell = inv(arch: I386, board: "pc")
    assert_equal 0, go(r, w, "--check-for-updates", shell).rc
    assert_equal w, go(r, w, "--rebuild", shell).world

    target = inv(arch: RV, board: "qemu-virt")
    o = go(r, w, "--check-for-updates", target)
    assert_equal [2, "NEEDS_REBUILD uboot"], [o.rc, o.out]
    assert_equal Model.world(k("uboot", "1.0.0", tgt(RV, "qemu-virt"))),
                 go(r, w, "--rebuild", target).world
  end

  # -a and -b say for what, from any shell, and were taken and ignored:
  # --rebuild -a riscv64 rebuilt i386's too, and -a ALL covered nothing
  # more than no flag did. Busybox is stale at every target it has, and
  # each question is about the installs of its own.
  def test_a_and_b_say_for_what
    r = reg(Model::Shape.make("busybox", :target, arch_list: %w[i386 riscv64]),
            Model::Shape.make("uboot", :target, arch_list: %w[riscv64],
                              board_list: %w[qemu-virt]))
    i386, virt, nano = tgt(I386), tgt(RV, "qemu-virt"), tgt(RV, "licheerv-nano")
    w = Model.world(*[i386, virt, nano].map { |c|
      k("busybox", "1.0.0", c, record: :changed)
    }, k("uboot", "1.0.0", virt, record: :changed))
    said = ->(world, argv) { go(r, world, argv, inv).out }
    rebuilt = ->(argv) {
      after = go(r, w, argv, inv).world
      after.select { |x| x.record == :ok }.map { |x| [x.name, x.coords] }.to_set
    }
    bb = ->(*at) { at.map { |c| ["busybox", c] } }
    ub = [["uboot", virt]]

    { "" => bb.(i386), "-a riscv64" => bb.(virt) + ub,
      "-a riscv64 -b licheerv-nano" => bb.(nano),
      "-a riscv64 -b ALL" => bb.(virt, nano) + ub,
      "-b ALL" => bb.(i386),
      "-a ALL" => bb.(i386, virt, nano) + ub }.each do |flags, want|
      assert_equal want.to_set, rebuilt.("--rebuild #{flags}"), flags
      names = want.map(&:first).uniq.sort.join(" ")
      assert_equal "NEEDS_REBUILD #{names}",
                   said.(w, "--check-for-updates #{flags}"), flags
    end

    # What i386 needs is no more than its own: a configure for it does
    # not stop for riscv64.
    ours = go(r, w, "--rebuild", inv).world
    assert_equal "", said.(ours, "--check-for-updates")
    assert_equal "NEEDS_REBUILD busybox uboot",
                 said.(ours, "--check-for-updates -a ALL")
  end

  # An upgrade is of one target too, and two targets can need two
  # different things of one package.
  def test_an_upgrade_is_of_the_target_it_is_asked_for
    r = reg(Model::Shape.make("t", :target, versions: %w[2.0.0 1.0.0],
                              arch_list: %w[i386 riscv64]))
    i386, rv = tgt(I386), tgt(RV, "qemu-virt")
    w = Model.world(k("t", "1.0.0", i386), k("t", "1.0.0", rv))
    new_at = ->(argv) {
      go(r, w, argv, inv).world.select { |x| x.ver == Ver("2.0.0") }
                         .map(&:coords).to_set
    }
    assert_equal [i386].to_set, new_at.("--upgrade")
    assert_equal [rv].to_set, new_at.("--upgrade -a riscv64")
    assert_equal [i386, rv].to_set, new_at.("--upgrade -a ALL")
    assert_empty new_at.("--upgrade -a ALL -d")

    w = Model.world(k("t", "1.0.0", i386), k("t", "2.0.0", rv, record: :changed))
    assert_equal "NEEDS_UPGRADE t\nNEEDS_REBUILD t",
                 go(r, w, "--check-for-updates -a ALL", inv).out
  end

  # An install made with GCC_TC_VER=12.4.0 beside the one of 13.3.0, both
  # stale. A run is in one version of the cross compiler: --rebuild took
  # the first away, found the second in the place it would have built in,
  # and said that all went well.
  def test_an_install_of_another_cross_compiler_is_nobody_s_here
    r = reg(Model::Shape.make("t", :target, arch_list: %w[i386]))
    old = Coords.new("tilck-i386", "pc", "gcc-12.4.0")
    w = Model.world(k("t", "1.0.0", old, record: :changed),
                    k("t", "1.0.0", tgt(I386), record: :changed))
    after = Model.world(k("t", "1.0.0", old, record: :changed),
                        k("t", "1.0.0", tgt(I386)))
    for flags in ["", "-a ALL"] do
      assert_equal after, go(r, w, "--rebuild #{flags}", inv).world
      assert_equal 0, go(r, after, "--check-for-updates #{flags}", inv).rc
    end
  end

  # -H says which stack, and was taken and ignored: a --rebuild for GCC 16's
  # built what was stale of GCC 14's too, hours of it. What is in no stack
  # is asked about with any.
  def test_a_stack_says_for_which
    gcc = Model::Shape.make("host_gcc", :stack_cc,
                            versions: %w[14.4.0 16.2.0])
    r = reg(gcc, Model::Shape.make("host_lib", :stack),
            Model::Shape.make("host_tool", :distro),
            Model::Shape.make("t", :target, arch_list: %w[i386]))
    at = ->(a, b, none) {
      Model.world(k("host_gcc", "14.4.0", distro, record: a),
                  k("host_gcc", "16.2.0", distro, record: b),
                  k("host_lib", "1.0.0", stack(A), record: a),
                  k("host_lib", "1.0.0", stack(B), record: b),
                  k("host_tool", "1.0.0", distro, record: none),
                  k("t", "1.0.0", tgt(I386), record: none))
    }
    w = at.(:changed, :changed, :changed)
    { "" => at.(:ok, :ok, :ok), "-H 14.4.0" => at.(:ok, :changed, :ok),
      "-H 16.2.0" => at.(:changed, :ok, :ok) }.each do |flags, want|
      assert_equal want, go(r, w, "--rebuild #{flags}", inv).world, flags
    end

    # ...and the check answers about the same.
    half = at.(:changed, :ok, :ok)
    said = ->(argv) { go(r, half, "--check-for-updates #{argv}", inv).out }
    assert_equal "", said.("-H 16.2.0")
    assert_equal "NEEDS_REBUILD host_gcc host_lib", said.("-H 14.4.0")
    assert_equal "NEEDS_REBUILD host_gcc host_lib", said.("")

    # So it is for what an install of the stack was built with, and is gone.
    r = reg(gcc, Model::Shape.make("host_lib", :stack,
                                   deps: [["host_gcc", nil]]))
    w = Model.world(k("host_lib", "1.0.0", stack(A)))
    said = ->(argv) { go(r, w, "--check-for-updates #{argv}", inv).out }
    assert_equal "NEEDS_INSTALL host_gcc", said.("-H 14.4.0")
    assert_equal "", said.("-H 16.2.0")
  end

  # What is of no arch or board, or is of two: a host tool is every
  # target's, one for a board is that board's, and gnuefi's install for
  # x86_64 is i386's as well, whose UEFI loader is built with it.
  def test_the_installs_of_a_target_that_do_not_have_its_name
    r = reg(Model::Shape.make("host_t", :distro),
            Model::Shape.make("host_nano", :portable,
                              board_list: %w[licheerv-nano]),
            Model::Shape.make("gnuefi", :target, arch_list: %w[i386 x86_64],
                              install_archs: %w[i386 x86_64]))
    port = Coords.new(HOST_OS_ARCH, nil, nil)
    w = Model.world(k("host_t", "1.0.0", distro, record: :changed),
                    k("host_nano", "1.0.0", port, record: :changed),
                    k("gnuefi", "1.0.0", tgt(I386)),
                    k("gnuefi", "1.0.0", tgt(X64), record: :changed))
    { "" => "gnuefi host_t", "-a riscv64" => "host_t",
      "-a riscv64 -b licheerv-nano" => "host_nano host_t",
      "-a ALL" => "gnuefi host_nano host_t" }.each do |flags, names|
      assert_equal "NEEDS_REBUILD #{names}",
                   go(r, w, "--check-for-updates #{flags}", inv).out, flags
    end
  end

  # ...and where the board really is unsupported, nothing is removed
  # first. SPEC: support is checked before -f touches the tree.
  def test_an_unsupported_board_removes_nothing
    r = reg(Model::Shape.make("uboot", :target, arch_list: %w[riscv64],
                              board_list: %w[qemu-virt]))
    w = Model.world(k("uboot", "1.0.0", tgt(RV, "qemu-virt")))

    o = go(r, w, "-f -s uboot", inv(arch: RV, board: "licheerv-nano"))
    assert_equal 1, o.rc
    assert_equal w, o.world
  end

  # The install for one board must not answer "already installed"
  # for the other.
  def test_the_other_board_does_not_count_as_installed
    r = reg(Model::Shape.make("boardy", :target, arch_list: %w[riscv64]))
    w = Model.world(k("boardy", "1.0.0", tgt(RV, "qemu-virt")))

    o = go(r, w, "-s boardy", inv(arch: RV, board: "licheerv-nano"))
    assert_equal 0, o.rc
    assert_equal Model.world(k("boardy", "1.0.0", tgt(RV, "qemu-virt")),
                             k("boardy", "1.0.0", tgt(RV, "licheerv-nano"))),
                 o.world
  end

  # `-s host_stacky` under -H B, installed only at A: builds at B.
  def test_a_stack_package_installs_into_the_named_stack
    r = reg(Model::Shape.make("host_stacky", :stack))
    w = Model.world(k("host_stacky", "1.0.0", stack(A)))

    o = go(r, w, "-H 16.2.0 -s host_stacky", inv(stack: A))
    assert_equal Model.world(k("host_stacky", "1.0.0", stack(A)),
                             k("host_stacky", "1.0.0", stack(B))),
                 o.world
  end

  # -s ALL on i386 skips a riscv64-only package and takes the rest.
  def test_install_all_skips_what_this_arch_cannot_build
    r = reg(Model::Shape.make("universal", :target,
                              arch_list: %w[i386 x86_64 riscv64]),
            Model::Shape.make("rv_only", :target, arch_list: %w[riscv64]),
            Model::Shape.make("gcc-i386-musl", :cross_cc, target_arch: "i386"))
    o = go(r, Model.world, "-s universal -s rv_only -a ALL", inv)

    assert_equal 0, o.rc
    names = o.world.map { |x| [x.name, x.coords.machine] }.to_set
    assert_includes names, ["universal", "tilck-i386"]
    assert_includes names, ["universal", "tilck-riscv64"]
    assert_includes names, ["rv_only", "tilck-riscv64"]
    refute_includes names, ["rv_only", "tilck-i386"]
  end

  # -b is to the board what -a is to the arch: a scope for -s, every
  # board of the arch for ALL; a filter for -u. A board belongs to one
  # arch, so a name the arch does not have, or a name beside -a ALL,
  # is refused before anything is touched.
  def test_install_with_b_ALL_covers_every_board_of_the_arch
    r = reg(Model::Shape.make("t", :target, arch_list: %w[riscv64]),
            Model::Shape.make("gcc-riscv64-musl", :cross_cc,
                              target_arch: "riscv64"))
    o = go(r, Model.world, "-s t -a riscv64 -b ALL",
           inv(arch: I386, board: "pc"))

    assert_equal 0, o.rc, o.out
    at = o.world.select { |x| x.name == "t" }.map { |x| x.coords }.to_set
    assert_equal [tgt(RV, "qemu-virt"), tgt(RV, "licheerv-nano")].to_set, at
  end

  def test_install_at_a_named_board
    r = reg(Model::Shape.make("t", :target, arch_list: %w[riscv64]),
            Model::Shape.make("gcc-riscv64-musl", :cross_cc,
                              target_arch: "riscv64"))
    o = go(r, Model.world, "-s t -b licheerv-nano",
           inv(arch: RV, board: "qemu-virt"))

    assert_equal 0, o.rc, o.out
    at = o.world.select { |x| x.name == "t" }.map { |x| x.coords }
    assert_equal [tgt(RV, "licheerv-nano")], at
  end

  def test_a_board_of_another_arch_is_refused_at_the_door
    r = reg(Model::Shape.make("t", :target))
    w = Model.world(k("t", "1.0.0", tgt(I386, "pc"), record: :changed))

    o = go(r, w, "-s t -b licheerv-nano -f", inv)
    assert_equal 1, o.rc
    assert_equal w, o.world, "refused, so -f removed nothing"

    o = go(r, w, "-s t -a ALL -b pc", inv)
    assert_equal 1, o.rc
    assert_equal w, o.world

    o = go(r, w, "-u t -b licheerv-nano", inv)
    assert_equal 1, o.rc
    assert_equal w, o.world
  end

  def test_uninstall_with_b_selects_boards_of_the_arch_only
    r = reg(Model::Shape.make("t", :target))
    w = Model.world(k("t", "1.0.0", tgt(I386, "pc")),
                    k("t", "1.0.0", tgt(RV, "qemu-virt")),
                    k("t", "1.0.0", tgt(RV, "licheerv-nano")))

    # -b ALL from an i386 shell: i386's boards, which is pc alone.
    o = go(r, w, "-u t -b ALL", inv)
    assert_equal 0, o.rc
    assert_equal [tgt(RV, "qemu-virt"), tgt(RV, "licheerv-nano")].to_set,
                 o.world.map(&:coords).to_set

    o = go(r, w, "-u t -a riscv64 -b ALL", inv)
    assert_equal [tgt(I386, "pc")], o.world.map(&:coords)

    o = go(r, w, "-u t -a riscv64 -b licheerv-nano", inv)
    assert_equal [tgt(I386, "pc"), tgt(RV, "qemu-virt")].to_set,
                 o.world.map(&:coords).to_set

    o = go(r, w, "-u ALL -b ALL", inv(arch: RV, board: "qemu-virt"))
    assert_equal [tgt(I386, "pc")], o.world.map(&:coords)
  end

  # --upgrade installs the new default beside an old DEFAULT install
  # and leaves a pinned one alone.
  def test_upgrade_moves_defaults_and_leaves_pins
    r = reg(Model::Shape.make("multi", :target, versions: %w[2.0.0 1.0.0],
                              arch_list: %w[i386]))
    old_default = Model.world(k("multi", "1.0.0", tgt(I386)))
    pinned = Model.world(k("multi", "1.0.0", tgt(I386), origin: :pinned))

    o = go(r, old_default, "--upgrade", inv)
    assert_equal Model.world(k("multi", "1.0.0", tgt(I386)),
                             k("multi", "2.0.0", tgt(I386))), o.world

    assert_equal pinned, go(r, pinned, "--upgrade", inv).world
  end

  # -f is for -s, -u and the marks. --rebuild took it and ignored it.
  def test_f_is_refused_where_it_means_nothing
    r = reg(Model::Shape.make("t", :target, arch_list: %w[i386]))
    w = Model.world(k("t", "1.0.0", tgt(I386), record: :changed))
    for mode in ["--rebuild", "--upgrade", "--check-for-updates", "",
                 "--autoremove", "--clean", "-C t", "-l"] do
      o = go(r, w, "#{mode} -f", inv)
      assert_equal [1, w], [o.rc, o.world], mode
      assert_match(/-f means nothing/, o.out)
    end
    for mode in ["-s t", "-u t", "--mark-auto t"] do
      assert_equal 0, go(r, w, "#{mode} -f", inv).rc, mode
    end
  end

  # An update of the host's glibc made fourteen host installs stale, six GCCs
  # among them, and no build of Tilck could be configured until all had been
  # built again. A build uses a few small tools of the host, and it is about
  # those, and about what is not the host's, that CMake asks.
  def test_what_no_build_uses_stops_no_build
    r = reg(Model::Shape.make("host_gcc", :stack_cc, versions: [A, B]),
            Model::Shape.make("host_lib", :stack, default_ver: "2.0.0",
                              deps: [["host_dep", nil]]),
            Model::Shape.make("host_dep", :stack),
            Model::Shape.make("host_tool", :distro, needed: true),
            Model::Shape.make("src", :noarch),
            Model::Shape.make("t", :target, arch_list: %w[i386]))
    gcc = [A, B].map { |v| k("host_gcc", v, distro, record: :changed) }
    lib = [["2.0.0", A], ["1.0.0", B]].map { |v, s|
      k("host_lib", v, stack(s))
    }
    w = Model.world(*gcc, *lib)
    said = ->(w, flags = "") {
      o = go(r, w, "--check-for-updates #{flags}", inv)
      [o.rc, o.out]
    }
    assert_equal [2, "NEEDS_REBUILD host_gcc\nNEEDS_INSTALL host_dep"],
                 said.(w)
    assert_equal [0, ""], said.(w, "--needed-by-tilck")

    used = [k("host_tool", "1.0.0", distro, record: :changed),
            k("src", "1.0.0", Coords.new("noarch", nil, nil),
              record: :changed),
            k("t", "1.0.0", tgt(I386), record: :broken)]
    w |= used
    assert_equal [2, "NEEDS_REBUILD host_tool src t"],
                 said.(w, "--needed-by-tilck")

    # ...and the remedy is about the same, with nothing else touched.
    after = go(r, w, "--rebuild --needed-by-tilck", inv).world
    assert_equal w - used + used.map { |x| x.with(record: :ok) }, after
    assert_equal [0, ""], said.(after, "--needed-by-tilck")
    assert_equal said.(Model.world(*gcc, *lib)), said.(after)
  end

  def test_an_upgrade_of_what_a_build_uses_is_of_nothing_else
    r = reg(Model::Shape.make("host_lib", :distro, default_ver: "2.0.0"),
            Model::Shape.make("host_tool", :distro, default_ver: "2.0.0",
                              needed: true))
    w = Model.world(k("host_lib", "1.0.0", distro),
                    k("host_tool", "1.0.0", distro))
    assert_equal "NEEDS_UPGRADE host_tool",
                 go(r, w, "--check-for-updates --needed-by-tilck", inv).out
    after = go(r, w, "--upgrade --needed-by-tilck", inv).world
    assert_equal w | Set[k("host_tool", "2.0.0", distro)], after
    assert_equal "NEEDS_UPGRADE host_lib",
                 go(r, after, "--check-for-updates", inv).out
  end

  def test_what_a_build_uses_is_a_question_of_four_modes
    r = reg(Model::Shape.make("t", :target, arch_list: %w[i386]))
    w = Model.world(k("t", "1.0.0", tgt(I386), record: :changed))
    for mode in ["", "-s t", "-u t", "--autoremove", "--clean", "-l",
                 "--mark-auto t", "--list-installable"] do
      o = go(r, w, "#{mode} --needed-by-tilck", inv)
      assert_equal [1, w], [o.rc, o.world], mode
      assert_match(/--needed-by-tilck means nothing/, o.out)
    end
    for mode in %w[--rebuild --upgrade --list-inputs] do
      assert_equal 0, go(r, w, "#{mode} --needed-by-tilck", inv).rc, mode
    end
  end

  # The check asked for the upgrade as long as the old install was there:
  # after one that went well too, when --upgrade had nothing left to do, and
  # CMake refused to configure until the old one was removed by hand. It is
  # the package that needs it, until its default version is there: from
  # --upgrade, or because somebody asked for that version by name.
  def test_an_upgrade_is_needed_until_the_default_version_is_there
    r = reg(Model::Shape.make("t", :target, default_ver: "2.0.0",
                              arch_list: %w[i386]),
            Model::Shape.make("host_s", :stack, default_ver: "2.0.0"))
    for name, at in { "t" => tgt(I386), "host_s" => stack(A) } do
      old = k(name, "1.0.0", at, mark: :auto)
      said = ->(w) { go(r, w, "--check-for-updates", inv).out }
      assert_equal "NEEDS_UPGRADE #{name}", said.(Set[old])
      after = go(r, Set[old], "--upgrade", inv).world
      assert_equal Set[old, k(name, "2.0.0", at, mark: :auto)], after
      assert_equal "", said.(after)
      assert_equal after, go(r, after, "--upgrade", inv).world
      assert_equal "", said.(Set[old, k(name, "2.0.0", at, origin: :pinned)])

      # A new one that is not whole is not there.
      part = k(name, "2.0.0", at, record: :broken)
      assert_equal "NEEDS_UPGRADE #{name}\nNEEDS_REBUILD #{name}",
                   said.(Set[old, part])
    end

    # One stack is upgraded, and the other is not.
    w = Model.world(k("host_s", "1.0.0", stack(A)),
                    k("host_s", "2.0.0", stack(A)),
                    k("host_s", "1.0.0", stack(B)))
    assert_equal 0, go(r, w, "--check-for-updates -H 14.4.0", inv).rc
    assert_equal "NEEDS_UPGRADE host_s",
                 go(r, w, "--check-for-updates -H 16.2.0", inv).out
  end

  # What is behind is not judged against today's sources, which have let go
  # of it: neither before the upgrade nor after it, here or in another
  # stack. The new one is, and was left out as long as the old one was there.
  def test_an_install_that_is_behind_is_never_stale
    r = reg(Model::Shape.make("host_s", :stack, default_ver: "2.0.0"))
    old = ->(at) { k("host_s", "1.0.0", at, record: :changed) }
    new = ->(record) { k("host_s", "2.0.0", stack(A), record: record) }
    said = ->(w) { go(r, w, "--check-for-updates", inv).out }
    w = Set[old.(stack(A)), old.(stack(B)), new.(:changed)]
    assert_equal "NEEDS_REBUILD host_s", said.(w)
    after = go(r, w, "--rebuild", inv).world
    assert_equal Set[old.(stack(A)), old.(stack(B)), new.(:ok)], after
    assert_equal "", said.(after)

    w = Set[old.(stack(A))]
    assert_equal "NEEDS_UPGRADE host_s", said.(w)
    assert_equal w, go(r, w, "--rebuild", inv).world
  end

  # A cross compiler offers more than one GCC and every one is in use
  # at once, so an install of the one that is not the default -- put
  # there as the default of a GCC_TC_VER=12.4.0 invocation -- is not
  # behind: neither --check-for-updates nor --upgrade touches it. One
  # at a version no longer offered is behind, and is upgraded: once.
  def test_a_cross_compiler_at_an_offered_version_is_not_behind
    r = reg(Model::Shape.make("gcc-i386-musl", :cross_cc,
                              target_arch: "i386",
                              versions: %w[13.3.0 12.4.0]))
    port = Coords.new(HOST_OS_ARCH, nil, nil)
    both = Model.world(k("gcc-i386-musl", "13.3.0", port),
                       k("gcc-i386-musl", "12.4.0", port))
    assert_equal 0, go(r, both, "--check-for-updates", inv).rc
    assert_equal both, go(r, both, "--upgrade", inv).world

    old = Model.world(k("gcc-i386-musl", "11.0.0", port))
    o = go(r, old, "--check-for-updates", inv)
    assert_equal [2, "NEEDS_UPGRADE gcc-i386-musl"], [o.rc, o.out]
    after = go(r, old, "--upgrade", inv).world
    assert_equal Model.world(k("gcc-i386-musl", "11.0.0", port),
                             k("gcc-i386-musl", "13.3.0", port)), after
    assert_equal 0, go(r, after, "--check-for-updates", inv).rc
  end

  # --- ALL and the host world -------------------------------------------

  # The host world in small: a root (as host_qemu is) and what only
  # it needs, beside a target and a host tool the target needs. -s ALL
  # is the target and its tool; with --with-host-packages the root
  # comes at its default and brings what it needs; -u ALL spares the
  # world unless asked, and --clean spares nothing. The flag with a
  # name is refused.
  def test_all_stops_at_the_host_world_unless_asked
    r = reg(Model::Shape.make("t", :target, arch_list: %w[i386],
                              deps: [["host_tool", nil]]),
            Model::Shape.make("host_tool", :portable),
            Model::Shape.make("host_only", :portable),
            Model::Shape.make("host_q", :portable, world_root: true,
                              deps: [["host_only", nil]]))
    assert_equal %w[host_only host_q].sort, r.world_names.sort

    o = go(r, Model.world, "-s ALL", inv)
    assert_equal %w[host_tool t], o.world.map(&:name).sort

    o = go(r, Model.world, "-s ALL --with-host-packages", inv)
    assert_equal %w[host_only host_q host_tool t], o.world.map(&:name).sort
    full = o.world

    o = go(r, Model.world, "-s t --with-host-packages", inv)
    assert_equal 1, o.rc
    assert_match(/applies to ALL/, o.out)

    assert_equal %w[host_only host_q],
                 go(r, full, "-u ALL", inv).world.map(&:name).sort
    assert_empty go(r, full, "-u ALL --with-host-packages", inv).world
    assert_empty go(r, full, "--clean", inv).world
  end

  # The world's roots come at their default version only, even under
  # ALL:ALL, which asks every version of Tilck's packages.
  def test_the_host_world_s_roots_come_at_their_default_only
    r = reg(Model::Shape.make("t", :target, arch_list: %w[i386],
                              versions: %w[1.0.0 2.0.0]),
            Model::Shape.make("host_q", :portable, world_root: true,
                              versions: %w[1.0.0 2.0.0]))
    o = go(r, Model.world, "-s ALL:ALL --with-host-packages", inv)
    assert_equal 0, o.rc
    assert_equal [["host_q", "1.0.0"], ["t", "1.0.0"], ["t", "2.0.0"]],
                 o.world.map { |k| [k.name, k.ver.to_s] }.sort
  end

  # --- marks: manual and auto -------------------------------------------

  # -s marks what it was asked for manual and what it brought in auto;
  # asking for the dependency later makes it manual with nothing built.
  def test_install_marks_the_roots_manual_and_the_rest_auto
    r = reg(Model::Shape.make("a", :target, deps: [["b", nil]],
                              arch_list: %w[i386]),
            Model::Shape.make("b", :target, arch_list: %w[i386]))

    o = go(r, Model.world, "-s a", inv)
    b = { "b" => "1.0.0" }
    assert_equal Model.world(k("a", "1.0.0", tgt(I386), against: b),
                             k("b", "1.0.0", tgt(I386), mark: :auto)),
                 o.world

    again = go(r, o.world, "-s b", inv)
    assert_equal "already installed", again.out
    assert_equal Model.world(k("a", "1.0.0", tgt(I386), against: b),
                             k("b", "1.0.0", tgt(I386))), again.world

    dry = go(r, o.world, "-s b -d", inv)
    assert_equal o.world, dry.world
  end

  # The version a request means is the bound one: asked for beside
  # the root that pins it, the dependency is claimed at the pin.
  def test_asking_for_a_pinned_dependency_claims_the_pinned_version
    r = reg(Model::Shape.make("host_a", :distro,
                              deps: [["host_x", "2.0.0"]]),
            Model::Shape.make("host_x", :distro,
                              versions: %w[1.0.0 2.0.0]))
    w = Model.world(k("host_x", "2.0.0", distro, origin: :pinned,
                                                 mark: :auto))
    o = go(r, w, "-s host_a host_x", inv)
    assert_equal Model.world(k("host_a", "1.0.0", distro,
                               against: { "host_x" => "2.0.0" }),
                             k("host_x", "2.0.0", distro,
                               origin: :pinned)), o.world
  end

  # ...and forced, it is what is at the pin that is built again. The
  # implementation removed the default version too, and did not build it.
  def test_a_forced_dependency_is_the_pinned_version
    r = reg(Model::Shape.make("host_a", :distro,
                              deps: [["host_x", "2.0.0"]]),
            Model::Shape.make("host_x", :distro,
                              versions: %w[1.0.0 2.0.0]))
    a = k("host_a", "1.0.0", distro, against: { "host_x" => "2.0.0" })
    old = k("host_x", "1.0.0", distro, record: :changed)
    w = Model.world(a, old, k("host_x", "2.0.0", distro, origin: :pinned,
                              record: :changed, mark: :auto))
    o = go(r, w, "-s host_a host_x -f", inv)
    assert_equal Model.world(a, old, k("host_x", "2.0.0", distro,
                                       origin: :pinned)), o.world
  end

  # --upgrade: the new version is the user's exactly as much as the
  # old one was.
  def test_upgrade_keeps_the_mark
    r = reg(Model::Shape.make("multi", :target, versions: %w[2.0.0 1.0.0],
                              arch_list: %w[i386]))
    w = Model.world(k("multi", "1.0.0", tgt(I386), mark: :auto))
    assert_equal Model.world(k("multi", "1.0.0", tgt(I386), mark: :auto),
                             k("multi", "2.0.0", tgt(I386), mark: :auto)),
                 go(r, w, "--upgrade", inv).world
  end

  # The default install claims the default set -- one already here as
  # a dependency becomes the user's -- and upgrades what is beside it
  # the way --upgrade does, mark included.
  def test_the_default_install_installs_the_stack_over_its_members
    r = reg(Model::Shape.make("dflt", :target, default: true,
                              arch_list: %w[i386]),
            Model::Shape.make("multi", :target, versions: %w[2.0.0 1.0.0],
                              arch_list: %w[i386]),
            Model::Shape.make("tilck-i386-pc", :target, versions: %w[1],
                              arch_list: %w[i386], board_list: %w[pc],
                              meta: true))
    w = Model.world(k("dflt", "1.0.0", tgt(I386), mark: :auto),
                    k("multi", "1.0.0", tgt(I386), mark: :auto))

    o = go(r, w, "", inv)
    assert_equal Model.world(k("tilck-i386-pc", "1", tgt(I386),
                               against: { "dflt" => "1.0.0" }),
                             k("dflt", "1.0.0", tgt(I386), mark: :auto),
                             k("multi", "1.0.0", tgt(I386), mark: :auto),
                             k("multi", "2.0.0", tgt(I386), mark: :auto)),
                 o.world

    # ...and --upgrade alone claims nothing.
    assert_equal Model.world(k("dflt", "1.0.0", tgt(I386), mark: :auto),
                             k("multi", "1.0.0", tgt(I386), mark: :auto),
                             k("multi", "2.0.0", tgt(I386), mark: :auto)),
                 go(r, w, "--upgrade", inv).world
  end

  # A Tilck stack is made of its members, so a default package added
  # after the stack was installed is installed by the next plain run --
  # as the stack's dependency, :auto -- and the stack itself is not
  # rebuilt. The implementation stopped its walk at the installed
  # stack: the plain run said every default package was installed
  # while --check-for-updates reported the member NEEDS_INSTALL. Found
  # adding host_elfhack to the default set.
  def test_a_member_added_to_an_installed_stack_is_installed
    r = reg(Model::Shape.make("dflt", :target, default: true,
                              arch_list: %w[i386]),
            Model::Shape.make("tilck-i386-pc", :target, versions: %w[1],
                              arch_list: %w[i386], board_list: %w[pc],
                              meta: true))
    w = Model.world(k("tilck-i386-pc", "1", tgt(I386)))

    assert_equal "NEEDS_INSTALL dflt",
                 go(r, w, "--check-for-updates", inv).out

    o = go(r, w, "", inv)
    assert_equal 0, o.rc
    assert_equal Model.world(k("tilck-i386-pc", "1", tgt(I386)),
                             k("dflt", "1.0.0", tgt(I386), mark: :auto)),
                 o.world
    assert_equal 0, go(r, o.world, "--check-for-updates", inv).rc
  end

  # --mark-* selects what -u selects: -a narrows to an arch, ALL
  # leaves the compilers alone unless -f, ruby is never touched, and
  # -d changes nothing.
  def test_mark_follows_the_selection_of_uninstall
    r = reg(Model::Shape.make("zlib", :target, arch_list: %w[i386 riscv64]),
            Model::Shape.make("gcc-i386-musl", :cross_cc, target_arch: "i386"),
            Model::Shape.make("ruby", :distro))
    cc = Coords.new(HOST_OS_ARCH, nil, nil)
    w = Model.world(k("zlib", "1.0.0", tgt(I386)),
                    k("zlib", "1.0.0", tgt(RV)),
                    k("gcc-i386-musl", "13.3.0", cc),
                    k("ruby", "3.4.7", distro))

    o = go(r, w, "--mark-auto zlib -a riscv64", inv)
    assert_equal Model.world(k("zlib", "1.0.0", tgt(I386)),
                             k("zlib", "1.0.0", tgt(RV), mark: :auto),
                             k("gcc-i386-musl", "13.3.0", cc),
                             k("ruby", "3.4.7", distro)), o.world

    plain = go(r, w, "--mark-auto ALL -a ALL", inv)
    assert_equal Model.world(k("zlib", "1.0.0", tgt(I386), mark: :auto),
                             k("zlib", "1.0.0", tgt(RV), mark: :auto),
                             k("gcc-i386-musl", "13.3.0", cc),
                             k("ruby", "3.4.7", distro)), plain.world

    forced = go(r, w, "--mark-auto ALL -a ALL -f", inv)
    assert_equal Model.world(k("zlib", "1.0.0", tgt(I386), mark: :auto),
                             k("zlib", "1.0.0", tgt(RV), mark: :auto),
                             k("gcc-i386-musl", "13.3.0", cc, mark: :auto),
                             k("ruby", "3.4.7", distro)), forced.world

    assert_equal w, go(r, w, "--mark-auto ALL -a ALL -f -d", inv).world
    assert_equal 1, go(r, w, "--mark-auto nothing", inv).rc
  end

  # --autoremove keeps the manual installs and what they need, at the
  # version they need it; an auto install two manual ones could mean
  # is kept both ways.
  def test_autoremove_keeps_the_manual_installs_and_what_they_need
    r = reg(Model::Shape.make("a", :target, deps: [["b", nil]],
                              arch_list: %w[i386]),
            Model::Shape.make("b", :target, arch_list: %w[i386]),
            Model::Shape.make("c", :target, deps: [["d", nil]],
                              arch_list: %w[i386]),
            Model::Shape.make("d", :target, arch_list: %w[i386]))
    w = Model.world(k("a", "1.0.0", tgt(I386)),
                    k("b", "1.0.0", tgt(I386), mark: :auto),
                    k("c", "1.0.0", tgt(I386), mark: :auto),
                    k("d", "1.0.0", tgt(I386), mark: :auto))

    o = go(r, w, "--autoremove", inv)
    assert_equal Model.world(k("a", "1.0.0", tgt(I386)),
                             k("b", "1.0.0", tgt(I386), mark: :auto)),
                 o.world
    assert_equal w, go(r, w, "--autoremove -d", inv).world
    assert_equal "nothing to remove", go(r, o.world, "--autoremove", inv).out
  end

  # The stack compiler needs its libc in the stack it defines, whatever
  # stack is in effect.
  def test_autoremove_asks_a_stack_compiler_at_its_own_stack
    r = reg(Model::Shape.make("host_libc", :stack),
            Model::Shape.make("host_gcc", :stack_cc,
                              versions: %w[14.4.0 16.2.0],
                              deps: [["host_libc", nil]]))
    w = Model.world(k("host_gcc", "16.2.0", distro, origin: :pinned),
                    k("host_libc", "1.0.0", stack(B), mark: :auto),
                    k("host_libc", "1.0.0", stack(A), mark: :auto))
    o = go(r, w, "--autoremove", inv)
    assert_equal Model.world(k("host_gcc", "16.2.0", distro, origin: :pinned),
                             k("host_libc", "1.0.0", stack(B), mark: :auto)),
                 o.world
  end

  def test_autoremove_keeps_every_version_a_dependency_could_mean
    r = reg(Model::Shape.make("host_a", :distro, deps: [["host_x", nil]]),
            Model::Shape.make("host_x", :distro, versions: %w[1.0.0 2.0.0]))
    w = Model.world(k("host_a", "1.0.0", distro),
                    k("host_x", "1.0.0", distro, mark: :auto),
                    k("host_x", "2.0.0", distro, origin: :pinned,
                                                 mark: :auto))
    assert_equal w, go(r, w, "--autoremove", inv).world

    pinned = reg(Model::Shape.make("host_a", :distro,
                                   deps: [["host_x", "2.0.0"]]),
                 Model::Shape.make("host_x", :distro,
                                   versions: %w[1.0.0 2.0.0]))
    assert_equal Model.world(k("host_a", "1.0.0", distro),
                             k("host_x", "2.0.0", distro, origin: :pinned,
                                                          mark: :auto)),
                 go(pinned, w, "--autoremove", inv).world
  end

  # A version conflict installs nothing -- and with -f, removes nothing.
  # SPEC: the conflict is found before the tree is touched.
  def test_a_conflict_touches_nothing_even_with_force
    r = reg(Model::Shape.make("host_a", :distro,
                              deps: [["host_shared", "1.0.0"]]),
            Model::Shape.make("host_b", :distro,
                              deps: [["host_shared", "2.0.0"]]),
            Model::Shape.make("host_shared", :distro,
                              versions: %w[1.0.0 2.0.0]))
    w = Model.world(k("host_a", "1.0.0", distro))

    o = go(r, w, "-f -s host_a -s host_b", inv)
    assert_equal 1, o.rc
    assert_equal w, o.world
  end

  # What is asked for and is there is not built, nor is anything for
  # it: `-s a` with a present and its dep absent installs nothing.
  def test_an_installed_root_asks_for_nothing
    r = reg(Model::Shape.make("host_a", :distro, deps: [["host_b", nil]]),
            Model::Shape.make("host_b", :distro))
    w = Model.world(k("host_a", "1.0.0", distro))

    o = go(r, w, "-s host_a", inv)
    assert_equal w, o.world
    assert_equal "already installed", o.out
  end

  # What is built finds all that it needs, however far: a needs b, which
  # is there, and b needs c, which is not. The implementation stopped at
  # b: a was built with no c; and with a and c both asked for with -f,
  # both were removed and a, the first in the plan, could not be built.
  def test_an_installed_node_does_not_hide_what_a_build_needs
    r = reg(Model::Shape.make("host_a", :distro, deps: [["host_b", nil]]),
            Model::Shape.make("host_b", :distro, deps: [["host_c", nil]]),
            Model::Shape.make("host_c", :distro))
    b = k("host_b", "1.0.0", distro)
    a = k("host_a", "1.0.0", distro, against: { "host_b" => "1.0.0" })
    whole = Model.world(a, b,
                        k("host_c", "1.0.0", distro, mark: :auto))

    assert_equal whole, go(r, Model.world(b), "-s host_a", inv).world
    assert_equal %w[host_c host_a],
                 Model.plan(r, Model.world(b), [["host_a", nil]],
                            Model.scope(inv, Model.parse(%w[-s host_a]),
                                        arch_is_scope: true))[0].map(&:first)

    # Installed, it is not built, and what it lacks is not looked for:
    # --check-for-updates says that.
    w = Model.world(k("host_a", "1.0.0", distro), b)
    assert_equal w, go(r, w, "-s host_a", inv).world
    assert_equal whole, go(r, w, "-s host_a -f", inv).world
    assert_equal "NEEDS_INSTALL host_c",
                 go(r, w, "--check-for-updates", inv).out
  end

  # A package named at two versions -- by name, or by X:ALL -- is
  # installed once per version, in rounds; one plan cannot hold both,
  # since each pins its own dependencies. The implementation planned
  # `-s host_qemu:6.2.0 host_qemu:7.2.0` as one plan in one stack.
  def test_two_versions_of_a_package_are_two_rounds
    r = reg(Model::Shape.make("host_q", :stack, versions: %w[1.0.0 2.0.0],
                              deps: [["host_gcc", nil]]),
            Model::Shape.make("host_gcc", :stack_cc,
                              versions: %w[14.4.0 16.2.0]))
    both = %w[1.0.0 2.0.0].map { |v|
      k("host_q", v, stack(A), origin: :pinned,
                              against: { "host_gcc" => "14.4.0" })
    }.to_set

    o = go(r, Model.world, "-s host_q:1.0.0 host_q:2.0.0", inv)
    assert_equal 0, o.rc, o.out
    assert_equal both, o.world.select { |x| x.name == "host_q" }.to_set

    o = go(r, Model.world, "-s host_q:ALL", inv)
    assert_equal 0, o.rc, o.out
    assert_equal both, o.world.select { |x| x.name == "host_q" }.to_set

    # ALL of a package declaring no versions is its default.
    r2 = reg(Model::Shape.make("t", :target, arch_list: %w[i386]))
    o = go(r2, Model.world, "-s t:ALL", inv)
    assert_equal Model.world(k("t", "1.0.0", tgt(I386))), o.world

    # -C takes one version.
    assert_equal 1, go(r, Model.world, "-C host_q:ALL", inv).rc
  end

  # A pin reaches a dependency: -s host_a installs host_shared at the
  # pinned version, and records it as pinned.
  def test_a_pin_reaches_the_dependency
    r = reg(Model::Shape.make("host_a", :distro,
                              deps: [["host_shared", "2.0.0"]]),
            Model::Shape.make("host_shared", :distro,
                              versions: %w[1.0.0 2.0.0]))

    o = go(r, Model.world, "-s host_a", inv)
    assert_equal Model.world(k("host_a", "1.0.0", distro,
                               against: { "host_shared" => "2.0.0" }),
                             k("host_shared", "2.0.0", distro,
                               origin: :pinned, mark: :auto)),
                 o.world
  end

  # `-u ALL` keeps the cross compilers unless -f, and never takes ruby.
  def test_uninstall_all_keeps_compilers_and_ruby
    r = reg(Model::Shape.make("zlib", :target, arch_list: %w[i386]),
            Model::Shape.make("gcc-i386-musl", :cross_cc, target_arch: "i386"),
            Model::Shape.make("ruby", :distro))
    cc = Coords.new(HOST_OS_ARCH, nil, nil)
    w = Model.world(k("zlib", "1.0.0", tgt(I386)),
                    k("gcc-i386-musl", "13.3.0", cc),
                    k("ruby", "3.4.7", distro))

    plain = go(r, w, "-u ALL", inv)
    assert_equal Model.world(k("gcc-i386-musl", "13.3.0", cc),
                             k("ruby", "3.4.7", distro)), plain.world

    forced = go(r, w, "-u ALL -f", inv)
    assert_equal Model.world(k("ruby", "3.4.7", distro)), forced.world
  end

  # An orphan -- on disk, no package -- goes everywhere it is, unless
  # -a names the arch.
  def test_an_orphan_is_removed_wherever_it_is
    r = reg
    w = Model.world(k("gone", "1.0.0", tgt(I386)), k("gone", "1.0.0", tgt(RV)))
    assert_equal Model.world, go(r, w, "-u gone", inv).world
    assert_equal Model.world(k("gone", "1.0.0", tgt(I386))),
                 go(r, w, "-u gone -a riscv64", inv).world
  end

  # --- the model's own laws ------------------------------------------------

  # select never names what the world does not have.
  def test_select_is_total
    r = reg(Model::Shape.make("zlib", :target, arch_list: %w[i386 riscv64]),
            Model::Shape.make("host_s", :stack))
    w = Model.world(k("zlib", "1.0.0", tgt(I386)),
                    k("zlib", "1.0.0", tgt(RV, "licheerv-nano")),
                    k("host_s", "1.0.0", stack(A)))
    sc = Model.scope(inv, Model.parse([]), arch_is_scope: false)

    for argv in ["-u zlib", "-u zlib -a riscv64", "-u zlib -a ALL",
                 "-u zlib:9.9.9", "-u host_s", "-u host_s -c 16.2.0",
                 "-u ALL", "-u ALL -f", "-u ALL -c 13.3.0", "-u nothing"] do
      picked = Model.select(r, w, Model.parse(argv.split), sc)
      assert picked.subset?(w), "#{argv}: named #{(picked - w).to_a}"
    end
  end

  # Every destructive mode with -d leaves the world as it was.
  def test_dry_run_changes_nothing
    r = reg(Model::Shape.make("zlib", :target, versions: %w[2.0.0 1.0.0],
                              arch_list: %w[i386]),
            Model::Shape.make("host_s", :stack))
    w = Model.world(k("zlib", "1.0.0", tgt(I386)),
                    k("host_s", "1.0.0", stack(A), record: :changed))

    for argv in ["-s zlib -d", "-s zlib -f -d", "-s host_s -d", "-u zlib -d",
                 "-u ALL -d", "-u ALL -f -d", "--upgrade -d", "--clean -d",
                 "-C zlib -d", "-d"] do
      assert_equal w, go(r, w, argv, inv).world, argv
    end
  end

  def test_deterministic
    r = reg(Model::Shape.make("host_a", :distro, deps: [["host_b", nil]]),
            Model::Shape.make("host_b", :distro))
    a = go(r, Model.world, "-s host_a", inv)
    b = go(r, Model.world, "-s host_a", inv)
    assert_equal a, b
  end

  # The parser reads the grammar the exhaustive lane will emit.
  def test_parse
    q = Model.parse(%w[-s foo:1.2.0 -s bar -f -d -a riscv64 -H 16.2.0])
    assert_equal :install, q.mode
    assert_equal [["foo", Ver("1.2.0")], ["bar", nil]], q.targets
    assert q.force && q.dry
    assert_equal RV, q.arch
    assert_equal Ver("16.2.0"), q.stack

    assert_equal [[:all, nil]], Model.parse(%w[-u ALL]).targets
    assert_equal [["x", :all]], Model.parse(%w[-u x:ALL]).targets
    assert_equal :all, Model.parse(%w[-s x -a ALL]).arch
    assert_equal [["gcc-riscv64-musl", nil]],
                 Model.parse(%w[-S riscv64]).targets
    assert_equal :default, Model.parse([]).mode
  end
end

# A version is resolved against what the package declares, or refused
# at the door -- so that `host_qemu:6` means 6.2.0 rather than a
# two-hour build of the compiler for a tarball that does not exist.
class TestModelResolvesVersions < Minitest::Test

  include TestHelper

  def reg(*shapes) = Model::Registry.new(shapes)
  def ctx = Model::Inv.new(env_arch: ALL_ARCHS["i386"], env_board: "pc",
                           default_stack: Ver("14.4.0"),
                           host: Host.env)

  def install(r, argv)
    Model.step(r, Set.new, Model.parse(argv), ctx)
  end

  def test_a_series_names_the_one_release_it_has
    r = reg(Model::Shape.make("q", :stack, versions: %w[6.2.0 7.2.0]))
    o = install(r, %w[-s q:6])
    assert_equal 0, o.rc, o.inspect
    assert_equal [Ver("6.2.0")], o.world.map(&:ver)
  end

  def test_a_version_nobody_offers_is_refused_and_nothing_changes
    r = reg(Model::Shape.make("q", :stack, versions: %w[6.2.0 7.2.0]))
    o = install(r, %w[-s q:9.9.9])
    assert_equal 1, o.rc
    assert_empty o.world
  end

  def test_a_series_with_two_releases_is_refused
    r = reg(Model::Shape.make("q", :stack, versions: %w[6.1.0 6.2.0]))
    assert_equal 1, install(r, %w[-s q:6]).rc
  end

  def test_a_package_declaring_nothing_takes_the_version_as_written
    r = reg(Model::Shape.make("t", :target, arch_list: %w[i386]))
    o = install(r, %w[-s t:3.3.3])
    assert_equal 0, o.rc, o.inspect
    assert_equal [Ver("3.3.3")], o.world.map(&:ver)
  end
end

# --rebuild in the model: a record that does not read :ok is made to,
# in place; a bumped version is --upgrade's; -d moves nothing.
class TestModelRebuild < Minitest::Test

  include TestHelper

  def reg(*shapes) = Model::Registry.new(shapes)
  def ctx = Model::Inv.new(env_arch: ALL_ARCHS["i386"], env_board: "pc",
                           default_stack: Ver("14.4.0"),
                           host: Host.env)
  def tgt = Coords.new("tilck-i386", "pc", "gcc-#{ALL_ARCHS["i386"].gcc_ver}")

  def test_a_changed_record_is_rebuilt_in_place_as_it_was_asked_for
    r = reg(Model::Shape.make("t", :target, arch_list: %w[i386]))
    k = Model.key("t", "1.0.0", tgt, record: :changed, origin: :pinned)
    o = Model.step(r, Set[k], Model.parse(%w[--rebuild]), ctx)
    assert_equal 0, o.rc
    assert_equal [Model.key("t", "1.0.0", tgt, origin: :pinned)], o.world.to_a
  end

  def test_dry_run_moves_nothing
    r = reg(Model::Shape.make("t", :target, arch_list: %w[i386]))
    k = Model.key("t", "1.0.0", tgt, record: :broken)
    o = Model.step(r, Set[k], Model.parse(%w[--rebuild -d]), ctx)
    assert_equal Set[k], o.world
  end

  # One that is not whole, which a killed run leaves: each command on it.
  # The implementation said "already installed", and the check nothing.
  def test_what_each_command_does_with_an_install_that_is_not_whole
    r = reg(Model::Shape.make("t", :target, arch_list: %w[i386]),
            Model::Shape.make("top", :target, arch_list: %w[i386],
                              deps: [["t", nil]]))
    part = Model.key("t", "1.0.0", tgt, record: :broken, origin: :pinned)
    whole = Model.key("t", "1.0.0", tgt, origin: :pinned)
    top = Model.key("top", "1.0.0", tgt, against: { "t" => "1.0.0" })
    go = ->(world, *argv) { Model.step(r, world, Model.parse(argv), ctx) }

    assert_equal "NEEDS_REBUILD t", go.(Set[part], "--check-for-updates").out
    for argv in [%w[-s t], %w[--rebuild], %w[-s t:1.0.0]] do
      assert_equal Set[whole], go.(Set[part], *argv).world, argv.to_s
    end
    # ...for a package that needs it too, and it stays the user's.
    assert_equal Set[whole, top], go.(Set[part], "-s", "top").world
    # But one that is there and needs it is not built for it, and the
    # check says it once.
    assert_equal Set[part, top], go.(Set[part, top], "-s", "top").world
    assert_equal "NEEDS_REBUILD t",
                 go.(Set[part, top], "--check-for-updates").out
    # Forced, it is one asked for anew.
    assert_equal Set[Model.key("t", "1.0.0", tgt)],
                 go.(Set[part], "-s", "t", "-f").world

    # The marks and the removals take it as any other.
    assert_empty go.(Set[part], "-u", "t").world
    assert_equal Set[part.with(mark: :auto)],
                 go.(Set[part], "--mark-auto", "t").world
    assert_empty go.(Set[part.with(mark: :auto)], "--autoremove").world
    assert_equal Set[part], go.(Set[part], "--autoremove").world
  end

  # No upgrade mends it, and none is asked for on its account; one that is
  # not whole at the new version is what the upgrade builds.
  def test_an_upgrade_and_an_install_that_is_not_whole
    r = reg(Model::Shape.make("t", :target, arch_list: %w[i386],
                              versions: %w[2.0.0 1.0.0]))
    old = Model.key("t", "1.0.0", tgt)
    part = ->(v) { Model.key("t", v, tgt, record: :broken, mark: :auto) }
    go = ->(world, *argv) { Model.step(r, world, Model.parse(argv), ctx) }

    assert_equal "NEEDS_REBUILD t",
                 go.(Set[part.("1.0.0")], "--check-for-updates").out
    assert_equal Set[part.("1.0.0")],
                 go.(Set[part.("1.0.0")], "--upgrade").world
    assert_equal "NEEDS_UPGRADE t\nNEEDS_REBUILD t",
                 go.(Set[old, part.("2.0.0")], "--check-for-updates").out
    assert_equal Set[old, Model.key("t", "2.0.0", tgt)],
                 go.(Set[old, part.("2.0.0")], "--upgrade").world
  end

  # Whether an install wants a rebuild is a question about a version that the
  # tree still builds, or already does. Of the others, older or newer,
  # whole or not, nothing is said, and nothing is done to them. Seen from
  # the checkout that had the older one as its default, it is the other way
  # round.
  def test_an_install_at_a_version_that_the_tree_does_not_know
    go = ->(r, world, *argv) { Model.step(r, world, Model.parse(argv), ctx) }
    tree = ->(default) {
      reg(Model::Shape.make("t", :target, arch_list: %w[i386],
                            default_ver: default, deps: [["dep", nil]]),
          Model::Shape.make("dep", :target, arch_list: %w[i386]))
    }
    dep = Model.key("dep", "1.0.0", tgt)
    for record in %i[changed broken] do
      for origin in %i[default pinned] do
        one, two = %w[1.0.0 2.0.0].map { |v|
          Model.key("t", v, tgt, record: record, origin: origin,
                                 against: { "dep" => "1.0.0" })
        }
        ok = ->(k) { k.with(record: :ok) }
        w = Set[one, two, dep]
        for r, all in { tree.("1.0.0") => Set[ok.(one), two, dep],
                        tree.("2.0.0") => Set[one, ok.(two), dep] } do
          assert_equal "NEEDS_REBUILD t", go.(r, w, "--check-for-updates").out
          assert_equal all, go.(r, w, "--rebuild").world
          assert_equal "", go.(r, all, "--check-for-updates").out
        end
      end
    end

    # What only such an install was built against does not have to be there;
    # what the other one needs does.
    old, new = %w[1.0.0 2.0.0].map { |v| Model.key("t", v, tgt) }
    r = tree.("2.0.0")
    assert_equal "", go.(r, Set[old.with(origin: :pinned)],
                         "--check-for-updates").out
    assert_equal "NEEDS_INSTALL dep", go.(r, Set[old, new],
                                          "--check-for-updates").out
  end

  # Of the stack of a compiler that the tree has moved on from nothing is
  # judged, whole or not, and nobody has to put that compiler back. Of one
  # that it builds all is, whichever is in effect.
  def test_a_stack_that_nobody_can_build_is_left_alone
    r = reg(Model::Shape.make("host_gcc", :stack_cc,
                              versions: %w[14.4.0 16.2.0]),
            Model::Shape.make("host_s", :stack, deps: [["host_gcc", nil]]))
    for v, says in [["12.5.0", nil], ["16.2.0", "NEEDS_REBUILD host_s"]] do
      at = Coords.new(HOST_OS_ARCH, nil, "gcc-#{v}")
      for how in %i[changed broken] do
        s = Model.key("host_s", "1.0.0", at, record: how,
                      against: { "host_gcc" => v })
        o = Model.step(r, Set[s], Model.parse(["--check-for-updates"]), ctx)
        assert_equal says || "", o.out.lines(chomp: true).first.to_s, v
        assert_equal says ? 2 : 0, o.rc, v
        next if says
        assert_equal Set[s],
                     Model.step(r, Set[s], Model.parse(["--rebuild"]),
                                ctx).world
      end
    end
  end

  # What an install was built against is gone. If the tree knows the version,
  # it can be put back, and nothing else has to be done. If not, what was
  # built against it is built again with the version there is now: that
  # install, and not what was built against it in its turn, which finds it
  # at the version that it always had. The implementation wanted the old one
  # back, and no command could end that but a forced build.
  def test_what_an_install_was_built_against_is_gone
    r = reg(Model::Shape.make("app", :target, arch_list: %w[i386],
                              deps: [["top", nil]]),
            Model::Shape.make("top", :target, arch_list: %w[i386],
                              deps: [["dep", nil]]),
            Model::Shape.make("dep", :target, arch_list: %w[i386],
                              default_ver: "2.0.0"))
    go = ->(world, *argv) { Model.step(r, world, Model.parse(argv), ctx) }
    said = ->(w) { go.(w, "--check-for-updates").out }
    dep = ->(v) { Model.key("dep", v, tgt, mark: :auto) }
    top = ->(v) { Model.key("top", "1.0.0", tgt, against: { "dep" => v }) }
    app = Model.key("app", "1.0.0", tgt, against: { "top" => "1.0.0" })

    # With the old one there, whatever else is, nothing is needed.
    assert_equal "", said.(Set[app, top.("1.0.0"), dep.("1.0.0"),
                              dep.("2.0.0")])
    # Gone, and unknown: top is built again, with the new one, which is put
    # in first where it is not there.
    whole = Set[app, top.("2.0.0"), dep.("2.0.0")]
    for w in [Set[app, top.("1.0.0"), dep.("2.0.0")],
              Set[app, top.("1.0.0")]] do
      assert_equal "NEEDS_REBUILD top", said.(w)
      assert_equal whole, go.(w, "--rebuild").world
    end
    # Gone, and known: it is installed again, and nothing is built again.
    w = Set[app, top.("2.0.0")]
    assert_equal "NEEDS_INSTALL dep", said.(w)
    assert_equal w, go.(w, "--rebuild").world
    back = Model.key("dep", "2.0.0", tgt)
    assert_equal w + [back], go.(w, "-s", "dep").world
    assert_equal "", said.(w + [back])
  end

  # -u of what others were built against, with none of the ways out taken by
  # itself. top names dep, and app names top. The implementation removed dep
  # and said nothing.
  def test_u_asks_about_what_was_built_against_it
    r = reg(Model::Shape.make("app", :target, arch_list: %w[i386],
                              deps: [["top", nil]]),
            Model::Shape.make("top", :target, arch_list: %w[i386],
                              deps: [["dep", nil]]),
            Model::Shape.make("dep", :target, arch_list: %w[i386],
                              default_ver: "2.0.0"))
    go = ->(world, argv, answer = nil) {
      Model.step(r, world, Model.parse(argv.split).with(answer: answer), ctx)
    }
    dep = ->(v) { Model.key("dep", v, tgt, mark: :auto) }
    top = ->(v) { Model.key("top", "1.0.0", tgt, against: { "dep" => v }) }
    app = Model.key("app", "1.0.0", tgt, against: { "top" => "1.0.0" })
    old, now = "1.0.0", "2.0.0"
    w = Set[app, top.(old), dep.(old)]
    at = "at #{tgt}"
    said = "breaks top:1.0.0 #{at}; through them app:1.0.0 #{at}; "

    # Nobody to ask, or "nothing": nothing, and the exit code says so.
    for answer in [nil, :nothing] do
      o = go.(w, "-u dep:1.0.0", answer)
      assert_equal [1, w, "#{said}can be built again"], [o.rc, o.world, o.out]
    end
    # Built again, against today's, which is put in first; app is not.
    o = go.(w, "-u dep:1.0.0", :rebuild)
    assert_equal [0, Set[app, top.(now), dep.(now)]], [o.rc, o.world]
    # Removed too, and what was built against that.
    o = go.(w, "-u dep:1.0.0", :remove)
    assert_equal [0, Set[]], [o.rc, o.world]
    # -f does it and tells; -d tells.
    o = go.(w, "-u dep:1.0.0 -f")
    assert_equal [0, Set[app, top.(old)]], [o.rc, o.world]
    assert_match(/\Abreaks top/, o.out)
    o = go.(w, "-u dep:1.0.0 -d")
    assert_equal [0, w, "#{said}can be built again"], [o.rc, o.world, o.out]

    # Of today's nothing else can be used: there it is no answer.
    w = Set[top.(now), dep.(now)]
    o = go.(w, "-u dep", :rebuild)
    assert_equal [1, w], [o.rc, o.world]
    assert_match(/cannot be built again/, o.out)

    # Nobody is asked about what goes too, in the same line or by ALL; nor
    # about one that finds what it needs, that does not say what it was built
    # against, or that is not whole.
    w = Set[app, top.(old), dep.(old)]
    for argv in ["-u dep:1.0.0 top app", "-u ALL"] do
      assert_equal [0, Set[], ""], go.(w, argv).then { |x|
        [x.rc, x.world, x.out]
      }, argv
    end
    for x in [top.(now), Model.key("top", "1.0.0", tgt),
              top.(old).with(record: :broken)] do
      w = Set[x, dep.(old), dep.(now)]
      o = go.(w, "-u dep:1.0.0")
      assert_equal [0, w - [dep.(old)], ""], [o.rc, o.world, o.out], x.to_s
    end
  end

  # ...and a stack is asked about by nobody: it was built against nothing.
  # One at a version that the tree does not know is, but it cannot be built
  # again; and neither can one whose recipe pins what goes.
  def test_who_can_be_built_again_and_who_is_not_asked_about
    r = reg(Model::Shape.make("bb", :target, default: true,
                              arch_list: %w[i386]),
            Model::Shape.make("tilck-i386-pc", :target, versions: %w[1],
                              arch_list: %w[i386], board_list: %w[pc],
                              meta: true),
            Model::Shape.make("host_t", :distro, default_ver: "2.0.0",
                              deps: [["host_x", "1.0.0"]]),
            Model::Shape.make("host_x", :distro,
                              versions: %w[1.0.0 2.0.0],
                              default_ver: "2.0.0"))
    go = ->(world, argv, answer = nil) {
      Model.step(r, world, Model.parse(argv.split).with(answer: answer), ctx)
    }
    list = Model.key("tilck-i386-pc", "1", tgt, against: { "bb" => "1.0.0" })
    w = Set[list, Model.key("bb", "1.0.0", tgt)]
    o = go.(w, "-u bb")
    assert_equal [0, Set[list], ""], [o.rc, o.world, o.out]

    distro = Coords.new(HOST_OS_ARCH, HOST_DISTRO, nil)
    x = Model.key("host_x", "1.0.0", distro)
    for v in %w[1.0.0 2.0.0] do
      w = Set[x, Model.key("host_t", v, distro,
                           against: { "host_x" => "1.0.0" })]
      o = go.(w, "-u host_x:1.0.0", :rebuild)
      assert_equal [1, w], [o.rc, o.world], v
      assert_match(/\Abreaks host_t.*cannot be built again/, o.out, v)
      assert_equal Set[], go.(w, "-u host_x:1.0.0", :remove).world, v
    end
  end

  # A Tilck stack is a list of packages: a member at any version will do,
  # and one that is gone is missing. Its own record says 1.0.0.
  def test_a_stack_needs_its_members_at_whichever_version_is_there
    r = reg(Model::Shape.make("bb", :target, default: true,
                              arch_list: %w[i386], default_ver: "2.0.0"),
            Model::Shape.make("tilck-i386-pc", :target, versions: %w[1],
                              arch_list: %w[i386], board_list: %w[pc],
                              meta: true))
    list = Model.key("tilck-i386-pc", "1", tgt, against: { "bb" => "1.0.0" })
    go = ->(world, *argv) { Model.step(r, world, Model.parse(argv), ctx) }
    said = ->(w) { go.(w, "--check-for-updates").out }
    assert_equal "", said.(Set[list, Model.key("bb", "2.0.0", tgt)])
    assert_equal "", said.(Set[list, Model.key("bb", "1.0.0", tgt,
                                               origin: :pinned)])
    assert_equal "NEEDS_INSTALL bb", said.(Set[list])
    # ...and holds whichever is there from --autoremove.
    w = Set[list, Model.key("bb", "2.0.0", tgt, mark: :auto)]
    assert_equal w, go.(w, "--autoremove").world
  end

  # A version that the package offers, or at which another one pins it, is
  # known beside the default, and each is judged by itself.
  def test_every_version_that_the_tree_knows_is_judged
    r = reg(Model::Shape.make("host_q", :distro, versions: %w[3.0.0 1.0.0],
                              deps: [["host_x", "0.5.0"]]),
            Model::Shape.make("host_x", :distro))
    distro = Coords.new(HOST_OS_ARCH, HOST_DISTRO, nil)
    w = { "host_q" => %w[3.0.0 1.0.0 2.0.0], "host_x" => %w[1.0.0 0.5.0 2.0.0] }
        .flat_map { |n, vs|
      vs.map { |v|
        Model.key(n, v, distro, record: :changed, origin: :pinned)
      }
    }.to_set
    after = Model.step(r, w, Model.parse(%w[--rebuild]), ctx).world
    left = after.select { |k| k.record == :changed }.map { |k| [k.name, k.ver] }
    assert_equal [["host_q", Ver("2.0.0")], ["host_x", Ver("2.0.0")]], left.sort
  end

  # Of what an install that is not whole was built against, two versions
  # there and no word of which: a whole one is not touched before somebody
  # says, and this one is built against the default.
  def test_one_that_is_not_whole_is_never_refused
    r = reg(Model::Shape.make("dep", :target, arch_list: %w[i386],
                              versions: %w[2.0.0 1.0.0]),
            Model::Shape.make("t", :target, arch_list: %w[i386],
                              deps: [["dep", nil]]))
    deps = [Model.key("dep", "1.0.0", tgt, origin: :pinned),
            Model.key("dep", "2.0.0", tgt)]
    for record, rc in { changed: 1, broken: 0 } do
      k = Model.key("t", "1.0.0", tgt, record: record)
      o = Model.step(r, Set[k, *deps], Model.parse(%w[--rebuild]), ctx)
      assert_equal rc, o.rc, o.out
    end
  end

  def test_a_bumped_version_is_not_a_rebuild
    r = reg(Model::Shape.make("t", :target, arch_list: %w[i386],
                              versions: %w[2.0.0], default_ver: "2.0.0"))
    k = Model.key("t", "1.0.0", tgt, record: :changed, origin: :default)
    o = Model.step(r, Set[k], Model.parse(%w[--rebuild]), ctx)
    assert_equal Set[k], o.world, "an upgrade candidate was rebuilt in place"
  end
end

# A gcc installed as the default of its own stack is not an upgrade
# candidate from another stack's scope: it is that stack.
class TestModelStackCompilerNeverUpgrades < Minitest::Test

  include TestHelper

  def test_a_default_gcc_of_another_stack_is_left_alone
    r = Model::Registry.new([Model::Shape.make("host_gcc", :stack_cc,
                                               versions: %w[12.5.0 14.4.0],
                                               default_ver: "14.4.0")])
    inv = Model::Inv.new(env_arch: ALL_ARCHS["i386"], env_board: "pc",
                         default_stack: Ver("14.4.0"),
                         host: Host.env)
    c = Coords.new(HOST_OS_ARCH, HOST_DISTRO, nil)
    k = Model.key("host_gcc", "12.5.0", c, origin: :default)

    o = Model.step(r, Set[k], Model.parse(%w[--check-for-updates]), inv)
    assert_equal 0, o.rc, o.out
    o = Model.step(r, Set[k], Model.parse(%w[--upgrade]), inv)
    assert_equal Set[k], o.world
  end
end

# A rebuild puts a dependency the recipe has grown in first.
class TestModelRebuildPlansItsDependencies < Minitest::Test

  include TestHelper

  def ctx = Model::Inv.new(env_arch: ALL_ARCHS["i386"], env_board: "pc",
                           default_stack: Ver("14.4.0"),
                           host: Host.env)
  def tgt = Coords.new("tilck-i386", "pc", "gcc-#{ALL_ARCHS["i386"].gcc_ver}")

  def test_a_missing_dependency_is_installed_and_the_install_rebuilt
    r = Model::Registry.new([
      Model::Shape.make("top", :target, arch_list: %w[i386],
                        deps: [["base", nil]]),
      Model::Shape.make("base", :target, arch_list: %w[i386]),
    ])
    k = Model.key("top", "1.0.0", tgt, record: :changed)
    o = Model.step(r, Set[k], Model.parse(%w[--rebuild]), ctx)
    assert_equal 0, o.rc, o.out
    assert_equal [["base", Ver("1.0.0")], ["top", Ver("1.0.0")]],
                 o.world.map { |x| [x.name, x.ver] }.sort
    assert o.world.all? { |x| x.record == :ok }
  end

  # ...and one that is gone from behind a dependency that is there. The
  # implementation rebuilt top without it.
  def test_what_is_missing_behind_a_dependency_is_installed_too
    r = Model::Registry.new([
      Model::Shape.make("top", :target, arch_list: %w[i386],
                        deps: [["mid", nil]]),
      Model::Shape.make("mid", :target, arch_list: %w[i386],
                        deps: [["base", nil]]),
      Model::Shape.make("base", :target, arch_list: %w[i386]),
    ])
    w = Set[Model.key("top", "1.0.0", tgt, record: :changed),
            Model.key("mid", "1.0.0", tgt)]
    o = Model.step(r, w, Model.parse(%w[--rebuild]), ctx)
    assert_equal 0, o.rc, o.out
    assert_equal %w[base mid top], o.world.map(&:name).sort
    assert o.world.all? { |x| x.record == :ok }
  end
end
