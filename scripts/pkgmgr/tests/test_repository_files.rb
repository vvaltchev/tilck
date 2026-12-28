# SPDX-License-Identifier: BSD-2-Clause
#
# THE CONFIGS: files of the repository a recipe copies in, as part of
# what an install was built from.
#
# A step has the name of the file, "$SRC/other/busybox.config", and so
# has the digest of the recipe: with a symbol changed in it, --rebuild
# said that every install was built from the sources we have. The
# content is recorded now, as a patch's is. What finds the files in the
# steps is tested in test_recipe.rb, and every way a record can have
# come to be in tests/exhaustive/records.rb; here are the packages that
# read one, the records from before, and -C, which builds an install
# again from another config.
#

require_relative 'test_helper'

class TestRepositoryFilesOfTheRegistry < Minitest::Test

  include TestHelper

  # Which package reads what, at the target it is for. A recipe that
  # starts reading a file shows up here.
  READ = {
    "busybox" => ["other/busybox.config"],
    "uboot"   => ["other/bsp/riscv64/qemu-virt/u-boot.config"],
  }.freeze

  def each_real_package
    with_real_registry do
      for name in %w[i386 riscv64] do
        sc = scope.with(arch: ALL_ARCHS[name],
                        board: ALL_ARCHS[name].default_board)
        for p in REAL_PACKAGES do
          b = p.at(sc)
          yield b if b.supported?
        end
      end
    end
  end

  def test_the_packages_that_read_a_file_of_the_repository
    seen = {}
    each_real_package { |b|
      read = b.repository_files.map { |f| f.relative_path_from(MAIN_DIR).to_s }
      seen[b.name] = read if !read.empty?
      assert b.repository_files.all?(&:file?), "#{b.name}: #{read}"
      assert_equal b.patch_files + b.repository_files, b.build_files
    }
    assert_equal READ, seen
  end

  # ...each keeps its copy, for the records that do not say it.
  def test_each_of_them_keeps_the_copy_it_was_built_from
    each_real_package { |b|
      for f in b.repository_files do
        refute_nil b.kept_copy(f, Pathname("/install")), b.name
      end
    }
  end

  # A file said to be of no consequence is one the recipe does read: an
  # exemption that outlives its subject would hide the next one.
  def test_an_incidental_file_is_one_the_recipe_reads
    seen = []
    each_real_package { |b|
      next if b.incidental_files.empty?
      seen << b.name
      read = Recipe.repository_files(b.build_steps).map { |f| MAIN_DIR / f }
      assert_empty b.incidental_files - read, b.name
    }
    assert_equal ["host_mconf"], seen.uniq
  end

  def test_a_directory_of_the_repository_is_refused
    pkg = FakePackage.new("dirty")
    pkg.define_singleton_method(:build_steps) { |v = nil|
      [Recipe::Copy.new(from: "$SRC/other", to: "x")]
    }
    e = assert_raises(Recipe::Error) { bound(pkg).build_files(Ver("1.0.0")) }
    assert_match(/\Adirty: a step reads .*\/other, a directory/, e.message)
  end

  # kconfig sets aside the .config it was given only when it has
  # something to change in it.
  def test_the_copy_u_boot_keeps
    uboot = REAL_PACKAGES.find { |p| p.name == "uboot" }
    Dir.mktmpdir do |d|
      dir = Pathname(d)
      assert_equal dir / ".config", uboot.kept_copy(:any, dir)
      FileUtils.touch(dir / ".config.old")
      assert_equal dir / ".config.old", uboot.kept_copy(:any, dir)
    end
  end
end


