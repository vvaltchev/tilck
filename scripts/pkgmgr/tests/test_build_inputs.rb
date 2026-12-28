# SPDX-License-Identifier: BSD-2-Clause

require_relative 'test_helper'
require_relative '../build_inputs'
require_relative '../micropython'

#
# The record itself.
#
class TestBuildInputsRecord < Minitest::Test

  include TestHelper

  # Absolute paths would make the file differ between machines for
  # reasons that have nothing to do with the build.
  def test_paths_are_normalised
    with_fake_tc do |tc|
      text = BuildInputs.normalize("#{tc}/staging/foo -j16 #{MAIN_DIR}/x")
      assert_includes text, "$TC/staging/foo"
      assert_includes text, "$SRC/x"
      assert_includes text, "-j$PAR"
      refute_includes text, tc.to_s
    end
  end

  def test_render_lists_files_with_digests
    Dir.mktmpdir do |d|
      f = Pathname.new(File.join(d, "a.diff"))
      File.write(f, "hello")
      out = BuildInputs.render(recipe: "sha256:abc", files: [f])
      assert_match(/\Aformat: #{BuildInputs::FORMAT}$/, out)
      assert_match(/^recipe: sha256:abc$/, out)
      assert_match(/^file: .*a\.diff sha256:[0-9a-f]{32}$/, out)
    end
  end

  # argv is recorded for a human to read, but never compared: it is
  # not knowable before the build runs, so comparing it would make
  # every install look stale.
  def test_argv_is_recorded_but_not_compared
    Dir.mktmpdir do |d|
      dir = Pathname.new(d)
      BuildInputs.write(dir, recipe: "sha256:abc", files: [],
                        argv: "meson setup build --prefix=/x")
      text = File.read(dir / BuildInputs::FILE)
      assert_includes text, "argv"
      refute_includes BuildInputs.comparable_lines(text), "argv"
    end
  end
end


#
# End to end, through a real install.
#
class TestBuildIdentity < Minitest::Test

  include TestHelper

  def test_install_records_what_it_was_built_from
    with_fake_tc do
      with_stubbed_externals do
        reset_pkgmgr!
        pkgmgr.register(FakePackage.new("foo"))
        pkgmgr.install("foo")

        inst = bound(pkgmgr.get("foo")).find_install(Ver("1.0.0"))
        refute_nil inst
        assert File.file?(inst.path / BuildInputs::FILE)
      end
    end
  end

  #
  # A recipe that reads differently per architecture.
  #
  # zlib is the real one: its build step names the archiver as
  # "#{default_arch.gcc_tc}-linux-ar", so the same version installed
  # for two arches was genuinely built from two different recipes.
  # A digest is only meaningful together with the arch it was computed
  # for, and both writing and checking have to say which they mean.
  #
  class ArchVaryingPackage < TestHelper::FakePackage
    def build_flags(ver = nil) = ["--ar=#{default_arch.gcc_tc}-linux-ar"]
  end

  def two_arch_pkg
    return ArchVaryingPackage.new(
      "archy", arch_list: [ALL_ARCHS["i386"], ALL_ARCHS["riscv64"]]
    )
  end

  def test_each_arch_records_its_own_recipe
    with_fake_tc do
      with_stubbed_externals do
        reset_pkgmgr!
        pkg = two_arch_pkg
        pkgmgr.register(pkg)

        for a in ["i386", "riscv64"] do
          with_context(ARCH: ALL_ARCHS[a], BOARD: nil) do
            pkgmgr.install("archy")
          end
        end
        pkgmgr.refresh

        digests = pkg.get_install_list.map { |i|
          BuildInputs.comparable_lines(File.read(i.path / BuildInputs::FILE))
        }
        assert_equal 2, digests.length
        refute_equal digests[0], digests[1],
                     "two arches, two recipes, two digests"
      end
    end
  end

  # ...and each of them reads back as OK, from either arch. Before,
  # every install was checked against the CURRENT arch's recipe, so
  # the whole set went stale as soon as the other arch was selected.
  def test_neither_arch_is_stale_from_the_other
    with_fake_tc do
      with_stubbed_externals do
        reset_pkgmgr!
        pkg = two_arch_pkg
        pkgmgr.register(pkg)

        for a in ["i386", "riscv64"] do
          with_context(ARCH: ALL_ARCHS[a], BOARD: nil) do
            pkgmgr.install("archy")
          end
        end
        pkgmgr.refresh

        for a in ["i386", "riscv64"] do
          with_context(ARCH: ALL_ARCHS[a], BOARD: nil) do
            assert_empty pkgmgr.get_stale_packages.map(&:name),
                         "stale when viewed from #{a}"
          end
        end
      end
    end
  end

  # Installing for one arch must not touch the other arch's record.
  # Recording "every install of this version" stamped trees the call
  # never rebuilt, certifying an old binary against today's recipe.
  def test_installing_one_arch_leaves_the_other_record_alone
    with_fake_tc do
      with_stubbed_externals do
        reset_pkgmgr!
        pkg = two_arch_pkg
        pkgmgr.register(pkg)

        with_context(ARCH: ALL_ARCHS["riscv64"], BOARD: nil) do
          pkgmgr.install("archy")
        end
        pkgmgr.refresh

        rv = pkg.get_install_list.first
        before = File.read(rv.path / BuildInputs::FILE)

        with_context(ARCH: ALL_ARCHS["i386"], BOARD: nil) do
          pkgmgr.install("archy")
        end
        pkgmgr.refresh

        assert_equal before, File.read(rv.path / BuildInputs::FILE),
                     "the riscv64 record was rewritten by an i386 install"
      end
    end
  end

  def test_an_unchanged_package_is_not_stale
    with_fake_tc do
      with_stubbed_externals do
        reset_pkgmgr!
        pkg = FakePackage.new("foo")
        pkgmgr.register(pkg)
        pkgmgr.install("foo")
        pkgmgr.refresh

        b = bound(pkg)
        refute b.build_inputs_changed?(b.find_install(Ver("1.0.0")))
        assert_empty pkgmgr.get_stale_packages
      end
    end
  end

  # The case that motivated all of this: a patch appears, and the
  # installed artifact no longer matches the sources.
  def test_a_new_patch_makes_it_stale
    with_fake_tc do
      with_stubbed_externals do
        reset_pkgmgr!
        pkg = FakePackage.new("foo")
        pkgmgr.register(pkg)
        pkgmgr.install("foo")
        pkgmgr.refresh

        # A patch the install never saw.
        pkg.define_singleton_method(:build_files) { |ver = nil|
          [Pathname.new(__FILE__)]
        }

        b = bound(pkg)
        assert b.build_inputs_changed?(b.find_install(Ver("1.0.0")))
        assert_includes pkgmgr.get_stale_packages.map(&:name), "foo"
      end
    end
  end

  def test_a_changed_flag_makes_it_stale
    with_fake_tc do
      with_stubbed_externals do
        reset_pkgmgr!
        pkg = FakePackage.new("foo")
        pkgmgr.register(pkg)
        pkgmgr.install("foo")
        pkgmgr.refresh

        pkg.define_singleton_method(:build_flags) { |ver = nil|
          ["--newly-added"]
        }
        b = bound(pkg)
        assert b.build_inputs_changed?(b.find_install(Ver("1.0.0")))
      end
    end
  end

  # A missing record is "I do not know", and toolchain5 starts empty
  # so every install is made by this mechanism: a record that is not
  # there means something went wrong. Two real cases were invisible
  # while this counted as fine -- expat's record write raised midway
  # through a rebuild, and gnuefi recorded one arch out of three.
  # Read before it went or after, it is not whole.
  def test_an_install_without_a_record_is_broken_and_needs_rebuilding
    with_fake_tc do
      with_stubbed_externals do
        reset_pkgmgr!
        pkg = FakePackage.new("foo")
        pkgmgr.register(pkg)
        pkgmgr.install("foo")
        pkgmgr.refresh

        b = bound(pkg)
        i = b.find_install(Ver("1.0.0"))
        FileUtils.rm_f(i.path / BuildInputs::FILE)
        assert_equal :broken, b.build_inputs_state_of(i)

        pkgmgr.refresh
        assert_nil b.find_install(Ver("1.0.0"))
        i = pkgmgr.world.of("foo").first
        assert i.broken
        assert_equal :broken, b.build_inputs_state_of(i)
        assert b.build_inputs_changed?(i)
      end
    end
  end

  # The record can be there, and right, and a file of the install not.
  def test_an_install_that_lost_a_file_is_broken_whatever_its_record_says
    with_fake_tc do
      pkg = FakePackage.new("foo")
      pkg.define_singleton_method(:expected_files) { |v = nil|
        [["bin/foo", false]]
      }
      pkgmgr.register(pkg)
      dir = fake_install(pkg)
      state = -> {
        bound(pkg).build_inputs_state_of(pkgmgr.world.of("foo").first)
      }
      assert_equal :ok, state.call
      FileUtils.rm(dir / "bin" / "foo")
      pkgmgr.refresh
      assert_equal :broken, state.call
    end
  end

  def test_the_three_states_are_distinguished
    with_fake_tc do
      with_stubbed_externals do
        reset_pkgmgr!
        pkg = FakePackage.new("foo")
        pkgmgr.register(pkg)

        b = bound(pkg)
        assert_equal :not_installed,
                     b.build_inputs_state_of(b.find_install(Ver("1.0.0")))

        pkgmgr.install("foo")
        pkgmgr.refresh
        b = bound(pkg)
        assert_equal :ok, b.build_inputs_state_of(b.find_install(Ver("1.0.0")))

        pkg.define_singleton_method(:build_flags) { |v = nil| ["--x"] }
        b = bound(pkg)
        assert_equal :changed,
                     b.build_inputs_state_of(b.find_install(Ver("1.0.0")))
      end
    end
  end

  # An argument that goes unrecorded is impossible by construction
  # now: build_steps is both what runs and what is hashed, so a flag
  # reaches a compiler only by being in an argv, and every argv is in
  # the digest.
  def test_nothing_reaches_a_build_without_reaching_the_digest
    with_fake_tc do
      plain = FakePackage.new("foo")
      extra = FakePackage.new("foo")

      plain.define_singleton_method(:build_steps) { |v = nil|
        [Recipe::Run.new(log: "b.log", argv: ["make"])]
      }
      extra.define_singleton_method(:build_steps) { |v = nil|
        [Recipe::Run.new(log: "b.log", argv: ["make", "--undeclared"])]
      }

      refute_equal plain.build_recipe_digest, extra.build_recipe_digest
    end
  end

  def test_base_class_declares_no_flags
    with_fake_tc do
      assert_empty FakePackage.new("foo").build_flags
    end
  end
end


#
# The declarative step runner (see recipe.rb).
#
# A Run is a command and a Within is the scope around it -- directory,
# environment, removals -- which is the smallest vocabulary that
# covers what the tree actually does: micropython builds two
# components in two directories, one of which must NOT inherit the
# cross compiler.
#
class TestBuildSteps < Minitest::Test

  include TestHelper
  include Recipe::DSL

  def setup
    reset_pkgmgr!
    FakePackage.clear_log!
  end

  class StepPkg < TestHelper::FakePackage
    attr_accessor :steps, :ran
    def build_steps(ver = nil) = (@steps || [])
  end

  # Registered, because a build context asks the registry for the
  # package's dependency closure: the tokens its recipe may name.
  def pkg_with(steps, name: "stepped")
    p = StepPkg.new(name)
    pkgmgr.register(p)
    p.steps = steps
    p.ran = []
    # Capture instead of executing: what matters here is WHICH
    # command would run, in which directory, with which environment.
    p.define_singleton_method(:run_command) do |log, argv, env: nil|
      @ran << [log, argv, Dir.pwd, env]
      true
    end
    return p
  end

  def test_tokens_are_expanded
    with_fake_tc do
      p = pkg_with([Run(log: "b.log",
                        argv: ["make", "-j$PAR", "P=$INSTALL/x"])])
      Dir.mktmpdir { |d| p.run_build_steps(Pathname.new(d)) }
      _, argv, = p.ran.first
      assert_equal "make", argv[0]
      assert_equal "-j#{BUILD_PAR}", argv[1]
      assert_match(%r{\AP=/.*/x\z}, argv[2])
      refute_includes argv[2], "$INSTALL"
    end
  end

  def test_steps_run_in_order
    with_fake_tc do
      p = pkg_with([Run(log: "a.log", argv: ["one"]),
                    Run(log: "b.log", argv: ["two"])])
      Dir.mktmpdir { |d| p.run_build_steps(Pathname.new(d)) }
      assert_equal ["a.log", "b.log"], p.ran.map(&:first)
    end
  end

  # A failing step stops the build: the ones after it would compile
  # against whatever the failed one did not produce.
  def test_a_failing_step_stops_the_rest
    with_fake_tc do
      p = pkg_with([Run(log: "a.log", argv: ["one"]),
                    Run(log: "b.log", argv: ["two"])])
      p.define_singleton_method(:run_command) { |log, argv, env: nil|
        @ran << [log, argv, Dir.pwd, env]
        false
      }
      Dir.mktmpdir { |d| refute p.run_build_steps(Pathname.new(d)) }
      assert_equal ["a.log"], p.ran.map(&:first)
    end
  end

  def test_dir_changes_the_working_directory
    with_fake_tc do
      Dir.mktmpdir do |d|
        FileUtils.mkdir_p(File.join(d, "sub"))
        p = pkg_with([Within(dir: "sub", steps: [
          Run(log: "b.log", argv: ["x"]),
        ])])
        FileUtils.chdir(d) { p.run_build_steps(Pathname.new(d)) }
        assert_equal "sub", File.basename(p.ran.first[2])
      end
    end
  end

  # The environment goes TO the command rather than into this
  # process: it is then logged with the command it belongs to, and
  # there is nothing to restore afterwards.
  def test_env_goes_to_the_command_not_into_the_process
    with_fake_tc do
      p = pkg_with([Within(env: { "PROBE" => "set" }, steps: [
        Run(log: "b.log", argv: ["x"]),
      ])])
      Dir.mktmpdir { |d| p.run_build_steps(Pathname.new(d)) }
      assert_equal({ "PROBE" => "set" }, p.ran.first[3])
      assert_nil ENV["PROBE"]
    end
  end

  # micropython's mpy-cross must not see the cross compiler. A nil
  # value is how spawn is told to REMOVE a variable, which is not the
  # same as setting it to the empty string.
  def test_unset_removes_a_variable_for_the_step_only
    with_fake_tc do
      ENV["GONE"] = "yes"
      p = pkg_with([Within(unset: ["GONE"], steps: [
        Run(log: "b.log", argv: ["x"]),
      ])])
      Dir.mktmpdir { |d| p.run_build_steps(Pathname.new(d)) }
      assert_equal({ "GONE" => nil }, p.ran.first[3])
      assert_equal "yes", ENV["GONE"], "and untouched in this process"
    ensure
      ENV.delete("GONE")
    end
  end

  # The steps are the recipe, so changing one is a rebuild.
  def test_steps_are_part_of_the_fingerprint
    with_fake_tc do
      a = pkg_with([Run(log: "b.log", argv: ["make", "X=1"])], name: "a")
      b = pkg_with([Run(log: "b.log", argv: ["make", "X=2"])], name: "b")
      refute_equal a.build_recipe_digest, b.build_recipe_digest
    end
  end

  # micropython is the case the mechanism was shaped around.
  def test_micropython_declares_its_two_components
    steps = MicropythonPackage.new.build_steps
    dirs = steps.map(&:dir)
    assert_includes dirs, "mpy-cross"
    assert_includes dirs, "ports/unix"

    mpy = steps.find { |s| s.dir == "mpy-cross" }
    assert_includes mpy.unset, "CC"
    assert_includes mpy.unset, "CROSS_COMPILE"

    # The port itself; what upstream would fetch as submodules is a
    # subsource, placed before any step runs, and no step fetches.
    unix = steps.select { |s| s.dir == "ports/unix" }
    assert_equal 1, unix.length
    assert_equal "-static", unix.last.env["LDFLAGS_EXTRA"]
    refute Recipe.all_argv(steps).any? { |a| a.to_s.include?("submodules") }
    assert_equal ["lib/micropython-lib", "lib/mbedtls"],
                 MicropythonPackage.new.subsources(Ver("v1.26.0")).map(&:into)
  end
end


#
# WHICH SCHEME WROTE THE RECORD.
#
# A digest computed one way cannot disagree with one computed the
# other; it can only be incomparable. Saying "built from other
# sources" about that would be the instrument blaming the sources for
# something the fingerprint did -- and on a toolchain built before the
# recipes became data, that is most of the tree.
#
class TestRecordFormat < Minitest::Test

  include TestHelper

  def setup
    reset_pkgmgr!
    FakePackage.clear_log!
  end

  def installed_one
    pkg = FakePackage.new("foo")
    pkgmgr.register(pkg)
    pkgmgr.install("foo")
    pkgmgr.refresh
    return [pkg, bound(pkg).find_install(Ver("1.0.0"))]
  end

  # The record rewritten in the OLD spelling (formats 1..3: `key
  # value`, no separator), with the recipe replaced and the format
  # line dropped or kept: what a tree from before looks like.
  def rewrite(inst, recipe: nil, drop_format: false, format: nil)
    f = inst.path / BuildInputs::FILE
    kv = BuildInputs.read_any(File.read(f))
    lines = []
    lines << "recipe #{recipe || kv["recipe"].first}\n"
    kv["file"].each { |v| lines << "file   #{v}\n" }
    lines << "format #{format || kv["format"].first}\n" if !drop_format
    File.write(f, lines.join)
  end

  # The reader on its own: the line when there is one, in either
  # spelling; 1 when the record predates the line; nothing when there
  # is no record.
  def test_format_of_reads_the_line_and_says_nothing_of_no_record
    Dir.mktmpdir do |d|
      dir = Pathname(d)
      assert_nil BuildInputs.format_of(dir)
      File.write(dir / BuildInputs::FILE, "recipe sha256:0\n")
      assert_equal 1, BuildInputs.format_of(dir)
      File.write(dir / BuildInputs::FILE, "recipe sha256:0\nformat 7\n")
      assert_equal 7, BuildInputs.format_of(dir)
      File.write(dir / BuildInputs::FILE, "format: 8\nrecipe: sha256:0\n")
      assert_equal 8, BuildInputs.format_of(dir)
    end
  end

  # A format-3 record is the same digests in the older spelling: it
  # compares equal to a format-4 one and is :ok, not :old_format.
  # Formats 1 and 2 used other digest schemes and cannot be compared.
  def test_the_older_spelling_of_the_same_digests_is_current
    with_fake_tc do
      with_stubbed_externals do
        pkg, inst = installed_one
        rewrite(inst, format: 3)
        assert_match(/\Arecipe sha256:/,
                     File.read(inst.path / BuildInputs::FILE))
        assert_equal :ok, bound(pkg).build_inputs_state_of(inst)

        # A 3 that DISAGREES is :changed -- same scheme, other sources;
        # a 2 that disagrees is :old_format -- another scheme, nothing
        # to say about the sources.
        rewrite(inst, recipe: "sha256:00000000000000000000000000000000",
                format: 3)
        assert_equal :changed, bound(pkg).build_inputs_state_of(inst)
        rewrite(inst, recipe: "sha256:00000000000000000000000000000000",
                format: 2)
        assert_equal :old_format, bound(pkg).build_inputs_state_of(inst)
      end
    end
  end

  # ...and is rewritten in the current spelling on request, its
  # digests as they are, and so under the last format that computed
  # them that way; a record already current, or one whose digests
  # cannot be compared, is left alone.
  def test_an_older_spelling_is_rewritten_in_place
    with_fake_tc do
      with_stubbed_externals do
        pkg, inst = installed_one
        current = File.read(inst.path / BuildInputs::FILE)
        refute BuildInputs.rewrite_in_place(inst.path), "already current"

        rewrite(inst, format: 3)
        assert BuildInputs.rewrite_in_place(inst.path)
        kept = BuildInputs::LAST_SAYING_THE_COMMAND
        assert_equal current.sub(/^format: \d+$/, "format: #{kept}"),
                     File.read(inst.path / BuildInputs::FILE)
        assert_equal :ok, bound(pkg).build_inputs_state_of(inst)

        rewrite(inst, format: 2)
        refute BuildInputs.rewrite_in_place(inst.path), "incomparable: kept"
        assert_match(/\Arecipe sha256:/,
                     File.read(inst.path / BuildInputs::FILE))
      end
    end
  end

  def test_the_record_says_which_scheme_wrote_it
    with_fake_tc do
      with_stubbed_externals do
        _, inst = installed_one
        assert_match(/\Aformat: #{BuildInputs::FORMAT}$/,
                     File.read(inst.path / BuildInputs::FILE))
      end
    end
  end

  #
  # The promise this file has always made, now true on both sides:
  # adding an informational line cannot make an install look stale.
  # Only the recorded side was filtered, so `format` -- the first
  # informational line that is always written -- made eight healthy
  # installs read changed the moment it existed.
  #
  def test_an_informational_line_is_not_part_of_the_comparison
    with_fake_tc do
      with_stubbed_externals do
        pkg, inst = installed_one
        rewrite(inst, drop_format: true)
        assert_equal :ok, bound(pkg).build_inputs_state_of(inst)
      end
    end
  end

  def test_a_record_from_an_older_scheme_says_so
    with_fake_tc do
      with_stubbed_externals do
        pkg, inst = installed_one
        rewrite(inst, recipe: "sha256:00000000000000000000000000000000",
                drop_format: true)
        assert_equal :old_format, bound(pkg).build_inputs_state_of(inst)
      end
    end
  end

  # The same mismatch, recorded by THIS scheme, is a real change.
  def test_a_mismatch_in_the_current_format_is_a_change
    with_fake_tc do
      with_stubbed_externals do
        pkg, inst = installed_one
        rewrite(inst, recipe: "sha256:00000000000000000000000000000000")
        assert_equal :changed, bound(pkg).build_inputs_state_of(inst)
      end
    end
  end

  # Both still mean "do not trust this install".
  def test_either_way_it_needs_attention
    with_fake_tc do
      with_stubbed_externals do
        pkg, inst = installed_one
        rewrite(inst, recipe: "sha256:00000000000000000000000000000000",
                drop_format: true)
        assert bound(pkg).build_inputs_changed?(inst)
      end
    end
  end

  # ...and the listing explains which of the two it is.
  def test_the_listing_explains_an_older_format
    with_fake_tc do
      with_stubbed_externals do
        pkg, inst = installed_one
        rewrite(inst, recipe: "sha256:00000000000000000000000000000000",
                drop_format: true)

        out = capture_io { pkgmgr.show_status_all }.first
                .gsub(/\e\[[0-9;]*m/, "")

        assert_match(/older recipe format/, out)
        assert_match(/not because\ntheir sources changed/, out)
      end
    end
  end
end


#
# A record from when a recipe said the command of the host's compiler,
# in today's terms: the digest is computed again with the command
# where the token is, and it is the same digest only if every other
# word of the steps is the same. Every way such a record can have come
# to be is in tests/exhaustive/records.rb; here is what the pieces do.
#
class TestRecordsThatSayTheCommand < Minitest::Test

  include TestHelper

  BI = BuildInputs
  OLD = BI::LAST_SAYING_THE_COMMAND

  def setup
    reset_pkgmgr!
    FakePackage.clear_log!
  end

  def steps(*argv) = [Recipe::Run.new(argv: ["./configure", *argv])]

  def record(recipe, format: OLD, rest: "")
    return "format: #{format}\nrecipe: #{Recipe.digest(recipe)}\n#{rest}"
  end

  def restate(text, steps, former: {}, &commands)
    return BI.restate(text, steps, former: former, copies: {},
                      patch_dirs: [Pathname("/no/patches")], &commands)
  end

  # Both compilers, each at its own token: $HOST_CC is not the start
  # of $HOST_CXX, and a token the pairs do not name stays one.
  def test_the_digest_is_computed_with_the_commands_where_the_tokens_are
    now = steps("CC=$HOST_CC -std=c99", "CXX=$HOST_CXX", "-j$PAR", "$$HOST_CC")
    was = steps("CC=/usr/bin/gcc -std=c99", "CXX=/usr/bin/g++", "-j$PAR",
                "$$HOST_CC")
    rest = "file: $SRC/a.diff sha256:1\nsource: a.tgz git:2\n" \
           "syslib: /lib/libc.so sha256:3\nargv: make\n"
    text = record(was, rest: rest)

    out = restate(text, now) {
      [["/usr/bin/clang", "/usr/bin/clang++"], ["/usr/bin/gcc", "/usr/bin/g++"]]
    }
    assert_equal record(now, format: BI::FORMAT, rest: rest), out,
                 "today's digest, and every other line as it was"
  end

  # No command gives the digest: some other word is another, and the
  # record keeps its own, for the comparison to find it different.
  def test_a_record_of_other_steps_keeps_its_digest
    was = steps("CC=/usr/bin/gcc", "--old-flag")
    asked = 0
    out = restate(record(was), steps("CC=$HOST_CC")) {
      asked += 1
      [["/usr/bin/gcc", "/usr/bin/g++"]]
    }
    assert_equal record(was, format: BI::FORMAT), out
    assert_equal 1, asked
  end

  # A recipe that names no compiler has one digest in every format:
  # nobody has to say which commands there are.
  def test_a_digest_that_is_todays_asks_for_no_command
    s = steps("--plain")
    out = restate(record(s), s) { flunk "asked for the commands" }
    assert_equal record(s, format: BI::FORMAT), out
  end

  # Since the recipes name the compiler, the command in place of the
  # token is another recipe, whoever's compiler it is.
  def test_a_record_that_names_the_compiler_asks_for_no_command
    was = steps("CC=/usr/bin/gcc")
    for format in OLD + 1..BI::FORMAT do
      out = restate(record(was, format: format), steps("CC=$HOST_CC")) {
        flunk "asked for the commands"
      }
      assert_equal record(was, format: BI::FORMAT), out
    end
  end

  # A recipe that did not say what ran: its digest means the steps that
  # did, in whichever format, and those are today's only until a step
  # changes. Any other digest is what it says.
  def test_a_recipe_that_did_not_say_what_ran_means_what_ran
    ran = steps("--plain")
    former = { [] => ran, steps("--half") => steps("--both") }
    for format in 3..BI::FORMAT do
      for now in [ran, steps("--changed-since")] do
        ask = ->(text) { restate(text, now, former: former) { [] } }
        assert_equal record(ran, format: BI::FORMAT),
                     ask.(record([], format: format))
        assert_equal record(steps("--both"), format: BI::FORMAT),
                     ask.(record(steps("--half"), format: format))
        assert_equal record(steps("--other"), format: BI::FORMAT),
                     ask.(record(steps("--other"), format: format))
      end
    end
  end

  # The compilers a record may have said: the one in effect, and the
  # one that built the install by every name it has here, each followed
  # to the file, as the command was when a recipe said it.
  def test_the_commands_of_a_compiler
    Dir.mktmpdir do |d|
      d = File.realpath(d)
      { "gcc" => "gnu-gcc-13", "g++" => "gnu-g++-13",
        "gcc-12" => "gnu-gcc-12", "g++-12" => "gnu-g++-12",
        "gcc12" => nil, "g++12" => nil,
        "clang" => "clang-18", "clang++" => "clang-18" }.each { |n, to|
        file = File.join(d, to || n)
        FileUtils.touch(file)
        FileUtils.chmod(0755, file)
        File.symlink(to, File.join(d, n)) if to
      }
      at = ->(*names) { names.map { |n| File.join(d, n) } }
      mine = at.("gnu-gcc-12", "gnu-g++-12")

      with_context(HOST_CC_CMD: File.join(d, "gcc-12"),
                   HOST_CXX_CMD: File.join(d, "g++-12")) do
        with_saved_env(["PATH"]) do
          ENV["PATH"] = d
          assert_equal [mine, at.("gnu-gcc-13", "gnu-g++-13"),
                        mine, at.("gcc12", "g++12")],
                       InitOnly.host_cc_commands("gcc-12.4.0")
          assert_equal [mine, at.("clang-18", "clang-18"),
                        ["clang-9", "clang++-9"], ["clang9", "clang++9"]],
                       InitOnly.host_cc_commands("clang-9.0.1")
          assert_equal [mine, at.("gnu-gcc-13", "gnu-g++-13")],
                       InitOnly.host_cc_commands(nil), "unsaid: the default"
        end
      end
    end
  end

  # .install says which compiler built it, and says nothing where the
  # host was never written down.
  def test_the_compiler_that_built_an_install
    Dir.mktmpdir do |d|
      dir = Pathname(d)
      assert_nil InstallRecord.host_cc(dir)
      File.write(dir / InstallRecord::FILE, "format: 1\nname: x\n")
      assert_nil InstallRecord.host_cc(dir)
      File.write(dir / InstallRecord::FILE,
                 "format: 1\nhost: linux-x86_64 debian-12 gcc-12.2.0\n")
      assert_equal "gcc-12.2.0", InstallRecord.host_cc(dir)
    end
  end

  # The bug as it was, from the command line: an install of the
  # :distro tier, its record of format 5 with the command of gcc in
  # the digest. --check-for-updates has one answer whoever is in $CC,
  # says NEEDS_REBUILD once a flag changes, and leaves the record as
  # it found it.
  def test_the_command_line_has_one_answer_for_gcc_and_for_clang
    with_fake_tc do
      with_stubbed_externals do
        pkg = FakePackage.new("host_cc_user", on_host: true,
                              host_tier: :distro,
                              arch_list: ALL_HOST_ARCHS.values)
        flags = ["CC=$HOST_CC"]
        pkg.define_singleton_method(:build_flags) { |v = nil| flags }
        pkgmgr.register(pkg)
        dir = with_context(HOST_CC: "gcc-9.9.9") { fake_install(pkg) }
        gcc = InitOnly.canonical_cmd("gcc")
        said = [Recipe::Run.new(argv: ["fake-build",
                                       "CC=#{InitOnly.binary_of("gcc")}"])]
        File.write(dir / BI::FILE, record(said))

        ask = ->(cc, cxx) {
          with_context(HOST_CC_CMD: cc, HOST_CXX_CMD: cxx) {
            run_cli("--check-for-updates", "-q")
          }
        }
        askers = [[gcc, "/no/g++"], ["/no/clang", "/no/clang++"]]

        for a in askers do
          assert_equal [0, ""], ask.(*a), a.first
        end
        flags = ["CC=$HOST_CC", "--new-flag"]
        for a in askers do
          assert_equal [2, "NEEDS_REBUILD host_cc_user\n"], ask.(*a), a.first
        end
        assert_equal record(said), File.read(dir / BI::FILE)
      end
    end
  end
end


#
# The sources an install was built from: recorded by name with their
# pins, judged only once recorded, and backfilled from the cache
# for an install from before.
#
class TestRecordedSources < Minitest::Test

  include TestHelper

  PIN = SourcePins::Pin.new(kind: :git, value: "c" * 40)
  WHL = SourcePins::Pin.new(kind: :sha256, value: "d" * 64)

  def setup
    reset_pkgmgr!
    FakePackage.clear_log!
    @held = pkgmgr.pins
  end

  def teardown
    pkgmgr.pins = @held
  end

  def with_pins(pins)
    pkgmgr.pins = pins
    yield
  end

  def installed_one
    pkg = FakePackage.new("foo")
    pkgmgr.register(pkg)
    pkgmgr.install("foo")
    pkgmgr.refresh
    return [pkg, bound(pkg).find_install(Ver("1.0.0"))]
  end

  def record(inst) = File.read(inst.path / BuildInputs::FILE)

  def test_render_names_the_sources_between_the_files_and_the_libraries
    out = BuildInputs.render(recipe: "sha256:abc", files: [],
                             sources: { "z-1.tgz" => PIN, "a-1.whl" => WHL },
                             syslibs: { "/usr/lib/libc.so.6" => "sha256:e" })
    assert_equal ["format: #{BuildInputs::FORMAT}", "recipe: sha256:abc",
                  "source: a-1.whl #{WHL}", "source: z-1.tgz #{PIN}",
                  "syslib: /usr/lib/libc.so.6 sha256:e"], out.lines.map(&:chomp)
  end

  def test_a_build_records_the_pinned_sources_and_leaves_an_unpinned_one_unsaid
    with_fake_tc do
      with_stubbed_externals do
        with_pins({ "foo-1.0.0.tgz" => PIN }) do
          _, inst = installed_one
          assert_includes record(inst), "source: foo-1.0.0.tgz #{PIN}\n"
          assert_equal({ "foo-1.0.0.tgz" => PIN.to_s },
                       BuildInputs.sources_of(inst.path))
        end
      end
    end
    with_fake_tc do
      with_stubbed_externals do
        reset_pkgmgr!
        with_pins({}) do
          _, inst = installed_one
          refute_includes record(inst), "source:"
          assert_equal({}, BuildInputs.sources_of(inst.path))
        end
      end
    end
  end

  def test_an_install_is_judged_on_its_sources_once_it_has_them
    with_fake_tc do
      with_stubbed_externals do
        with_pins({ "foo-1.0.0.tgz" => PIN }) do
          pkg, inst = installed_one
          assert_equal :ok, bound(pkg).build_inputs_state_of(inst)
          # The pin moved: built from something else.
          moved = SourcePins::Pin.new(kind: :git, value: "e" * 40)
          pkgmgr.pins = { "foo-1.0.0.tgz" => moved }
          assert_equal :changed, bound(pkg).build_inputs_state_of(inst)
          # The pin is gone: the registry cannot say what the source
          # is, which is not the same as agreeing.
          pkgmgr.pins = {}
          assert_equal :changed, bound(pkg).build_inputs_state_of(inst)
        end
      end
    end
  end

  def test_a_record_from_before_sources_is_judged_without_them
    with_fake_tc do
      with_stubbed_externals do
        pkg, inst = with_pins({}) { installed_one }
        refute_includes record(inst), "source:"
        with_pins({ "foo-1.0.0.tgz" => PIN }) do
          assert_equal :ok, bound(pkg).build_inputs_state_of(inst)
          assert_equal ["recipe", "file"],
                       BuildInputs.judged_keys(record(inst))
        end
      end
    end
  end

  def test_no_record_names_no_sources
    Dir.mktmpdir { |d| assert_equal({}, BuildInputs.sources_of(Pathname(d))) }
  end

  def test_the_judged_keys_include_the_sources_once_written
    text = BuildInputs.render(recipe: "sha256:abc", files: [],
                              sources: { "x.tgz" => PIN })
    assert_equal ["recipe", "file", "source"], BuildInputs.judged_keys(text)
    keys = BuildInputs.judged_keys(text)
    assert_equal "recipe: sha256:abc\nsource: x.tgz #{PIN}",
                 BuildInputs.comparable_lines(text, keys: keys)
    assert_equal "recipe: sha256:abc",
                 BuildInputs.comparable_lines(text, keys: ["recipe", "file"])
  end

  def test_add_sources_completes_a_record_that_names_none_and_only_that
    with_fake_tc do
      with_stubbed_externals do
        _, inst = with_pins({}) { installed_one }
        before = record(inst)
        refute BuildInputs.add_sources(inst.path) { {} }, "nothing to add"
        assert BuildInputs.add_sources(inst.path) { { "foo-1.0.0.tgz" => PIN } }
        after = record(inst)
        assert_equal before.lines.reject { |l| l.start_with?("format:") },
                     after.lines.reject { |l|
                       l.start_with?("format:", "source:")
                     }
        assert_includes after, "source: foo-1.0.0.tgz #{PIN}\n"
        assert_match(/\Aformat: #{BuildInputs::FORMAT}$/, after)
        refute BuildInputs.add_sources(inst.path) { flunk }, "has them"
        assert_equal after, record(inst)
      end
    end
    Dir.mktmpdir do |d|
      refute BuildInputs.add_sources(Pathname(d)) { flunk }, "no record"
    end
  end

  def test_add_sources_leaves_an_incomparable_record_alone
    with_fake_tc do
      with_stubbed_externals do
        pkg, inst = with_pins({}) { installed_one }
        f = inst.path / BuildInputs::FILE
        File.write(f, "recipe sha256:old\nformat 2\n")
        refute BuildInputs.add_sources(inst.path) { flunk }
        assert_equal :old_format, bound(pkg).build_inputs_state_of(inst)
      end
    end
  end

  def test_the_older_spelling_keeps_its_source_lines_when_rewritten
    Dir.mktmpdir do |d|
      dir = Pathname(d)
      File.write(dir / BuildInputs::FILE,
                 "recipe sha256:r\nsource x.tgz #{PIN}\nformat 3\n")
      assert BuildInputs.rewrite_in_place(dir)
      assert_equal({ "x.tgz" => PIN.to_s }, BuildInputs.sources_of(dir))
    end
  end

  # The backfill: an install from before, whose cache file is what
  # its pin names, gets the line; one whose file is missing, unpinned
  # or something else does not, and is judged without it.
  def test_the_backfill_records_the_sources_the_cache_can_vouch_for
    with_fake_tc do |tc|
      with_stubbed_externals do
        pkg, inst = with_pins({}) { installed_one }
        # The pack this install was built from, as the packer leaves
        # one: saying its commit.
        Dir.mktmpdir do |staging|
          FileUtils.mkdir_p(File.join(staging, "1.0.0"))
          File.write(File.join(staging, "1.0.0", ".ref"), PIN.value + "\n")
          system("tar", "cfz", (tc / "cache" / "foo-1.0.0.tgz").to_s,
                 "-C", staging, "1.0.0")
        end
        with_pins({ "foo-1.0.0.tgz" => PIN }) do
          out = capture_output { Executor.write_missing_records(pkgmgr) }
          assert_match(/Recorded the sources of 1 installation/, out)
          assert_includes record(inst), "source: foo-1.0.0.tgz #{PIN}\n"
          assert_equal :ok, bound(pkg).build_inputs_state_of(inst)
          # ...and the cache now holds the file to its bytes.
          assert_equal SourcePins.digest_of(tc / "cache" / "foo-1.0.0.tgz").to_s,
                       Cache::Hashes.of("foo-1.0.0.tgz")
        end
      end
    end
  end

  # The cache is looked at for a record that lacks its sources, and for no
  # other one. A look is the digest of a whole file, and every run that wrote
  # anything took one of each file there is: 4.5 GB, and more than ten seconds,
  # for records that had all that they needed. The install that nobody
  # claims, from another env, is the second place where it is asked.
  def test_the_backfill_looks_at_no_file_that_no_record_lacks
    with_fake_tc do |tc|
      with_stubbed_externals do
        names = %w[foo-1.0.0.tgz host_h-1.0.0.tgz]
        with_pins(names.to_h { |n| [n, PIN] }) do
          _, inst = installed_one
          h = FakePackage.new("host_h", on_host: true, host_tier: :distro)
          pkgmgr.register(h)
          elsewhere = bound(h).pkg_dir_at(
            Coords.new(HOST_OS_ARCH, "olddistro-1.0", nil)
          ) / "1.0.0"
          names.each { |n| FileUtils.touch(tc / "cache" / n) }

          looked = []
          look = ->(name, _pin, kind:) {
            looked << name
            Cache::Look.new(state: :ok, digest: "sha256:x", ref: nil)
          }
          run = ->(sources) {
            FileUtils.mkdir_p(elsewhere)
            File.write(elsewhere / InstallRecord::LEGACY_ORIGIN,
                       "default manual\n")
            FileUtils.rm_f(elsewhere / InstallRecord::FILE)
            for d in [inst.path, elsewhere] do
              BuildInputs.write(d, recipe: "sha256:r", files: [],
                                sources: sources)
            end
            pkgmgr.refresh
            looked.clear
            Cache.stub(:look, look) {
              capture_output { Executor.write_missing_records(pkgmgr) }
            }
            [inst.path, elsewhere].map { |d| BuildInputs.sources_of(d).keys }
          }
          assert_equal [["a.tgz"]] * 2, run.({ "a.tgz" => PIN })
          assert_empty looked

          # ...and for each that lacks them, once.
          assert_equal names.map { |n| [n] }, run.({})
          assert_equal names, looked
        end
      end
    end
  end

  def test_the_backfill_leaves_unsaid_what_the_cache_cannot_vouch_for
    with_fake_tc do |tc|
      with_stubbed_externals do
        pkg, inst = with_pins({}) { installed_one }
        # No file at all...
        with_pins({ "foo-1.0.0.tgz" => PIN }) do
          out = capture_output { Executor.write_missing_records(pkgmgr) }
          refute_match(/Recorded the sources/, out)
          refute_includes record(inst), "source:"
        end
        # ...a file at another commit...
        Dir.mktmpdir do |staging|
          FileUtils.mkdir_p(File.join(staging, "1.0.0"))
          File.write(File.join(staging, "1.0.0", ".ref"), "e" * 40 + "\n")
          system("tar", "cfz", (tc / "cache" / "foo-1.0.0.tgz").to_s,
                 "-C", staging, "1.0.0")
        end
        with_pins({ "foo-1.0.0.tgz" => PIN }) do
          Executor.write_missing_records(pkgmgr)
          refute_includes record(inst), "source:"
          assert_equal :ok, bound(pkg).build_inputs_state_of(inst)
        end
        # ...or no pin: nothing is said, nothing is set aside.
        with_pins({}) do
          Executor.write_missing_records(pkgmgr)
          refute_includes record(inst), "source:"
          assert (tc / "cache" / "foo-1.0.0.tgz").file?
          refute (tc / "cache" / "rejected").exist?
        end
      end
    end
  end
end
