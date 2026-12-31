# SPDX-License-Identifier: BSD-2-Clause
#
# Tests that capture design invariants after splitting the old
# `fbdoom` package (which bundled the game engine + freedoom WAD)
# into two independent packages:
#
#   - fbdoom:   the game engine, depends on freedoom.
#   - freedoom: the WAD data blob, independent upstream project.
#
# The split lets the dep graph express the relationship properly
# and keeps the two upstream artefacts cleanly separated.
#

require_relative 'test_helper'
require_relative '../fbdoom'
require_relative '../freedoom'

class TestFbDoomPackage < Minitest::Test
  include TestHelper

  def setup
    reset_pkgmgr!
    pkgmgr.register(FbDoomPackage.new)
    pkgmgr.register(FreedoomPackage.new)
  end

  def test_fbdoom_is_registered
    pkg = pkgmgr.get("fbdoom")
    refute_nil pkg
  end

  def test_freedoom_is_registered
    pkg = pkgmgr.get("freedoom")
    refute_nil pkg
  end

  def test_fbdoom_has_source
    pkg = pkgmgr.get("fbdoom")
    refute_nil pkg.source
    assert_kind_of SourceRef, pkg.source
  end

  def test_freedoom_has_source
    pkg = pkgmgr.get("freedoom")
    refute_nil pkg.source
    assert_kind_of SourceRef, pkg.source
  end

  def test_fbdoom_and_freedoom_do_not_share_sourceref
    # They're separate upstream projects; a shared SourceRef would
    # incorrectly imply one tarball satisfies both.
    fb = pkgmgr.get("fbdoom")
    fr = pkgmgr.get("freedoom")
    refute_same fb.source, fr.source
  end

  def test_fbdoom_depends_on_freedoom
    # The engine needs the WAD to run; encode that at the pkg level.
    pkg = pkgmgr.get("fbdoom")
    dep_names = pkg.dep_list.map(&:name)
    assert_includes dep_names, "freedoom"
  end

  def test_freedoom_does_not_depend_on_fbdoom
    # The WAD is usable by other engines — no reason to pull in
    # fbdoom when a user explicitly installs just freedoom.
    pkg = pkgmgr.get("freedoom")
    dep_names = pkg.dep_list.map(&:name)
    refute_includes dep_names, "fbdoom"
  end

  def test_fbdoom_is_x86_family
    # x86 only: Tilck runs fbDOOM on i386, and x86_64 is kept
    # installable so the cross-compile path is exercised.
    pkg = pkgmgr.get("fbdoom")
    assert_equal ["i386", "x86_64"].sort,
                 pkg.arch_list.map(&:name).sort
  end

  def test_freedoom_is_x86_family
    pkg = pkgmgr.get("freedoom")
    assert_equal ["i386", "x86_64"].sort,
                 pkg.arch_list.map(&:name).sort
  end

  def test_fbdoom_expected_files
    # Post-split the engine install dir contains only fbdoom.gz —
    # the WAD lives in the freedoom package.
    pkg = pkgmgr.get("fbdoom")
    files = pkg.expected_files
    assert_includes files, ["fbdoom.gz", false]
    # Freedoom-related paths must NOT appear under the fbdoom dir.
    refute(files.any? { |entry, _| entry.include?("freedoom") })
  end

  def test_freedoom_expected_files
    pkg = pkgmgr.get("freedoom")
    files = pkg.expected_files
    assert_includes files, ["freedoom1.wad.gz", false]
  end

  def test_fbdoom_source_uses_github_git_clone
    src = pkgmgr.get("fbdoom").source
    assert src.fetch_via_git?
  end

  def test_fbdoom_source_names_a_commit_not_a_branch
    # Upstream maximevince/fbDOOM has no releases, and HEAD of its
    # master is not a source: the clone names the commit, in full, so
    # that the same tree comes back after master moves.
    src = pkgmgr.get("fbdoom").source
    assert_match(/\A[0-9a-f]{40}\z/, src.git_tag(Ver("0.12.1")))
  end

  def test_freedoom_cache_filename_is_zip
    src = pkgmgr.get("freedoom").source
    assert_equal "freedoom-0.12.1.zip", src.tarname(Ver("0.12.1"))
  end
end