#
# An install whose record is of format 5 says nothing of the config:
# the copy it keeps does.
#
class TestConfigsBeforeTheRecordSaidThem < Minitest::Test

  include TestHelper

  BI = BuildInputs

  def setup = reset_pkgmgr!

  def steps = [Recipe::Copy.new(from: "$SRC/other/a", to: "a")]
  def recipe = "recipe: #{Recipe.digest(steps)}\n"
  def file = MAIN_DIR / "other" / "a"

  def restated(record, copies)
    return BI.restate("format: 5\n" + record, steps, former: {}, copies: copies,
                      patch_dirs: [MAIN_DIR / "none"]) { [] }
  end

  def test_the_copy_says_what_the_record_does_not
    Dir.mktmpdir do |d|
      copy = Pathname(d) / "copy"
      File.write(copy, "content\n")
      patch = "file: $SRC/p.diff sha256:1\n"
      assert_equal "format: #{BI::FORMAT}\n" + recipe + patch +
                   "file: $SRC/other/a #{BI.digest_file(copy)}\n",
                   restated(recipe + patch, { file => copy })
      assert_equal "format: #{BI::FORMAT}\n" + recipe +
                   "file: $SRC/other/a missing\n",
                   restated(recipe, { file => Pathname(d) / "gone" })
      said = "file: $SRC/other/a sha256:2\n"
      assert_equal "format: #{BI::FORMAT}\n" + recipe + said,
                   restated(recipe + said, { file => copy }),
                   "what the record says stands"
    end
  end

  # The installs of busybox as they were when this was found: no word of
  # the config in the record, which names the patches alone, and the
  # config in the install. Each is current while its copy is the file,
  # and stale at its own coordinates when it is not.
  def test_busybox_is_judged_by_its_config
    with_fake_tc do
      bb = REAL_PACKAGES.find { |p| p.name == "busybox" }
      pkgmgr.register(bb)
      at = [["i386", "pc"], ["riscv64", "qemu-virt"],
            ["riscv64", "licheerv-nano"]].map { |a, b|
        Coords.target(ALL_ARCHS[a], b, FAKE_GCC_VER)
      }
      config = File.read(BusyBoxPackage::CONFIG_FILE)
      for c in at do
        dir = fake_install(bb, at: c)
        kv = Record.read(dir / BI::FILE)
        configs, patches = kv["file"].partition { |l|
          l.match?(/busybox\.config sha256:/)
        }
        assert_equal 1, configs.length
        Record.write(dir / BI::FILE, [["format", 5], ["recipe", kv["recipe"]],
                                      ["file", patches]])
        File.write(dir / ".config", config)
      end
      states = -> {
        pkgmgr.world.of("busybox").to_h { |i|
          [i.coords, bound(bb).build_inputs_state_of(i)]
        }
      }
      assert_equal at.to_h { |c| [c, :ok] }, states.call

      other = bb.at(scope).pkg_dir_at(at[1]) / bound(bb).default_ver.to_s
      File.write(other / ".config", config.sub("=y", "=n"))
      assert_equal({ at[0] => :ok, at[1] => :changed, at[2] => :ok },
                   states.call)
      FileUtils.rm(other / ".config")
      assert_equal :changed, states.call[at[1]], "no copy, no word for it"
    end
  end
end


