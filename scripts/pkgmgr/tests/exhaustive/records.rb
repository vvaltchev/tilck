# SPDX-License-Identifier: BSD-2-Clause
#
# THE RECORDS: every way an install's record can have come to be,
# judged.
#
# The worlds of the lane carry their records' verdicts, :ok or
# :changed: what a command line does WITH a verdict is what the lane
# checks. This is the other half, that the verdict is the right one.
# A case is what an install was built from, what there is now, which
# host compiler was in $CC then and which is now, and the format of
# the record that says it; the question is build_inputs_state_of, and
# the answer is Model.judge's. An install is put on disk for each,
# since a record is a file: some hundred cases, a second, so they all
# run in every `-t` (tests/test_record_lane.rb) and ahead of the shapes
# in the full lane.
#
# A record of an older format is written here the way it was written
# then. Until 6, a line for every patch there was, whichever
# architecture it is for. Until 5, the steps with the command of the
# compiler in them, digested as they are, and no line for the config
# the recipe copies in, which the install has a copy of. And in any of
# them, for a package that built around its recipe, the digest of an
# empty one. So the older schemes have one reader, the product's
# (BuildInputs.restate), and one writer, this file's, and neither is the
# other's code.
#

require 'fileutils'
require_relative 'domain'

module Exhaustive

  module Records

    # A host compiler, as the machine has it: the names $CC and $CXX
    # say, the version it answers with, and the files behind the names.
    # One is Debian's spelling of the default and one of an older gcc
    # beside it, one is clang's, which is one file with two names.
    # `commands` is what a build is given; `binaries`, the files, is
    # what a recipe of old said.
    Compiler = Struct.new(:name, :cxx, :id, :files) do
      def to_s = name
      def names = [name, cxx]
      def commands = names.map { |c| InitOnly.canonical_cmd(c) }
      def binaries = commands.map { |c| File.realpath(c) }
    end

    COMPILERS = [
      Compiler.new("gcc", "g++", "gcc-13.3.0", %w[gnu-gcc-13 gnu-g++-13]),
      Compiler.new("gcc-12", "g++-12", "gcc-12.4.0", %w[gnu-gcc gnu-g++]),
      Compiler.new("clang", "clang++", "clang-18.1.0", %w[clang-18 clang-18]),
    ].freeze

    FORMATS = [3, 4, 5, 6, BuildInputs::FORMAT].freeze

    # What the steps, the patches and the config were when the install
    # was made: as they are now, or as they are not. And the steps, said
    # by the recipe or silent: what ran, ran around a recipe that was
    # empty (Package#former_recipes).
    Case = Struct.new(:steps, :patches, :config, :then_cc, :now_cc,
                      :format) do
      def silent? = steps.start_with?("silent_")
      def ran = steps.to_s.delete_prefix("silent_").to_sym

      def to_s
        return "record: format #{format}, steps #{steps}, patches " \
               "#{patches}, config #{config}, built with #{then_cc}, " \
               "asked with #{now_cc}"
      end
    end

    SAME = :same
    OTHER = :other

    # The patches there are now: for every architecture, for the one of
    # the install, and for another. And how one of them can have been
    # another when the install was made, or not have been there yet.
    PATCH_DIR = "patches/host_recorded/1.0.0"
    COMMON = "a.diff"
    OWN = "#{HOST_ARCH.name}/b.diff"
    FOREIGN = "riscv64/c.diff"

    PATCHES = { COMMON => SAME, OWN => SAME, FOREIGN => SAME }.freeze
    PATCHES_THEN = {
      SAME           => {},
      common_other:  { COMMON => OTHER },
      own_other:     { OWN => OTHER },
      foreign_other: { FOREIGN => OTHER },
      foreign_new:   { FOREIGN => nil },
    }.freeze

    CONFIG = "other/recorded.config"

    # Read by the recipe, and never the same twice: its content is of
    # no consequence, as the package says, and is in no verdict.
    SEED = "other/seed"

    # A package of the tier that says the compiler is no part of an
    # install, with a recipe that passes it on, as the host GCC's, and
    # that copies a config in from the repository, as busybox's.
    # `flag` is what makes its steps others; `cc` is what they call
    # the compiler, and is a command in the recipes of old. `silent` is
    # the flag of the steps that ran while the recipe was empty.
    class Pkg < TestHelper::FakePackage

      def initialize(flag: SAME, cc: ["$HOST_CC", "$HOST_CXX"], silent: nil)
        super("host_recorded", on_host: true, host_tier: :distro,
              arch_list: ALL_HOST_ARCHS.values)
        @flag = flag
        @cc = cc
        @silent = silent
      end

      def former_recipes
        return @silent ? { [] => Pkg.new(flag: @silent).build_steps } : {}
      end

      def patch_root = MAIN_DIR / "patches"
      def kept_copy(file, dir) = dir / file.basename
      def incidental_files = [MAIN_DIR / SEED]

      def build_steps(ver = default_ver) = [
        Copy(from: "$SRC/#{CONFIG}", to: ".config"),
        Copy(from: "$SRC/#{SEED}", to: "seed"),
        Run(log: "configure.log", argv: [
          "../configure", "--flag=#{@flag}",
          "CC=#{@cc[0]} -std=gnu17", "CXX=#{@cc[1]} -std=gnu++17",
        ]),
        Within(env: { "HOSTCC" => @cc[0] }, steps: [
          Run(log: "build.log", argv: ["make", "-j$PAR"]),
        ]),
      ]
    end

    module_function

    def cases
      as_was = [SAME, OTHER]
      patches = PATCHES_THEN.keys
      one = COMPILERS.first(1)
      said = as_was.product(patches, as_was, COMPILERS, COMPILERS, FORMATS)
      silent = %i[silent_same silent_other].product(patches, as_was, one, one,
                                                    FORMATS)
      return (said + silent).map { |x| Case.new(*x) }
    end

    # The cases the implementation answers otherwise than the model,
    # as words.
    def problems
      h = Exhaustive.harness
      out = nil
      with_compilers do
        h.with_fake_tc do
          Dir.mktmpdir("pkgmgr-records-") do |src|
            h.with_context(MAIN_DIR: Pathname(src)) do
              out = cases.filter_map { |c| problem(h, c) }
            end
          end
        end
      end
      return out
    end

    # The machine: each compiler a link on PATH to the file its distro
    # keeps it in. Nothing runs them.
    def with_compilers
      Dir.mktmpdir("pkgmgr-compilers-") do |dir|
        for c in COMPILERS do
          for cmd, file in c.names.zip(c.files) do
            FileUtils.touch(File.join(dir, file))
            FileUtils.chmod(0755, File.join(dir, file))
            File.symlink(file, File.join(dir, cmd))
          end
        end
        with_saved_env(["PATH"]) do
          ENV["PATH"] = dir
          yield
        end
      end
    end

    def problem(h, c)
      want = judged_by_the_model(c)
      dir = built(h, c)
      got = with_cc(h, c.now_cc) {
        write_sources(patches: PATCHES, config: SAME, seed: "now")
        pkg = the_package(h, Pkg.new(silent: c.silent? ? c.ran : nil))
        inst = pkgmgr.world.of(pkg.name).first
        h.bound(pkg).build_inputs_state_of(inst)
      }
      return got == want ? nil : "#{c}\n  implementation: #{got}\n" \
                                 "  model:          #{want}"
    ensure
      FileUtils.rm_rf(dir) if dir
    end

    def judged_by_the_model(c)
      return Model.judge(inputs(c.ran, patches_then(c), c.config, c.then_cc),
                         inputs(SAME, PATCHES, SAME, c.now_cc))
    end

    def inputs(steps, patches, config, cc)
      files = Model.applied(patches, HOST_ARCH).merge(CONFIG => config)
      return Model::Inputs.new(steps: steps, cc: cc.name, files: files)
    end

    def patches_then(c) = PATCHES.merge(PATCHES_THEN.fetch(c.patches)).compact

    def with_cc(h, compiler)
      cc, cxx = compiler.commands
      return h.with_context(HOST_CC_CMD: cc, HOST_CXX_CMD: cxx,
                            HOST_CC: compiler.id) { yield }
    end

    # `pkg` as the whole registry: the package as it was, then as it
    # is.
    def the_package(h, pkg)
      h.reset_pkgmgr!
      pkgmgr.register(pkg)
      return pkg
    end

    # The repository, as far as a build of the package reads it.
    def write_sources(patches:, config:, seed:)
      FileUtils.rm_rf(MAIN_DIR / PATCH_DIR)
      for file, content in { CONFIG => config, SEED => seed,
                             **patches.transform_keys { |p|
                               "#{PATCH_DIR}/#{p}"
                             } } do
        FileUtils.mkdir_p((MAIN_DIR / file).dirname)
        File.write(MAIN_DIR / file, "#{content}\n")
      end
    end

    # The install, made when the world was as the case says it was:
    # by the product's own writer, and its record then said in the
    # terms of the case where those are not what it writes today.
    def built(h, c)
      return with_cc(h, c.then_cc) {
        write_sources(patches: patches_then(c), config: c.config, seed: "then")
        dir = h.fake_install(the_package(h, Pkg.new(flag: c.ran)))
        if c.format < BuildInputs::FORMAT || c.silent?
          FileUtils.cp(MAIN_DIR / CONFIG, dir)
          say_as_then(dir / BuildInputs::FILE, c)
        end
        dir
      }
    end

    # The record as the case's format had it: until 6 a line for every
    # patch; until 5 another digest of the recipe, and no file but the
    # patches; and until 3 another spelling of the lines. The digest is
    # that of an empty recipe where it was silent.
    def say_as_then(path, c)
      sep = c.format < 4 ? " " : ": "
      said = c.format < 6 ? { cc: c.then_cc.binaries } : {}
      patches = patches_then(c)
      patches = Model.applied(patches, HOST_ARCH) if c.format > 6
      files = patches.keys.map { |p| "#{MAIN_DIR}/#{PATCH_DIR}/#{p}" }
      files << (MAIN_DIR / CONFIG).to_s if c.format > 5
      steps = c.silent? ? [] : Pkg.new(flag: c.ran, **said).build_steps
      File.write(path, [
        ["format", c.format], ["recipe", Recipe.digest(steps)],
        *files.map { |f|
          ["file", "#{f.sub(MAIN_DIR.to_s, "$SRC")} " +
                   BuildInputs.digest_file(f)]
        },
      ].map { |k, v| "#{k}#{sep}#{v}\n" }.join)
    end
  end
end
