# SPDX-License-Identifier: BSD-2-Clause
#
# A recipe digest has to be reproducible.
#
# It is the whole basis for "this install still matches its sources",
# so an answer that depends on anything but the sources makes the
# check worse than useless: it reports a rebuild that changes nothing,
# and the next person learns to ignore it.
#
# The one that got through: glycin's meson flags named its cross file
# with File.expand_path, which resolves against the current working
# directory. A staleness check runs wherever the caller stands, so
# CMake -- configuring from a build directory -- reported the glycin
# packages as stale while the identical check run from the repository
# root said they were fine.
#

require_relative 'test_helper'
require_relative '../glycin'
require_relative '../tcc'
require_relative '../package'

class TestRecipeDigestIsReproducible < Minitest::Test

  include TestHelper

  # Instantiated directly rather than fetched from the registry: this
  # asks about the class, and must not care what a neighbouring test
  # did to the package list.
  # tcc is here for the opposite reason to glycin's: its recipe NAMES a
  # value that lives inside the extracted source ($SRC_REF), which is
  # exactly what must not be read while computing a digest.
  PACKAGES = [HostLibglycinPackage, HostGlycinLoadersPackage,
              TccPackage].freeze

  def digest_from(dir, pkg)
    b = bound(pkg)
    return Dir.chdir(dir) { b.build_recipe_digest(b.default_ver) }
  end

  def test_the_digest_does_not_depend_on_the_working_directory
    Dir.mktmpdir("pkgmgr-cwd-") do |elsewhere|
      for klass in PACKAGES do
        pkg = klass.new
        assert_equal digest_from(MAIN_DIR.to_s, pkg),
                     digest_from(elsewhere, pkg),
                     "#{pkg.name}: the recipe digest moved with the cwd"
      end
    end
  end

  # The same statement, made where it is easier to read when it fails:
  # a flag that contains the directory the command was run from is a
  # flag that will not hash the same twice.
  # The token stays a token in the recipe. If it ever resolved while
  # the digest was being computed, the digest would depend on whether
  # a source tree happened to be there -- and on which one.
  def test_src_ref_is_not_resolved_into_the_recipe
    pkg = TccPackage.new
    steps = Recipe.all_argv(bound(pkg).build_steps).join(" ")

    assert_includes steps, "$SRC_REF",
                    "tcc no longer names the source ref"
    refute_includes steps, "98765e5e",
                    "the ref was baked into the recipe"
  end

  def test_no_flag_names_the_working_directory
    Dir.mktmpdir("pkgmgr-cwd-") do |elsewhere|
      for klass in PACKAGES do
        pkg = klass.new
        Dir.chdir(elsewhere) do
          flags = pkg.build_flags(pkg.default_ver).join(" ")
          refute_includes flags, elsewhere,
                          "#{pkg.name} names its own working directory"
        end
      end
    end
  end
end


