# SPDX-License-Identifier: BSD-2-Clause
#
# THE SYSTEM'S COMPILER, AS A RECIPE SAYS IT.
#
# Most of what runs on the host is built by the compiler that the machine
# came with: our own compilers and all that is in them, the build tools, the
# C library of each stack. That compiler makes code for the CPUs its distro
# chose. One that chose the later ones only (a GCC configured --with-arch)
# gives programs that stop at an illegal instruction on any other machine,
# and says nothing. So no build is left to that default: the compiler is
# told, in its own command, to make code for every CPU of the architecture,
# and the same recipe makes the same programs on every distro.
#
# In the command, and not in CFLAGS, because a CFLAGS is taken in place of
# what the package would compile itself with, its -O2 first of all. Every
# build system takes a compiler that is a command with options.
#
# This is the only place that says so. A recipe asks for its compiler
# (Package#system_compiler) in one of the ways a build can be told of one,
# and names none by itself: tests/test_system_compiler.rb holds every recipe
# to it. What a stack's own compiler builds needs no telling: GCC makes code
# for every CPU unless it is configured not to, and ours is not.
#
require_relative 'early_logic'

class SystemCompiler < Data.define(:cc, :cxx)

  # What tells a compiler to make code for every CPU of the architecture,
  # and for none in particular, by machine: from the file that the bash
  # bootstrap reads too, which builds Ruby.
  ANY_CPU_FLAGS = File.read(ConfTables.at("toolchain_conf"))
    .scan(/^ANY_CPU_FLAGS_(\w+)="([^"]*)"$/)
    .to_h { |machine, flags| [machine, flags.split.freeze] }.freeze

  # The flags for `machine` ("linux-x86_64"): none where the file has no
  # line for it, and a compiler there is left to its default.
  def self.any_cpu_flags(machine)
    return ANY_CPU_FLAGS.fetch(machine.tr("-", "_"), [])
  end

  # The compiler of `machine`. Its commands are the tokens of the one that
  # $CC names, or gcc; a package that only another can build names it.
  def self.for(machine, cc: "$HOST_CC", cxx: "$HOST_CXX")
    flags = any_cpu_flags(machine)
    return new(cc: [cc, *flags].join(" "), cxx: [cxx, *flags].join(" "))
  end

  # The same compiler, told besides which C and which C++ it is to read.
  def reading(c, cxx)
    return with(cc: "#{cc} -std=#{c}", cxx: "#{self.cxx} -std=#{cxx}")
  end

  # For a step's environment, where configure, cmake and ninja's own script
  # look for it.
  def env = { "CC" => cc, "CXX" => cxx }

  # For the command line of a configure or of a make.
  def vars = env.map { |k, v| "#{k}=#{v}" }

  # ...and of a make that is Kbuild's, where CC is the compiler of the
  # target, and this one builds the programs that run here.
  def kbuild_vars = ["HOSTCC=#{cc}", "HOSTCXX=#{cxx}"]
end
