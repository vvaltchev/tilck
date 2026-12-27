# SPDX-License-Identifier: BSD-2-Clause
#
# WHAT THE SYSTEM'S COMPILER BUILDS, it builds for every CPU of the
# architecture, and no recipe says so by itself.
#
# A distro chooses for which CPUs its compiler makes code when nobody says,
# and a machine where that is the first x86-64 shows nothing of a recipe that
# forgot to say: the install is right there, and does not start elsewhere.
# So it is the recipes that are looked at, and not what they make. They are
# data (recipe.rb), and TestEveryBuildIsToldItsCompiler walks all of them, of
# every package at every version it has, as each kind of host would read it.
#

require_relative 'test_helper'
require_relative '../system_compiler'

class TestSystemCompiler < Minitest::Test

  include TestHelper

  X86 = SystemCompiler.for("linux-x86_64")

  def test_it_is_told_to_make_code_for_every_cpu
    assert_equal "$HOST_CC -mtune=generic -march=x86-64", X86.cc
    assert_equal "$HOST_CXX -mtune=generic -march=x86-64", X86.cxx
    assert_equal ["-mtune=generic", "-march=armv8-a"],
                 SystemCompiler.any_cpu_flags("linux-aarch64")
    assert_equal ["-mtune=generic", "-march=x86-64"],
                 SystemCompiler.any_cpu_flags("freebsd-x86_64")
  end

  # Apple's compiler assumes the first CPU there was of its machines, and
  # nobody else makes one for them.
  def test_a_machine_with_no_line_leaves_it_to_its_default
    mac = SystemCompiler.for("macos-aarch64")
    assert_equal ["$HOST_CC", "$HOST_CXX"], [mac.cc, mac.cxx]
  end

  def test_a_package_can_name_another
    gcc = SystemCompiler.for("linux-x86_64", cc: "gcc", cxx: "g++")
    assert_equal "gcc -mtune=generic -march=x86-64", gcc.cc
    assert_equal "g++ -mtune=generic -march=x86-64", gcc.cxx
  end

  def test_the_ways_a_build_can_be_told
    c = SystemCompiler.new(cc: "a -x", cxx: "b -y")
    assert_equal({ "CC" => "a -x", "CXX" => "b -y" }, c.env)
    assert_equal ["CC=a -x", "CXX=b -y"], c.vars
    assert_equal ["HOSTCC=a -x", "HOSTCXX=b -y"], c.kbuild_vars
    assert_equal ["CC=a -x -std=gnu17", "CXX=b -y -std=gnu++17"],
                 c.reading("gnu17", "gnu++17").vars
  end

  def test_the_host_and_its_packages_have_the_same_one
    pkg = bound(FakePackage.new("host_thing", on_host: true))
    assert_equal SystemCompiler.for(Host.env.machine), pkg.system_compiler
    assert_equal pkg.system_compiler, scope.host.system_compiler
  end

  # The bootstrap builds Ruby with the flags as bash reads them.
  def test_bash_reads_the_same_flags
    conf = MAIN_DIR / "other/toolchain_conf"
    refute_empty SystemCompiler::ANY_CPU_FLAGS
    for machine, flags in SystemCompiler::ANY_CPU_FLAGS do
      out, st = Open3.capture2("bash", "-c", <<~SH, "bash", conf.to_s, machine)
        source "$1"
        name="ANY_CPU_FLAGS_$2"
        echo "${!name}"
      SH
      assert st.success?
      assert_equal flags.join(" "), out.strip, machine
    end
  end
end