#
# No recipe says what is only true of this machine, or of the shell
# that asks. A token stands in for every such value -- where the
# toolchain, the repository, the cache or a dependency is, the host's
# compiler, how many jobs a build may run -- so the digest is a
# function of the sources and the coordinates and nothing else.
#
# Two checks, over every recipe of the registry at every target and
# version it has: no step holds one of this machine's values, and the
# digest is the same when the machine is another one. The second is
# blind to a value read when the class was loaded, and the first to
# one it does not know to look for. A probe run by hand during the
# conversion of the recipes found forty absolute paths; the command
# of the host's compiler was not a path under the tree, so nothing
# looked for it, and six GCCs were stale to a shell with CC=clang.
#
class TestNoRecipeSaysTheMachine < Minitest::Test

  include TestHelper

  # The values of this machine that are paths, and so cannot be in a
  # step by coincidence. The number of jobs can, and a distro called
  # "arch": those are the other check's.
  VALUES = {
    "TC"           => TC.to_s,
    "MAIN_DIR"     => MAIN_DIR.to_s,
    "HOST_CC_CMD"  => HOST_CC_CMD,
    "HOST_CXX_CMD" => HOST_CXX_CMD,
  }.freeze

  # Another machine of the same kind, and another shell on it. The
  # variables are the ones a build system or a recipe may look at.
  # What a recipe reads of the KIND of machine, its arch and its OS,
  # is the ambient lint's to hold (R4).
  ANOTHER = {
    TC: Pathname("/elsewhere/toolchain"),
    TC_CACHE: Pathname("/elsewhere/toolchain/cache"),
    TC_STAGING: Pathname("/elsewhere/toolchain/staging"),
    HOST_CC_CMD: "/elsewhere/bin/cc-1",
    HOST_CXX_CMD: "/elsewhere/bin/c++-1",
    HOST_CC: "elsewhere-1.2.3",
    HOST_DISTRO: "elsewhere-9",
    BUILD_PAR: "987",
  }.freeze

  VARIABLES = %w[CC CXX AR LD CFLAGS CXXFLAGS CPPFLAGS LDFLAGS MAKEFLAGS
                 PKG_CONFIG_PATH PKG_CONFIG_LIBDIR HOME USER BUILD_PAR
                 CARGO_HOME RUSTFLAGS].freeze

  # The recipe of every package at every target it has one at -- a
  # recipe is only a recipe where its package builds: u-boot for an
  # arch with no board has no configuration to name -- and at every
  # version it can install, as {where => steps}.
  def recipes(packages)
    out = {}
    for arch in ALL_ARCHS.values do
      for board in arch.all_boards do
        for p in packages do
          b = p.at(scope.with(arch: arch, board: board))
          next if !b.supported?
          vers = b.installable_versions
          for v in vers.empty? ? [b.default_ver] : vers do
            out["#{p.name}:#{v} for #{arch.name}/#{board}"] = b.build_steps(v)
          end
        end
      end
    end
    return out
  end

  def elsewhere
    with_context(**ANOTHER) do
      with_saved_env(VARIABLES) do
        VARIABLES.each { |v| ENV[v] = "/elsewhere/#{v}" }
        Dir.mktmpdir("pkgmgr-cwd-") { |d| Dir.chdir(d) { yield } }
      end
    end
  end

  # What is wrong with the recipes of `packages`, as words.
  def said(packages)
    here = recipes(packages)
    there = elsewhere { recipes(packages) }
    return here.flat_map { |where, steps|
      text = Recipe.canon(steps)
      out = VALUES.select { |_, v| text.include?(v.b) }.map { |name, v|
        "#{where}: says #{name}, #{v}"
      }
      if Recipe.digest(steps) != Recipe.digest(there.fetch(where))
        out << "#{where}: another recipe on another machine"
      end
      out
    }
  end

  # The real recipes, in the real registry -- a recipe asks its
  # dependencies for their interfaces -- whatever fakes an earlier
  # test left registered.
  def test_no_recipe_says_a_value_of_the_machine
    with_real_registry do
      assert recipes(REAL_PACKAGES).length > REAL_PACKAGES.length
      assert_empty said(REAL_PACKAGES)
    end
  end

  # What a recipe names, a build gets: the compiler in effect, in the
  # words each build system wants it in, on the command line or in the
  # environment. That every build which needs one names it is
  # TestEveryBuildIsToldItsCompiler's to check.
  def test_a_build_gets_the_compiler_its_recipe_names
    flags = SystemCompiler.any_cpu_flags(Host.env.machine)
    cc  = [HOST_CC_CMD, *flags].join(" ")
    cxx = [HOST_CXX_CMD, *flags].join(" ")
    want = {
      "host_gmp"     => ["CC=#{cc} -std=gnu17", "CXX=#{cxx} -std=gnu++17"],
      "host_zstd"    => ["CC=#{cc}", "CXX=#{cxx}"],
      "host_mconf"   => ["HOSTCC=#{cc}", "HOSTCXX=#{cxx}"],
      "host_elfhack" => ["CC=#{cc}", "CXX=#{cxx}"],
    }
    with_real_registry do
      real = REAL_PACKAGES.map { |p| p.at(scope) }.select(&:supported?)
      got = real.to_h { |b|
        named = []
        Recipe.walk(b.build_steps) { |s|
          case s
          when Recipe::Run    then named.concat(s.argv)
          when Recipe::Within then named.concat(s.env.map { |kv| kv.join("=") })
          end
        }
        named = named.grep(/\$HOST_CC|\$HOST_CXX/).uniq
        [b.name, Package::BuildCtx.new(b, Pathname("/x/1.0.0"))
                                  .expand_all(named)]
      }.reject { |_, argv| argv.empty? }
      assert_equal want.slice(*got.keys), got.slice(*want.keys)
      assert_includes got.keys, "host_elfhack"
    end
  end

  class SaysTheCompiler < TestHelper::FakePackage
    AT_LOAD = "CXX=#{HOST_CXX_CMD}"
    def build_flags(ver = nil) = ["CC=#{HOST_CC_CMD}"]
    def build_steps(ver = default_ver) =
      super + [Within(env: { "X" => AT_LOAD }, steps: [])]
  end

  class SaysTheJobs < TestHelper::FakePackage
    def build_flags(ver = nil) = ["-j#{BUILD_PAR}"]
  end

  class SaysAVariable < TestHelper::FakePackage
    def build_steps(ver = default_ver) =
      super + [Write(path: "x", text: ENV["LDFLAGS"].to_s)]
  end

  # A check that cannot see a planted value reports nothing.
  def test_a_planted_value_is_seen
    reset_pkgmgr!
    found = ->(klass) {
      said([klass.new("planted", arch_list: [ALL_ARCHS["i386"]])])
        .map { |w| w.delete_prefix("planted:1.0.0 for i386/pc: ") }
    }
    assert_equal [
      "says HOST_CC_CMD, #{HOST_CC_CMD}", "says HOST_CXX_CMD, #{HOST_CXX_CMD}",
      "another recipe on another machine",
    ], found.call(SaysTheCompiler)
    assert_equal ["another recipe on another machine"], found.call(SaysTheJobs)
    assert_equal ["another recipe on another machine"],
                 found.call(SaysAVariable)
    assert_empty found.call(FakePackage)
  end
