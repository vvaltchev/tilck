# SPDX-License-Identifier: BSD-2-Clause
#
# WHAT CMAKE ASKS THE PACKAGE MANAGER, AND ABOUT WHAT.
#
# CMake asks three questions at every configure: is what is installed up
# to date (--check-for-updates), what decides that (--list-inputs), and
# where is it (--print-layout). All are about one target, and the package
# manager takes the target from the environment, which in a configure is
# not where it is: with -DARCH=riscv64 the first question was asked about
# i386, and a stale u-boot was used without a word. So all pass
# PKGMGR_ENV, and all of it. And the first two are about what a build of Tilck
# uses, and no other package of the host: see the end of this file.
#

require_relative 'test_helper'

class TestCMakeAsks < Minitest::Test

  include TestHelper
  include SourceAudit

  # Read when asked: the copies a mutant is judged in have the package
  # manager and not the build system.
  def cmake = File.read(MAIN_DIR / "CMakeLists.txt").gsub(/^\s*#.*$/, "")

  # What the package manager reads of the environment to know the tree
  # and the target it is asked about (early_logic.rb, main.rb).
  # TCROOT_PARENT is only another way to say TCROOT.
  ASKED_ABOUT = %w[TCROOT ARCH BOARD GCC_TC_VER CC CXX].freeze

  def test_every_question_says_what_it_is_about
    asked = cmake.scan(
      /COMMAND\s+([^)]*?\$\{PKGMGR_MAIN\}[^)]*?)\s+RESULT_VARIABLE/
    ).flatten.map { |c| c.split.join(" ") }
    how = "${CMAKE_COMMAND} -E env ${PKGMGR_ENV} ${PKGMGR_RUBY} " \
          "${PKGMGR_MAIN} -q "
    assert_equal [how + "--check-for-updates --needed-by-tilck",
                  how + "--list-inputs --needed-by-tilck",
                  how + "--print-layout"], asked

    # ...and there is no other way it is run.
    assert_equal asked.length, cmake.scan(/COMMAND[^)]*PKGMGR_MAIN/).length
  end

  # The remedy is about the packages that the question was about: who has one
  # small tool to build again is not sent to build six GCCs with it.
  def test_the_remedy_is_about_what_was_asked
    assert_equal ["--upgrade --needed-by-tilck",
                  "--rebuild --needed-by-tilck", "-s <pkg>"],
                 cmake.scan(/run: \$\{BTC_SCRIPT_REL\} (-.*?)\\n/).flatten
  end

  # CMake runs again when what the check was read from changes, and names
  # none of it: only the files that it reads itself.
  def test_cmake_keeps_no_list_of_what_the_check_reads
    named = cmake.scan(/CMAKE_CONFIGURE_DEPENDS\s+([^)]*)\)/).flatten
                 .flat_map(&:split)
    assert_includes named, "${_inputs}"
    ours = named.grep(/scripts|other/)
    assert_equal ["${CMAKE_SOURCE_DIR}/other/toolchain_conf"], ours
  end

  def test_the_environment_is_the_whole_target
    env = cmake[/set\(PKGMGR_ENV\s+([^)]*)\)/, 1].split
    assert_equal ASKED_ABOUT, env.map { |v| v.split("=").first }
    assert env.all? { |v| v.match?(/\A\w+=\$\{\w+\}\z/) }, env.inspect
  end
end