#
# freedoom had an install_impl of its own: it unzipped, compressed and
# threw away around a recipe that was empty, so nothing in its record
# said how it was built, and no change to that could make an install
# stale. It is built as every other package now, from a zip.
#
class TestFreedoomIsBuiltByItsRecipe < Minitest::Test

  include TestHelper
  include Recipe::DSL

  BI = BuildInputs
  ZIP = "freedoom-0.12.1.zip"
  WAD = "IWAD, and what is in it\n"

  def setup
    reset_pkgmgr!
    @held = pkgmgr.pins
  end

  def teardown
    pkgmgr.pins = @held
  end

  # A zip of `files`, {name => content}, each stored as it is: written
  # here because zip(1) is on no list of what a host must have, and
  # unzip(1) is.
  def zip_of(files)
    body = "".b
    index = "".b
    for name, content in files do
      fields = [20, 0, 0, 0, 0x21, Zlib.crc32(content), content.bytesize,
                content.bytesize, name.bytesize, 0].pack("v5V3v2")
      index << ["PK\x01\x02", 20].pack("a4v") << fields <<
               [0, 0, 0, 0, body.bytesize].pack("v3V2") << name
      body << "PK\x03\x04" << fields << name << content
    end
    n = files.length
    return body + index + ["PK\x05\x06", 0, 0, n, n, index.bytesize,
                           body.bytesize, 0].pack("a4v4V2v")
  end

  # The registry of an i386 shell with its cross compiler installed, and
  # the zip in the cache, pinned: all that the real package needs.
  def with_the_zip(files)
    with_fake_tc do
      cc = FakePackage.new("gcc-i386-musl", on_host: true, is_compiler: true,
                           host_tier: :portable, target_arch: ARCH,
                           arch_list: ALL_HOST_ARCHS.values,
                           versions: [FAKE_GCC_VER])
      cc.define_singleton_method(:default_ver) { FAKE_GCC_VER }
      cc.define_singleton_method(:expected_files) { |v = nil| [["bin", true]] }
      pkgmgr.register(cc)
      fake_install(cc)

      bytes = zip_of(files)
      File.binwrite(TC_CACHE / ZIP, bytes)
      pkgmgr.pins = { ZIP => pin_of(bytes) }
      pkg = FreedoomPackage.new
      pkgmgr.register(pkg)
      yield pkg, bound(pkg).install_dir(Ver("0.12.1"))
    end
  end

  UPSTREAM = {
    "freedoom-0.12.1/COPYING.txt"   => "BSD\n",
    "freedoom-0.12.1/freedoom1.wad" => WAD,
    "freedoom-0.12.1/freedoom2.wad" => "the other game\n",
  }.freeze

  # The suite can run before the system's packages are installed.
  def needs_unzip
    skip "no unzip here" if `which unzip 2>/dev/null`.empty?
  end

  # The real thing, end to end: unzip(1), gzip(1), and what is left.
  def test_the_install_is_the_wad_compressed_and_no_more
    needs_unzip
    with_the_zip(UPSTREAM) do |pkg, dir|
      rc, out = run_cli("-s", "freedoom", "-q")
      assert_equal 0, rc, out
      assert_equal [".build_inputs", ".install", "freedoom1.wad.gz"],
                   Dir.children(dir).sort
      assert_equal WAD, Zlib::GzipReader.open(dir / "freedoom1.wad.gz", &:read)

      kv = Record.read(dir / BI::FILE)
      assert_equal [Recipe.digest(bound(pkg).build_steps)], kv["recipe"]
      refute_equal [Recipe.digest([])], kv["recipe"]
      assert_equal ["#{ZIP} #{pkgmgr.pins[ZIP]}"], kv["source"]
      refute (TC_STAGING / "freedoom").exist?
    end
  end

  # An interrupted build has compressed the wad already, or thrown it
  # away: what it left is not a source to build from.
  def test_what_an_interrupted_build_left_is_extracted_again
    needs_unzip
    with_the_zip(UPSTREAM) do |_, dir|
      left = TC_STAGING / "freedoom" / "0.12.1"
      FileUtils.mkdir_p(left)
      File.write(left / "freedoom1.wad.gz", "half of it")
      assert_equal 0, run_cli("-s", "freedoom", "-q").first
      assert_equal WAD, Zlib::GzipReader.open(dir / "freedoom1.wad.gz", &:read)
    end
  end

  # The installs there are: made by these commands, their records with
  # the digest of an empty recipe. They are current, and stale with the
  # first change to a step, as any other.
  def test_an_install_from_before_the_recipe_is_current_until_a_step_changes
    with_the_zip(UPSTREAM) do |pkg, dir|
      ran = [Run(argv: ["gzip", "-f", "freedoom1.wad"]),
             Prune(keep: ["freedoom1.wad.gz"])]
      assert_equal({ [] => ran }, pkg.former_recipes)

      fake_install(pkg)
      for format in 5..BI::FORMAT do
        old = [["format", format], ["recipe", Recipe.digest([])],
               ["source", "#{ZIP} #{pkgmgr.pins[ZIP]}"]]
        Record.write(dir / BI::FILE, old)
        assert_equal [0, ""], run_cli("--check-for-updates", "-q")

        pkg.define_singleton_method(:build_steps) { |v = nil|
          [Recipe::Run.new(argv: ["gzip", "-9f", "freedoom1.wad"]), *ran[1..]]
        }
        assert_equal [2, "NEEDS_REBUILD freedoom\n"],
                     run_cli("--check-for-updates", "-q")
        pkg.singleton_class.send(:remove_method, :build_steps)
        assert_equal Record.render(old), File.read(dir / BI::FILE)
      end
    end
  end
end