class TestEveryBuildIsToldItsCompiler < Minitest::Test

  include TestHelper

  # Every kind of host there is.
  HOSTS = { "linux"   => %w[x86_64 aarch64],
            "freebsd" => %w[x86_64],
            "macos"   => %w[aarch64] }.flat_map { |os, archs|
    archs.map { |a| Host.env.with(os: os, arch: ALL_HOST_ARCHS.fetch(a)) }
  }.freeze

  # The one that every package runs on, whichever this one is.
  LINUX = HOSTS.first

  # Commands that run with no compiler told, each with the reason. A new
  # entry is a command that compiles nothing which gets installed.
  NOT_TOLD = {
    "host_libffi: ./autogen.sh" =>
      "makes a configure, and the stack's compiler does the rest",
    "host_linux_headers: make headers_install" =>
      "copies headers; the programs that it copies them with are the " \
      "kernel's own and stay in its tree",
  }.freeze

  # Packages with a compiler of another name than $HOST_CC.
  OF_ANOTHER_NAME = {
    "host_glibc" => "GCC alone compiles it, and $HOST_CC may be clang",
  }.freeze

  # Only a compiler: not a path that has one's name for a directory, nor a
  # program that the package itself installs, or the stack, nor a language
  # in a list of them.
  COMPILER = %r{
    (?<![\w$/.,+-])
    (?:(?:/usr)?(?:/local)?/bin/)?
    (?:gcc|g\+\+|cc|c\+\+|clang|clang\+\+)(?:-?\d+)?
    (?![\w+./-])
  }x

  # An optimization of ours, or a CPU. zstd's MOREFLAGS and the like are
  # beside what upstream compiles with, and may say neither.
  LEVEL = /(?<![\w-])-(O\w*|flto\S*|m(?:arch|tune|cpu)=\S*)/

  # Where flags of ours would be taken in place of the package's own. Kbuild's
  # HOSTCFLAGS is another case of it, and not here: that is how a make of its
  # kind gets the directories that a dependency publishes (BuildEnv).
  REPLACED = /\AC(XX)?FLAGS\z/

  # Not a build of the system's compiler: the environment has another.
  OTHERS = %i[stack_toolchain cargo].freeze

  # One command of a recipe: what it is given, the variables by which it can
  # be told its compiler, and whether a command before it in the same place
  # was, as `make` after a configure.
  Command = Data.define(:argv, :env, :names, :told_before) do
    def said = env.map { |k, v| "#{k}=#{v}" } + argv
    def told? = said.any? { |w| names.include?(w[/\A(\w+)=/, 1]) }
  end

  # The commands in the recipe of `b` that the system's compiler may have a
  # part in. The CC of a package of a target is the cross compiler, and says
  # nothing of the programs it builds for this machine.
  def commands(b, ver = b.default_ver, &block)
    names = b.on_host ? %w[CC HOSTCC] : %w[HOSTCC]
    commands_in(b.build_steps(ver), names, {}, &block)
  end

  def commands_in(steps, names, env, &block)
    told = false
    for s in steps do
      case s
      when Recipe::Within
        next if OTHERS.include?(s.env_from)
        commands_in(s.steps, names, env.merge(s.env), &block)
      when Recipe::ForEach
        commands_in(s.steps, names, env, &block)
      when Recipe::Run, Recipe::Capture
        c = Command.new(argv: s.argv, env: env, names: names,
                        told_before: told)
        block.call(c)
        told ||= c.told?
      end
    end
  end

  # A program that the package just installed, which is not of the host.
  def its_own?(c) = c.argv.first.start_with?("$INSTALL/")

  # What is wrong with the recipe of `b`, a package bound to a host, at
  # `ver`, as words.
  def said_wrong(b, ver)

    host = b.scope.host
    told = [host.system_compiler]
    if OF_ANOTHER_NAME.key?(b.name)
      told << host.system_compiler(cc: "gcc", cxx: "g++")
    end
    owners = Regexp.union(told.flat_map { |t| [t.cxx, t.cc] })
    out = []

    commands(b, ver) { |c|
      line = c.argv.first(2).join(" ")

      if !its_own?(c) && !c.told? && !c.told_before &&
          !NOT_TOLD.key?("#{b.name}: #{line}")
        out << "`#{line}` is not told its compiler"
      end

      for w in c.said do
        # what is left when the owner's words are taken out of it
        rest = w.gsub(/#{owners}(?!\S)/, "")
        out << "`#{line}` names a compiler by itself: #{w}" if
          rest.match?(COMPILER) || rest.match?(/\$HOST_(CC|CXX)\b/)
        out << "`#{line}` chooses how it compiles: #{w}" if
          rest.match?(LEVEL) || w[/\A[^=]*/].match?(REPLACED)
      end
    }
    return out.uniq
  end

  # Those of `packages` that build on `host`, as they are there.
  def on(host, packages)
    at = Scope.new(**scope.to_h.merge(host: host))
    return packages.select(&:on_host).map { |p| p.at(at) }
                   .select(&:supported?)
  end

  # What is wrong with the recipes of `packages`, on each of `hosts`.
  def wrong(packages, hosts: HOSTS)
    return hosts.flat_map { |host|
      on(host, packages).flat_map { |b|
        vers = b.installable_versions
        (vers.empty? ? [b.default_ver] : vers).flat_map { |v|
          said_wrong(b, v).map { |w| "#{b.name}:#{v} on #{host.machine}: #{w}" }
        }
      }
    }
  end

  def test_every_build_of_the_systems_compiler_takes_it_from_its_owner
    with_real_registry do
      assert_empty wrong(REAL_PACKAGES)
    end
  end

  # Whom it sees: a list to compare with, so that a walk which skips a
  # package shows. What is missing on a host is what does not run there.
  def test_the_packages_it_holds_to_it
    with_real_registry do
      seen = HOSTS.to_h { |host|
        names = on(host, REAL_PACKAGES).select { |b|
          found = false
          commands(b) { |c| found ||= c.told? }
          found
        }
        [host.machine, names.map(&:name).sort]
      }
      everywhere = %w[host_elfhack host_gtest host_mconf host_mtools
                      host_ncurses]
      world = %w[host_binutils host_gcc host_glibc host_gmp host_gperf
                 host_isl host_mpc host_mpfr host_ninja host_zstd]
      assert_equal({ "linux-x86_64"   => (everywhere + world).sort,
                     "linux-aarch64"  => everywhere,
                     "freebsd-x86_64" => everywhere,
                     "macos-aarch64"  => everywhere }, seen)
    end
  end

  # An exception that outlives what it was for is a hole.
  def test_the_exceptions_are_still_needed
    with_real_registry do
      here = on(LINUX, REAL_PACKAGES).to_h { |b| [b.name, b] }
      lines = []
      for name, b in here do
        commands(b) { |c|
          lines << "#{name}: #{c.argv.first(2).join(" ")}" if !c.told?
        }
      end
      assert_empty NOT_TOLD.keys - lines
      for name in OF_ANOTHER_NAME.keys do
        refute_equal LINUX.system_compiler, here[name].system_compiler
      end
    end
  end

  # A package of a target can leave a program of the HOST in its install, and
  # Tilck's build can run it from there: built on one machine, run on another,
  # as any package of the host. So its recipe is held to the same.
  #
  # Which packages those are, their recipes do not say: a file is a file. It
  # is said by who runs the program. A board names the one that makes its
  # image, BOARD_BSP_MKIMAGE in its board_bsp.cmake, and no other program is
  # run from the install of a package of a target: what CMake and
  # build_fatpart take from those are libraries, headers and files for the
  # image. By board: the package, and the program in its install.
  OF_A_BOARD = {
    "riscv64/licheerv-nano" => [
      "licheerv_nano_boot",
      "u-boot-2021.10/build/sg2002_licheervnano_sd/tools/mkimage",
    ],
    "riscv64/qemu-virt" => ["uboot", "tools/mkimage"],
  }.freeze

  # Those that are not held to it, each with the reason.
  NOT_HELD = {
    "licheerv_nano_boot" =>
      "the vendor's scripts call the make that compiles it, several levels " \
      "down, and pass on no compiler; its makefile has `HOSTCC = cc`",
  }.freeze

  # What the board of `file` says of that program: the package and the path,
  # with the variables that the file sets put in their places.
  def program_of_the_board(file)
    set = file.read.scan(/^set\(\s*(\w+)\s+"?([^\s")]+)"?\s*\)/).reverse.to_h
    path = set["BOARD_BSP_MKIMAGE"]
    return nil if path.nil?

    # one pass for each variable there is: no more can be inside another
    set.length.times {
      path = path.gsub(/\$\{(\w+)\}/) { set.fetch($1, $&) }
    }
    inside = %r{\A\$\{TCROOT_ARCH_DIR\}/(\w+)/\$\{VER_\w+\}/(.+)\z}
    return inside.match(path)&.captures || [path]
  end

  # Both ways: a board that comes with a program of another package, and one
  # on the list that nobody runs any more.
  def test_the_programs_of_the_host_that_the_boards_run
    files = Pathname.glob(MAIN_DIR / "other/bsp/*/*/board_bsp.cmake")
    said = files.to_h { |f|
      [f.dirname.relative_path_from(MAIN_DIR / "other/bsp").to_s,
       program_of_the_board(f)]
    }
    assert_equal OF_A_BOARD, said.compact
    boards = ALL_ARCHS.values.flat_map { |a|
      a.all_boards.map { |board| "#{a.name}/#{board}" }
    }
    assert_equal boards.sort, said.keys.sort, "a board with no such file"
  end

  def test_a_package_with_a_program_that_a_board_runs_is_held_to_it
    with_real_registry do
      for board, (name, file) in OF_A_BOARD do
        arch, board = board.split("/")
        for host in HOSTS do
          at = scope.with(arch: ALL_ARCHS[arch], board: board)
          b = pkgmgr.get(name).at(Scope.new(**at.to_h.merge(host: host)))
          next if !b.supported?
          wrong = said_wrong(b, b.default_ver)
          if NOT_HELD.key?(name)
            refute_empty wrong, "#{name} is right: off the list"
          else
            assert_empty wrong, "#{name} on #{host.machine}"
            assert_includes b.expected_files.map(&:first), file
          end
        end
      end
    end
  end

  # The compiler of a target is not the one that builds for this machine.
  def test_a_package_of_a_target_is_told_by_hostcc_alone
    reset_pkgmgr!
    pkg = FakePackage.new("planted")
    said = ->(argv) {
      pkg.define_singleton_method(:build_steps) { |ver = nil|
        [Recipe::Run.new(argv: argv)]
      }
      said_wrong(bound(pkg), nil)
    }
    assert_equal ["`make CC=i686-linux-gcc` is not told its compiler"],
                 said.call(["make", "CC=i686-linux-gcc"])
    assert_empty said.call(["make",
                            *scope.host.system_compiler.kbuild_vars])
  end

  # Recipes that are wrong, by what is wrong with them.
  PLANTED = {
    "forgets it" => [
      ->(b) { [Run(argv: ["./configure", "--x"]), Run(argv: ["make"])] },
      ["`./configure --x` is not told its compiler",
       "`make` is not told its compiler"],
    ],
    "tells another place" => [
      ->(b) { [Within(env: b.system_compiler.env, steps: []),
               Run(argv: ["cmake", ".."])] },
      ["`cmake ..` is not told its compiler"],
    ],
    "names one" => [
      ->(b) { [Run(argv: ["make", "CC=gcc"]),
               Run(argv: ["make", "HOSTCC=/usr/bin/cc -march=x86-64"])] },
      ["`make CC=gcc` names a compiler by itself: CC=gcc",
       "`make HOSTCC=/usr/bin/cc -march=x86-64` names a compiler by " \
       "itself: HOSTCC=/usr/bin/cc -march=x86-64",
       "`make HOSTCC=/usr/bin/cc -march=x86-64` chooses how it compiles: " \
       "HOSTCC=/usr/bin/cc -march=x86-64"],
    ],
    "forgets the CPU" => [
      ->(b) { [Run(argv: ["make", "CC=$HOST_CC"])] },
      ["`make CC=$HOST_CC` names a compiler by itself: CC=$HOST_CC"],
    ],
    "chooses a level" => [
      ->(b) { [Within(env: { **b.system_compiler.env, "CFLAGS" => "-g" },
                      steps: [Run(argv: ["make", "X=-O3"])])] },
      ["`make X=-O3` chooses how it compiles: CFLAGS=-g",
       "`make X=-O3` chooses how it compiles: X=-O3"],
    ],
    "does it right" => [
      ->(b) { [Within(env: b.system_compiler.env, steps: [
                 Run(argv: ["./configure"]), Run(argv: ["make"]),
               ]),
               Run(argv: ["make", *b.system_compiler.kbuild_vars]),
               Run(argv: ["make", "install"]),
               Capture(bind: "x", argv: ["$INSTALL/bin/gcc", "-v"]),
               Within(env_from: :stack_toolchain, steps: [
                 Run(argv: ["./configure", "CC=gcc"]),
               ])] },
      [],
    ],
  }.freeze

  # A check that cannot see a planted fault reports nothing.
  def test_a_planted_fault_is_seen
    reset_pkgmgr!
    for name, (steps, want) in PLANTED do
      pkg = FakePackage.new("host_planted", on_host: true)
      pkg.define_singleton_method(:build_steps) { |ver = nil|
        instance_exec(self, &steps)
      }
      got = wrong([pkg], hosts: [LINUX]).map { |w| w.sub(/\A.*?: /, "") }
      assert_equal want, got, "a recipe that #{name}"
    end
  end
end