# What --list-inputs says: every file and directory of the repository a
# change of which can make an install of the target stale, and none that
# cannot. CMake runs again when one changes.
class TestWhatTheCheckReads < Minitest::Test

  include TestHelper

  RV = ALL_ARCHS["riscv64"]

  def setup = reset_pkgmgr!

  # The real answer for an install of each of `names` at `arch`, as paths
  # under the repository.
  def inputs_of(names, arch, board: arch.default_board, flags: [])
    with_fake_tc do
      with_real_registry do
        with_context(ARCH: arch, BOARD: board) do
          for n in names do
            fake_install(pkgmgr.get(n))
          end
          rc, out = run_cli("--list-inputs", *flags, "-q")
          assert_equal 0, rc
          lines = out.lines(chomp: true)
          assert_equal lines.uniq.sort, lines
          assert lines.all? { |f| File.exist?(f) }, "CMake would never stop"
          return lines.map { |f| f.delete_prefix("#{MAIN_DIR}/") }
        end
      end
    end
  end

  # With nothing installed: the package manager itself, and its tables.
  def test_the_recipes_and_the_tables_are_always_among_them
    got = inputs_of([], ALL_ARCHS["i386"])
    sources, rest = got.partition { |f| f.start_with?("scripts/pkgmgr/") }
    assert_equal Dir.glob("scripts/pkgmgr/*.rb", base: MAIN_DIR.to_s).sort,
                 sources
    conf = ALL_ARCHS.keys.product(%w[default_ver min_ver]).map { |a, w|
      "other/gcc_tc_conf/#{a}/#{w}"
    }
    assert_equal (conf + %w[other/host_pkg_versions other/pkg_hashes
                            other/pkg_versions other/toolchain_conf]).sort,
                 rest
  end

  # A table read around ConfTables would be missing from the answer, and
  # nobody would see it. What else is named under other/ is a config: a
  # step copies it, so it is a file of the recipe.
  def test_every_table_is_read_through_its_owner
    named = Dir.glob("#{RUBY_SOURCE_DIR}/*.rb").sort.flat_map { |f|
      File.readlines(f, chomp: true).grep(/MAIN_DIR.*["\/]other\b/).map { |l|
        "#{File.basename(f)}: #{l.strip}"
      }
    }
    assert_equal [
      'busybox.rb: CONFIG_FILE = MAIN_DIR / "other" / "busybox.config"',
      'early_logic.rb: path = MAIN_DIR.join("other", *parts)',
      'early_logic.rb: return MAIN_DIR / "other" / "bsp" / ARCH.name / BOARD',
      'package.rb: return MAIN_DIR / "other" / "bsp" / a.name / ' \
        'target_board(a)',
    ], named
  end

  # tcc has a patch per arch, busybox a config and a patch, zlib neither:
  # each adds its own, for the target asked about.
  def test_an_install_adds_what_it_is_compared_with
    dirs = ->(name) {
      pkg = REAL_PACKAGES.find { |p| p.name == name }
      base = "scripts/patches/target_#{name}"
      [base, "#{base}/#{pkg.default_ver}"]
    }
    none = inputs_of([], RV)
    more = ->(names, arch, **kw) { inputs_of(names, arch, **kw) - none }

    assert_equal ["scripts/patches"], more.(%w[zlib], RV)

    busybox, ver = dirs.("busybox")
    patches = Dir.glob("#{ver}/*.diff", base: MAIN_DIR.to_s).sort
    refute_empty patches
    assert_equal ["other/busybox.config", "scripts/patches", busybox, ver,
                  *patches], more.(%w[busybox], RV)

    tcc, ver = dirs.("tcc")
    for arch in ["i386", "riscv64"] do
      patches = Dir.glob("#{ver}/{*,#{arch}/*}.diff", base: MAIN_DIR.to_s)
      assert_equal 2, patches.length
      assert_equal ["scripts/patches", tcc, ver, "#{ver}/#{arch}",
                    *patches].sort, more.(%w[tcc], ALL_ARCHS[arch])
    end

    assert_includes more.(%w[uboot], RV),
                    "other/bsp/riscv64/qemu-virt/u-boot.config"

    # Asked about another target, tcc's of this one adds nothing.
    assert_empty more.(%w[tcc], RV, flags: %w[-a i386])
    assert_equal more.(%w[tcc], RV), more.(%w[tcc], RV, flags: %w[-a ALL])
  end

  # With --needed-by-tilck, as the check: the patches of a host package that no
  # build uses decide nothing, and those of one that a build uses do.
  def test_what_no_build_uses_adds_nothing_to_the_answer_about_a_build
    dirs = ->(files) {
      files.filter_map { |f| f[%r{\Ascripts/patches/([^/]+)\z}, 1] }
    }
    names = %w[host_gcc host_mconf tcc]
    i386 = ALL_ARCHS["i386"]
    all = inputs_of(names, i386)
    asked = inputs_of(names, i386, flags: %w[--needed-by-tilck])
    assert_equal %w[host_gcc host_mconf target_tcc], dirs.(all)
    assert_equal %w[host_mconf target_tcc], dirs.(asked)
    assert_empty (all - asked).grep_v(%r{\Ascripts/patches/host_gcc\b})
    assert_empty asked - all
  end

  # A patch that was not there is in no list made before it: the time of a
  # directory that was listed says so.
  def test_a_patch_that_appears_is_seen
    with_fake_tc do
      pkg = FakePackage.new("t")
      pkgmgr.register(pkg)
      with_fake_patches(pkg) do |dir|
        fake_install(pkg)
        seen = -> {
          pkgmgr.check_inputs([scope]).to_h { |f| [f, File.mtime(f)] }
        }
        # Made long ago, so that a change now is another time.
        settle = -> {
          Dir.glob("#{pkg.patch_root}{,/**/*}").each { |f|
            File.utime(0, 0, f)
          }
          seen.call
        }
        for path in ["a.diff", "i386/b.diff", "i386/c.diff"] do
          before = settle.call
          FileUtils.mkdir_p((dir / path).dirname)
          File.write(dir / path, "x")
          refute_equal before, seen.call.slice(*before.keys), path
        end
        before = settle.call
        root = pkg.patch_root
        assert_equal [root, dir.parent, dir, dir / "a.diff", dir / "i386",
                      dir / "i386" / "b.diff", dir / "i386" / "c.diff"],
                     before.keys.select { |f| f.to_s.start_with?(root.to_s) }
        FileUtils.mkdir_p(dir / "riscv64")
        File.utime(0, 0, dir)
        File.write(dir / "riscv64" / "d.diff", "x")
        assert_equal before, seen.call, "another arch's is nothing to it"
      end
    end
  end

  def test_a_board_of_another_arch_is_refused
    with_fake_tc do
      rc, out = run_cli("--list-inputs", "-b", "licheerv-nano", "-q")
      assert_equal [1, "ERROR: Unknown board licheerv-nano for i386\n"],
                   [rc, out]
    end
  end
end

# The other end of the same: an install that only riscv64 has is looked
# at when the question is about riscv64, and only then.
class TestTheCheckIsAboutOneTarget < Minitest::Test

  include TestHelper

  def test_an_install_of_another_target_is_not_looked_at
    reset_pkgmgr!
    with_fake_tc do
      rv = ALL_ARCHS["riscv64"]
      boot = FakePackage.new("boot", arch_list: [rv],
                                     board_list: ["qemu-virt"])
      pkgmgr.register(boot)
      fake_install(boot, at: Coords.target(rv, "qemu-virt", FAKE_GCC_VER),
                         record: :changed)
      ask = ->(arch, board) {
        with_context(ARCH: arch, BOARD: board) {
          run_cli("--check-for-updates", "-q")
        }
      }
      assert_equal [0, ""], ask.call(ALL_ARCHS["i386"], "pc")
      assert_equal [2, "NEEDS_REBUILD boot\n"], ask.call(rv, "qemu-virt")
      assert_equal [0, ""], ask.call(rv, "licheerv-nano")
    end
  end
end

#
# WHAT A BUILD OF TILCK USES OF THE HOST'S PACKAGES: the few that say
# needed_by_tilck, which are the ones that CMake asks about.
#
# One that the build system begins to use, and that does not say it, would be
# used when it is stale, without a word. One that says it and that nothing uses
# any more would stop a build for nothing. So the two are held to each other:
# what the build system names, and who says it.
#
class TestWhatABuildUsesOfTheHost < Minitest::Test

  include TestHelper
  include SourceAudit

  # Where CMake's files are, and no build directory: a tree can have many.
  TREES = %w[boot common kernel modules other scripts tests tools
             userapps].join(",")

  # The files that CMake reads, and the scripts that it makes from a template.
  def build_system
    return Dir.glob(["{CMakeLists.txt,{#{TREES}}/**/CMakeLists.txt}",
                     "{#{TREES}}/**/*.cmake", "scripts/templates/**/*"],
                    base: MAIN_DIR.to_s)
              .map { |f| MAIN_DIR / f }.select(&:file?).map(&:read)
  end

  # Where the host's packages are: what CMake calls the directories that
  # --print-layout gives it.
  ROOT = /(?:HOST_DIR|PKGMGR_PKGS_HOST)\w*/

  # The packages that `text`, a CMake file or a template, names: by the
  # version, HOST_VER_X, or by the directory, right under one of the roots or
  # under a variable that is set to one. As patterns: there is an ${ARCH} in
  # the name of a cross compiler.
  def named_in(text)
    text = text.gsub(/^\s*#.*$/, "")
    same = text.scan(/\b(\w+)(?:\s+"?\$\{|="?@)#{ROOT}[}@]"?\s*(?:\)|$)/)
    roots = Regexp.union(ROOT, *same.flatten)
    dirs = text.scan(/[$@]\{?#{roots}[}@]?"?\/([^\/\s")]+)/).flatten
    vers = text.scan(/\bHOST_VER_(\w+)/).flatten.map(&:downcase)
    return (dirs + vers).map { |n| n.gsub(/\$\{\w+\}/, "*") }.uniq
  end

  def test_who_is_named_says_it_and_nobody_else
    named = build_system.flat_map { |text| named_in(text) }.uniq
    used = ->(p) { named.any? { |n| File.fnmatch(n, p.pkg_dirname) } }
    hosts = REAL_PACKAGES.select(&:on_host)
    assert_equal hosts.select(&used).map(&:name).sort,
                 hosts.select(&:needed_by_tilck?).map(&:name).sort

    # What is left is no package of the host's: a Ruby, which is the
    # bootstrap's, and scripts that run on any machine.
    others = named.reject { |n|
      hosts.any? { |p| File.fnmatch(n, p.pkg_dirname) }
    }
    assert_equal %w[lcov ruby], others.sort
  end

  def test_a_new_name_is_seen_however_it_is_written
    { "set(D ${HOST_DIR_DISTRO}/tool/${HOST_VER_TOOL}/bin)" => %w[tool],
      "set(D \"${HOST_DIR}/tool\")"                         => %w[tool],
      "set(D ${PKGMGR_PKGS_HOST_PORTABLE}/gcc-${ARCH}-x/1)" => %w[gcc-*-x],
      "set(R ${HOST_DIR})\nset(D ${R}/tool/1)"              => %w[tool],
      "d=\"@HOST_DIR_DISTRO@\"\nx=$d/tool/1\n"              => %w[tool],
      "x=@HOST_DIR@/tool/1\n"                               => %w[tool],
      "ver=\"@HOST_VER_TOOL@\"\n"                           => %w[tool],
      "# ${HOST_DIR}/tool/1\nset(D ${NOARCH_DIR}/tool/1)"   => [],
    }.each { |text, names| assert_equal names, named_in(text), text }
  end
end