#
# -C: an install built again in place, from a config edited by hand.
# Its record says that config, whether it became the repository's or
# not.
#
class TestReconfiguredInstall < Minitest::Test

  include TestHelper

  BI = BuildInputs

  def setup = reset_pkgmgr!

  def test_a_record_is_made_to_say_the_other_content
    f = MAIN_DIR / "other" / "a"
    rest = "source: a.tgz git:2\nsyslib: /lib/x sha256:3\n"

    text = "format: 6\nrecipe: sha256:0\n" \
           "file: $SRC/other/a sha256:old\n" \
           "file: $SRC/z.diff sha256:1\n" + rest
    assert_equal "format: 6\nrecipe: sha256:0\n" \
                 "file: $SRC/z.diff sha256:1\n" \
                 "file: $SRC/other/a sha256:new\n" + rest,
                 BI.with_file(text, f, "sha256:new")

    # An older record keeps its format, which says how its digest was
    # computed, whichever way it was spelled.
    for text in ["format: 5\nrecipe: sha256:0\n",
                 "recipe sha256:0\nformat 5\n"] do
      assert_equal "format: 5\nrecipe: sha256:0\n" \
                   "file: $SRC/other/a sha256:new\n",
                   BI.with_file(text, f, "sha256:new")
    end
  end

  # -C uboot, in a repository and a toolchain of the test's: menuconfig
  # leaves the config with one more symbol, and make sets aside the
  # .config it is given and writes one of its own, or fails, or is stopped
  # by what `make` names. `answer` is what is typed at "Update u-boot.config
  # with the new config?". Yields the install, its record's verdict before
  # and after, and whether it was whole while make ran.
  def reconfigured(answer, record: ->(text) { text }, make: true)
    with_fake_tc do
      Dir.mktmpdir("pkgmgr-src-") do |src|
        with_context(MAIN_DIR: Pathname(src)) do
          with_real_registry do
            rv = scope.with(arch: ALL_ARCHS["riscv64"], board: "qemu-virt")
            uboot = pkgmgr.get("uboot").at(rv)
            fake_install(pkgmgr.get("host_ncurses"))
            cc = fake_install(pkgmgr.get("gcc-riscv64-musl"))
            FileUtils.mkdir_p(cc / "bin")
            FileUtils.mkdir_p(uboot.uboot_config.dirname)
            File.write(uboot.uboot_config, "CONFIG_A=y\n")
            dir = fake_install(pkgmgr.get("uboot"), at: uboot.coords)
            File.write(dir / ".config", "# by make\nCONFIG_A=y\n")
            File.write(dir / ".config.old", "CONFIG_A=y\n")
            f = dir / BI::FILE
            File.write(f, record.call(File.read(f)))

            verdict = -> {
              uboot.build_inputs_state_of(pkgmgr.world.of("uboot").first)
            }
            before = verdict.call
            meanwhile = nil
            run = -> {
              meanwhile = Whole.said?(dir)
              raise make if make.is_a?(Class)
              make
            }
            ok = in_place_of_the_terminal(uboot, answer, run) {
              begin
                uboot.configure
              rescue Interrupt
                :stopped
              end
            }
            assert_equal make.is_a?(Class) ? :stopped : make, ok
            yield uboot, before, verdict.call, meanwhile
          end
        end
      end
    end
  end

  # Both programs have the cross compiler, and the first alone the terminal.
  def in_place_of_the_terminal(pkg, answer, make)
    given = []
    menu = ->(argv, env:) {
      given << ENV.values_at("TERM", "CROSS_COMPILE")
      File.rename(".config", ".config.old")
      File.write(".config", "# by menuconfig\nCONFIG_A=y\nCONFIG_B=y\n")
      argv.last == "menuconfig"
    }
    pkg.define_singleton_method(:run_command) { |log, argv, env: nil|
      given << ENV.values_at("TERM", "CROSS_COMPILE")
      config = File.read(".config")
      File.rename(".config", ".config.old")
      File.write(".config", "# by make\n" + config)
      make.call
    }
    gets = STDIN.method(:gets)
    STDIN.define_singleton_method(:gets) { answer }
    ok = with_saved_env(["TERM"]) {
      ENV["TERM"] = "xterm-kitty"
      Program.stub(:run, menu) { yield }
    }
    pre = "#{ALL_ARCHS["riscv64"].gcc_tc}-linux-"
    assert_equal [["xterm-kitty", pre], ["dumb", pre]], given
    return ok
  ensure
    STDIN.define_singleton_method(:gets, gets) if gets
  end

  # The config became the repository's: the install is current, with
  # nothing to rebuild, however old its record is.
  def test_the_config_taken_into_the_repository_leaves_the_install_current
    older = ->(text) {
      "format: 5\n" + text.lines.grep(/\A(recipe|source): /).join
    }
    for record in [->(text) { text }, older] do
      reconfigured("y\n", record: record) { |uboot, before, after|
        assert_match(/CONFIG_B=y/, File.read(uboot.uboot_config))
        assert_equal [:ok, :ok], [before, after]
      }
    end
  end

  # It did not: what is installed is not what the sources say, and the
  # record says so.
  def test_a_config_kept_out_of_the_repository_makes_the_install_stale
    reconfigured("n\n") { |uboot, before, after|
      assert_equal "CONFIG_A=y\n", File.read(uboot.uboot_config)
      assert_equal [:ok, :changed], [before, after]
    }
  end

  # A make that failed, or was stopped, in an install that is changed where
  # it is, has left some of the old one and some of the new: it is not
  # whole, whatever the config, from before make starts.
  def test_an_install_whose_reconfiguration_does_not_end_is_not_whole
    for how in [true, false, Interrupt] do
      reset_pkgmgr!
      reconfigured("y\n", make: how) { |uboot, before, after, meanwhile|
        assert_equal [:ok, false], [before, meanwhile]
        assert_equal how == true ? :ok : :broken, after
        found = uboot.find_install(uboot.default_ver)
        assert_equal how == true, !found.nil?
      }
    end
  end
end
