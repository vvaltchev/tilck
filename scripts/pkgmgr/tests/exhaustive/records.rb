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
# since a record is a file: a few hundred cases, a tenth of a second,
# so they all run in every `-t` (tests/test_record_lane.rb) and ahead
# of the shapes in the full lane.
#
# A record of an older format is written here the way it was written
# then: the steps with the command of the compiler in them, digested
# as they are, and no line for the config the recipe copies in, which
# the install has a copy of. So the older scheme has one reader, the
# product's (BuildInputs.restate), and one writer, this file's, and
# neither is the other's code.
#

require 'fileutils'
require_relative 'domain'

module Exhaustive

  module Records

    # A host compiler, as the machine has it: the name $CC says, the
    # version it answers with, and the file behind the name. One is
    # Debian's spelling of the default and one of an older gcc beside
    # it, one is clang's.
    Compiler = Struct.new(:name, :cxx, :id, :file) do
      def to_s = name
      def commands = [name, cxx].map { |c| InitOnly.canonical_cmd(c) }
    end

    COMPILERS = [
      Compiler.new("gcc", "g++", "gcc-13.3.0", "linux-gnu-%s-13"),
      Compiler.new("gcc-12", "g++-12", "gcc-12.4.0", "linux-gnu-%s"),
      Compiler.new("clang", "clang++", "clang-18.1.0", "%s-18"),
    ].freeze

    FORMATS = [3, 4, 5, BuildInputs::FORMAT].freeze

    # What the steps, the patch and the config were when the install
    # was made: as they are now, or as they are not.
    Case = Struct.new(:steps, :patch, :config, :then_cc, :now_cc,
                      :format) do
      def to_s
        return "record: format #{format}, steps #{steps}, patch #{patch}, " \
               "config #{config}, built with #{then_cc}, asked with #{now_cc}"
      end
    end

    SAME = :same
    OTHER = :other

    PATCH = "patches/host_recorded/1.0.0/a.diff"
    CONFIG = "other/recorded.config"

    # Read by the recipe, and never the same twice: its content is of
    # no consequence, as the package says, and is in no verdict.
    SEED = "other/seed"

    # A package of the tier that says the compiler is no part of an
    # install, with a recipe that passes it on, as the host GCC's, and
    # that copies a config in from the repository, as busybox's.
    # `flag` is what makes its steps others; `cc` is what they call
    # the compiler, and is a command in the recipes of old.
    class Pkg < TestHelper::FakePackage

      def initialize(flag: SAME, cc: ["$HOST_CC", "$HOST_CXX"])
        super("host_recorded", on_host: true, host_tier: :distro,
              arch_list: ALL_HOST_ARCHS.values)
        @flag = flag
        @cc = cc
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
      return as_was.product(as_was, as_was, COMPILERS, COMPILERS, FORMATS)
                   .map { |x| Case.new(*x) }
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
          for cmd in [c.name, c.cxx] do
            file = format(c.file, cmd)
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
      want = Model.judge(inputs(c.steps, c.patch, c.config, c.then_cc),
                         inputs(SAME, SAME, SAME, c.now_cc))
      dir = built(h, c)
      got = with_cc(h, c.now_cc) {
        write_sources(patch: SAME, config: SAME, seed: "now")
        pkg = the_package(h, Pkg.new)
        inst = pkgmgr.world.of(pkg.name).first
        h.bound(pkg).build_inputs_state_of(inst)
      }
      return got == want ? nil : "#{c}\n  implementation: #{got}\n" \
                                 "  model:          #{want}"
    ensure
      FileUtils.rm_rf(dir) if dir
    end

    def inputs(steps, patch, config, cc)
      return Model::Inputs.new(steps: steps, cc: cc.name,
                               files: { PATCH => patch, CONFIG => config })
    end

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
    def write_sources(patch:, config:, seed:)
      for file, content in { PATCH => patch, CONFIG => config,
                             SEED => seed } do
        FileUtils.mkdir_p((MAIN_DIR / file).dirname)
        File.write(MAIN_DIR / file, "#{content}\n")
      end
    end

    # The install, made when the world was as the case says it was:
    # by the product's own writer, and its record then said in the
    # terms of the case's format where that is not today's.
    def built(h, c)
      return with_cc(h, c.then_cc) {
        write_sources(patch: c.patch, config: c.config, seed: "then")
        dir = h.fake_install(the_package(h, Pkg.new(flag: c.steps)))
        if c.format < BuildInputs::FORMAT
          FileUtils.cp(MAIN_DIR / CONFIG, dir)
          old = Pkg.new(flag: c.steps, cc: c.then_cc.commands)
          say_in(dir / BuildInputs::FILE, c.format,
                 Recipe.digest(old.build_steps))
        end
        dir
      }
    end

    # The record as `format` had it: another digest of the recipe, no
    # file but the patches, and until 3 another spelling of the lines.
    def say_in(path, format, digest)
      sep = format < 4 ? " " : ": "
      patches = Record.read(path)["file"].grep(/\.diff /)
      File.write(path, [["format", format], ["recipe", digest],
                        *patches.map { |v| ["file", v] }]
                         .map { |k, v| "#{k}#{sep}#{v}\n" }.join)
    end
  end
end