end


#
# What runs is the recipe, all of it, and what is applied before is the
# patches the record names. A package that builds in a method of its own
# has a digest that says nothing of it: freedoom's was that of an empty
# recipe, and no change to how it was built could make an install stale.
# So the flow is the base class's, for every package.
#
class TestABuildIsItsRecipe < Minitest::Test

  include TestHelper

  # The methods between "install this" and the steps, and between the
  # steps and their digest.
  FLOW = %i[install_impl install_held holding_the_build apply_patches
            patch_files patch_dirs build_files install_impl_internal
            run_build_steps build_recipe_digest].freeze

  ITS_OWN = {
    ["gnuefi", :install_impl] =>
      "builds for each arch it installs, by the recipe as it reads there",
  }.freeze

  def test_no_package_has_a_flow_of_its_own
    own = REAL_PACKAGES.flat_map { |p|
      FLOW.select { |m| p.class.instance_method(m).owner != Package }
          .map { |m| [p.name, m] }
    }
    assert_equal ITS_OWN.keys, own
  end

  # Nothing to build, or a recipe: one or the other, and said.
  def test_an_empty_recipe_is_of_a_package_with_nothing_to_build
    with_real_registry do
      for arch in %w[i386 riscv64] do
        a = ALL_ARCHS.fetch(arch)
        for p in REAL_PACKAGES do
          b = p.at(scope.with(arch: a, board: a.default_board))
          next if !b.supported?
          assert_equal b.nothing_to_build?, b.build_steps.empty?, p.name
        end
      end
    end
  end
end
