# SPDX-License-Identifier: BSD-2-Clause

require_relative 'arch'
require_relative 'term'
require_relative 'program'

require 'pathname'
require 'etc'
require 'find'
require 'shellwords'

# Global, generic constants.
KB = 1024
MB = 1024 * KB

# Basic constants specific to this project.
OS = Etc.uname.fetch(:sysname)
RUBY_SOURCE_DIR = Pathname.new(File.realpath(__dir__))
MAIN_DIR = Pathname.new(RUBY_SOURCE_DIR.parent.parent)
GITHUB = "https://github.com"

# THE TABLES the package manager works by, under other/: the versions,
# the pins, the name of the toolchain's directory. Whoever reads one
# names it through here, and so it is among the files that decide what
# the package manager answers, with no list for anybody to keep
# (PackageManager#check_inputs).
module ConfTables

  @named = []

  def self.at(*parts)
    path = MAIN_DIR.join("other", *parts)
    @named |= [path]
    return path
  end

  # Those named so far.
  def self.files = @named.select(&:file?)
end

# Read from other/toolchain_conf, which the bash bootstrap sources,
# so that the two halves cannot disagree about where the toolchain is.
DEFAULT_TC_NAME = File.read(ConfTables.at("toolchain_conf"))
  .lines.grep(/\ATOOLCHAIN_DIR_NAME=/).first.to_s.split("=", 2).last.to_s.strip

if DEFAULT_TC_NAME.empty?
  raise "TOOLCHAIN_DIR_NAME missing from other/toolchain_conf"
end

# Generic utils
def getenv(name, default)
  val = ENV[name].to_s
  return !val.empty? ? val : default
end

# PowerAssert's message is worth its price only when there is a
# failure to explain, and its price is steep: it enables a TracePoint
# and READS THE SOURCE FILE to reconstruct the expression, once per
# call, whether or not the assertion holds.
#
# It was paying that on every assert. A plain `-l` spends about eighty
# per cent of its time inside PowerAssert, two thirds of it in the
# File.exist? that goes with re-opening the source -- for assertions
# that all passed.
#
# So the block is evaluated directly first. Only a failure goes
# through PowerAssert, which re-evaluates the expression to describe
# it: an assertion that is not side-effect free was already a bug, and
# this is the path that raises anyway.
def assert(&expr)
  return true if expr.call

  # Required here, not at the top: power_assert costs about 8 ms to
  # load -- it pulls in ripper and installs TracePoint hooks -- and a
  # run in which no assertion fails never needs a line of it.
  require 'power_assert'

  PowerAssert.start(expr, assertion_method: __method__) do |ctx|
    ctx.yield
    raise "Assertion failed:\n#{ctx.message}"
  end
end

# The prefixes are coloured when the stream they are written to is a
# terminal: $stdout, which a pipe or a test replaces, not the
# process's own.
def info(msg)
  infoStr = $stdout.tty?? Term.makeBlue("INFO") : "INFO"
  puts "#{infoStr}: #{msg}"
end

def warning(msg)
  warnStr = $stdout.tty?? Term.makeYellow("WARNING") : "WARNING"
  puts "#{warnStr}: #{msg}"
end

def error(msg)
  errStr = $stdout.tty?? Term.makeRed("ERROR") : "ERROR"
  puts "#{errStr}: #{msg}"
end

def mkpathname(path_str) = Pathname.new(path_str)

def make_gh_rel_download(user, proj, tag)
  return "#{GITHUB}/#{user}/#{proj}/releases/download/#{tag}"
end

class LocalError < StandardError
end

module FileShortcuts
  module_function
  def exist?(...)      = File.exist?(...)
  def file?(...)       = File.file?(...)
  def symlink?(...)    = File.symlink?(...)
  def directory?(...)  = File.directory?(...)
  def readable?(...)   = File.readable?(...)
  def writable?(...)   = File.writable?(...)
  def executable?(...) = File.executable?(...)
  def basename(...)    = File.basename(...)
  def dirname(...)     = File.dirname(...)
  def extname(...)     = File.extname(...)
  def stat(...)        = File.stat(...)
  def lstat(...)       = File.lstat(...)
  def readlink(...)    = File.readlink(...)
  def expand_path(...) = File.expand_path(...)
  def realpath(...)    = File.realpath(...)
end

module FileUtilsShortcuts
  module_function
  def chdir(...)       = FileUtils.chdir(...)
  def getwd()          = FileUtils.getwd()
  def mkdir(...)       = FileUtils.mkdir(...)
  def mkdir_p(...)     = FileUtils.mkdir_p(...)
  def rm(...)          = FileUtils.rm(...)
  def rm_f(...)        = FileUtils.rm_f(...)
  def rm_r(...)        = FileUtils.rm_r(...)
  def rm_rf(...)       = FileUtils.rm_rf(...)
  def mv(...)          = FileUtils.mv(...)
  def symlink(...)     = FileUtils.symlink(...)
  def ln_s(...)        = FileUtils.ln_s(...)
  def ln_sf(...)       = FileUtils.ln_sf(...)
  def cp(...)          = FileUtils.cp(...)
  def cp_r(...)        = FileUtils.cp_r(...)
  def rmdir(...)       = FileUtils.rmdir(...)
end

# Monkey-patch String and NilClass to support blank? like in Rails.
class String
  def blank? = strip.empty?
  def _ = gsub("-", "_")  # Custom to this package manager
end

class NilClass
  def blank? = true
end

# Do the same for other built-in types, for convenience.
class TrueClass
  def blank? = false
end

class FalseClass
  def blank? = true
end

class Array
  def blank? = empty?
end

class Hash
  def blank? = empty?
end

class Object
  def blank? = false
end

def chdir!(path, &block)
  FileUtils.mkdir_p(path)
  block ? FileUtils.chdir(path, &block) : FileUtils.chdir(path)
end

module InitOnly

  module_function

  def get_tc_root
    parent = getenv("TCROOT_PARENT", MAIN_DIR)
    tcroot = getenv(
      "TCROOT", File.join(parent, DEFAULT_TC_NAME)
    )
    return Pathname.new(tcroot)
  end

  def get_host_arch(arch)

    # Translation table, necessary to handle the case where uname -m
    # returned "amd64" instead of "x86_64".
    table = {
      "amd64" => "x86_64",
      "arm64" => "aarch64"
    }

    tilck_name = table[arch]
    obj = ALL_HOST_ARCHS[arch] || ALL_HOST_ARCHS[tilck_name]

    if !obj
      error "Host architecture not supported: #{arch}"
      exit 1
    end

    return obj
  end

  def get_arch(arch)
    obj = ALL_ARCHS[arch]
    if !obj
      error "Architecture not supported: #{arch}"
      exit 1
    end
    return obj
  end

  # Map uname's sysname to a short, lowercase OS token used in paths.
  def get_host_os
    case OS
      when "Linux"   then "linux"
      when "Darwin"  then "macos"
      when "FreeBSD" then "freebsd"
    else
      error "Unsupported host OS: #{OS}"
      exit 1
    end
  end

  # Parse /etc/os-release into a { KEY => value } hash, stripping quotes.
  # A rolling distro says so (BUILD_ID=rolling: Arch, Manjaro, openSUSE
  # Tumbleweed spells it too), or is a derivative of one (ID_LIKE=arch:
  # Omarchy, EndeavourOS, ...), or has no VERSION_ID to offer.
  def rolling_distro?(data)
    return true if data["BUILD_ID"] == "rolling"
    return true if data["ID_LIKE"].to_s.split.include?("arch")
    return true if data["ID"] == "arch"
    return true if data["VERSION_ID"].nil?
    return false
  end

  def parse_os_release
    path = "/etc/os-release"
    if !File.file?(path)
      error "#{path} not found: cannot detect the Linux distro"
      exit 1
    end
    data = {}
    File.read(path).each_line do |line|
      line = line.strip
      next if line.empty? || line.start_with?("#")
      k, v = line.split("=", 2)
      next if k.nil? || v.nil?
      v = v.sub(/\A"(.*)"\z/, '\1')
      data[k] = v
    end
    return data
  end

  # Return a distro slug like "ubuntu-22.04", "macos-14.3", "freebsd-14.0"
  # -- or "arch", "omarchy": the ID alone, for a rolling distro.
  #
  # The slug is the <env> of every host package that links the distro's
  # libraries. On a fixed-release distro the release IS a library set
  # its maintainers tested together, so "ubuntu-22.04" says what such a
  # package needs. A rolling distro has no such set: Arch's os-release
  # says BUILD_ID=rolling and carries no VERSION_ID at all (its
  # container image puts the image's build date there), and a
  # derivative's VERSION_ID (Omarchy 4.0.4) versions the desktop layer
  # and moves every week while the libraries move on Arch's schedule.
  # A slug that changed on every point release stranded every
  # distro-tier install for nothing, and one that required VERSION_ID
  # refused to run on Arch itself. What a rolling distro's package
  # needs is the exact libraries it was built against, which
  # .build_inputs records per install (BuildInputs, syslib lines) and
  # --check-for-updates compares.
  #
  # Kept in sync with detect_host_env in scripts/bash_build_toolchain
  # and with the HOST_DISTRO block of CMakeLists.txt, which read the
  # same file before Ruby is available and after it, respectively.
  def get_host_distro(host_os)
    case host_os
      when "linux"
        data = parse_os_release()
        id = data["ID"]
        if id.nil?
          error "/etc/os-release is missing ID"
          exit 1
        end
        return id if rolling_distro?(data)
        ver = data["VERSION_ID"]
        if ver.nil?
          error "/etc/os-release is missing VERSION_ID (and does not " \
                "say BUILD_ID=rolling)"
          exit 1
        end
        return "#{id}-#{ver}"
      when "macos"
        ver = `sw_vers -productVersion 2>/dev/null`.strip
        if ver.empty?
          error "Could not run `sw_vers -productVersion`"
          exit 1
        end
        # Use only major.minor (e.g. "26.4") so a minor-patch bump like
        # 26.4 -> 26.4.1 doesn't orphan the distro subtree.
        ver = ver.split(".").first(2).join(".")
        return "macos-#{ver}"
      when "freebsd"
        ver = `uname -r 2>/dev/null`.strip.split("-").first
        if ver.nil? || ver.empty?
          error "Could not run `uname -r`"
          exit 1
        end
        return "freebsd-#{ver}"
    else
      error "Unsupported host OS: #{host_os}"
      exit 1
    end
  end

  # Run `cc -v` and extract [family, version] from the output.
  # Both GCC and Clang emit "<family> version X.Y.Z" on stderr.
  def detect_cc_info(cc)
    out = `#{Shellwords.escape(cc)} -v 2>&1`
    if out.empty?
      error "Could not run compiler: #{cc}"
      exit 1
    end
    if (m = out.match(/clang version\s+(\d+(?:\.\d+)+)/i))
      return ["clang", m[1]]
    end
    if (m = out.match(/gcc version\s+(\d+(?:\.\d+)+)/i))
      return ["gcc", m[1]]
    end
    error "Cannot identify compiler: #{cc}"
    puts out
    exit 1
  end

  # A command as the shell would run it, spelled one way however the
  # environment spelled it: the directory it is in, found on PATH for a
  # bare one and with its links followed, and its name there. cmake
  # hands its children CC=/usr/bin/gcc, the shell hands them CC=gcc.
  #
  # The name is kept, and a link behind it is not followed, because a
  # program can be another one by another name. clang++ is a link to
  # clang, and in the end to clang-23, which is the C driver: it
  # compiles C++ and cannot link it. ccache is the compiler whose name
  # the link to it has. A command that is not found is returned as
  # typed, for detect_cc_info to report.
  def canonical_cmd(cmd)
    name = File.basename(cmd)
    dirs = cmd.include?("/") ? [File.dirname(cmd)]
                             : ENV.fetch("PATH", "").split(File::PATH_SEPARATOR)
    dir = dirs.find { |d|
      f = File.join(d, name)
      File.file?(f) && File.executable?(f)
    }
    return dir ? File.join(File.realpath(dir), name) : cmd
  end

  # The file a command is in the end, every link followed; the command
  # as typed where it is not found. Not what to call it by: see above.
  def binary_of(cmd)
    return File.realpath(canonical_cmd(cmd))
  rescue SystemCallError
    return cmd
  end

  # Determine the host compiler from $CC (defaults to "gcc"): the
  # command itself, canonical, and its family+version. Both are
  # published, because a recipe that has to tell the compiler which
  # C its sources are written in needs the command, as the token
  # $HOST_CC (Package#build_tokens) -- and a recipe that guessed "cc"
  # or "gcc" for itself would be a second answer to a question with
  # one owner. If $CXX is also set, require that it points to the same
  # family+version. If only $CXX is set, fail with a clear message.
  def get_host_cc
    cc  = ENV["CC"].to_s
    cxx = ENV["CXX"].to_s

    if cc.empty? && !cxx.empty?
      error "CXX is set but CC is not."
      error "Please set CC so the package manager knows which host compiler"
      error "to use (it must match CXX)."
      exit 1
    end

    cc = canonical_cmd(cc.empty? ? "gcc" : cc)
    cc_family, cc_ver = detect_cc_info(cc)

    # A CXX nobody named is the family's own: g++ beside gcc, clang++
    # beside clang. A CC named by version ("gcc-13") with no CXX gets
    # the family's default and then fails the comparison below, which
    # names both and asks for CXX -- better than silently pairing a
    # gcc-13 with whatever g++ is.
    cxx = (cc_family == "clang" ? "clang++" : "g++") if cxx.empty?
    cxx = canonical_cmd(cxx)
    cxx_family, cxx_ver = detect_cc_info(cxx)

    if cxx_family != cc_family || cxx_ver != cc_ver
      error "CC and CXX refer to different compilers:"
      error "  CC  = #{cc} -> #{cc_family} #{cc_ver}"
      error "  CXX = #{cxx} -> #{cxx_family} #{cxx_ver}"
      error "They must point to the same family and version."
      exit 1
    end

    return [cc, cxx, "#{cc_family}-#{cc_ver}"]
  end

  # The commands the host's compiler `id` ("gcc-13.3.0") answers to on
  # this machine, as the [cc, cxx] pairs a recipe said of them: the
  # family's own name, and the ones with the major version in them,
  # gcc-13 (Debian) and gcc13 (FreeBSD). First of all the compiler in
  # effect, which may be on no PATH. An id nobody wrote down is the
  # compiler get_host_cc takes when nobody names one.
  #
  # For the records of the installs whose recipe said the command
  # (BuildInputs.restate): this answers which commands it may have
  # said, and the digest in the record says which it was. What it said
  # is the file behind the command (binary_of), for clang++ too: that
  # is what the command of the host's compiler was then.
  def host_cc_commands(id)
    family, ver = (id || "gcc").split("-", 2)
    cxx = family == "clang" ? "clang++" : "g++"
    major = ver&.split(".")&.first
    suffixes = major ? ["", "-#{major}", major] : [""]
    pairs = [[HOST_CC_CMD, HOST_CXX_CMD]] +
            suffixes.map { |s| [family + s, cxx + s] }
    return pairs.map { |pair| pair.map { |c| binary_of(c) } }
  end

end

TC = InitOnly.get_tc_root()
TC_CACHE = TC / "cache"
TC_STAGING = TC / "staging"
ARCH = InitOnly.get_arch(getenv("ARCH", DEFAULT_ARCH))
HOST_ARCH = InitOnly.get_host_arch(Etc.uname[:machine])

# Host environment detection.
#
# HOST_OS      = "linux" | "macos" | "freebsd"
# HOST_DISTRO  = "ubuntu-22.04" | "macos-14.3" | "freebsd-14.0" | ...
# HOST_CC      = "gcc-13.3.0" | "clang-14.0.0" | ...
# HOST_CC_CMD  = "/usr/bin/gcc" | whatever $CC named: the command
#                behind HOST_CC, by the name to call it by
#                (InitOnly.canonical_cmd). A recipe that must pass it
#                on names it, $HOST_CC, and never says it.
# HOST_CXX_CMD = its C++ counterpart, $HOST_CXX: $CXX, or the family's
#                own.
#
# Every installed package sits at exactly three coordinates:
#
#   <machine>/<env>/<stack>/pkgs/<pkg>/<ver>/
#
# HOST_OS_ARCH, HOST_DISTRO and HOST_CC below supply the values for
# packages that run on THIS machine. See scripts/pkgmgr/coords.rb for
# what each coordinate means and docs/plans/toolchain5.md for why the
# depth is fixed.
#
# The coordinates are DECLARED per package (Package#host_tier chooses
# them), never inferred from a build's outcome: --prefix and RPATH are
# baked in at configure time, so the location has to be known before
# anything is built. The portability audit ENFORCES the declaration --
# a package that claims to need nothing from the machine, and then
# links something outside the toolchain, fails its install.
HOST_OS      = InitOnly.get_host_os()
HOST_DISTRO  = InitOnly.get_host_distro(HOST_OS)
HOST_CC_CMD, HOST_CXX_CMD, HOST_CC = InitOnly.get_host_cc()
HOST_OS_ARCH = "#{HOST_OS}-#{HOST_ARCH.name}"


DEFAULT_BOARD = ARCH.default_board
# getenv, not ENV[...] || default: an empty string is truthy in Ruby, so
# `BOARD=` in the environment used to beat the default and leave the
# board coordinate blank. CMake passes exactly that whenever the user
# has not chosen a board.
BOARD = getenv("BOARD", DEFAULT_BOARD)
# DERIVED, not stored.
#
# It used to be a constant computed at load time from ARCH and BOARD,
# which are themselves constants -- so anything that changed those
# afterwards left this one describing the old pair. A check comparing
# a live ARCH against a frozen BOARD_BSP reported
#
#   ERROR: BOARD_BSP: .../other/bsp/i386/pc not found!
#
# while looking at riscv64. Production never noticed, because nothing
# changes ARCH after startup; it surfaced the moment a test drove the
# command line for a second arch, which is exactly the kind of thing
# a derived constant hides until it matters.
def board_bsp
  return nil if !BOARD
  return MAIN_DIR / "other" / "bsp" / ARCH.name / BOARD
end
#
# How many jobs a parallel build may use.
#
# This used to be the empty string when BUILD_PAR was unset, so every
# recipe ran `make -j` with NO number: not "one job per core" but
# UNLIMITED, as many as the dependency graph will admit. GCC and QEMU
# will happily take hundreds, and a machine that survives it still
# spends the whole build unusable for anything else.
#
# Two ceilings, whichever is lower:
#
#   CPU  leave a sixth of the cores free, so the machine stays usable
#   RAM  4 GB per job, out of five sixths of what the box has -- a C++
#        translation unit in GCC or QEMU is the reason that number is
#        not smaller
#
# On this 24-core, 94 GB machine: 24 - 4 = 20 by CPU, and
# (94 * 5/6) / 4 = 19 by RAM. Nineteen.
#
# The proportion is the same everywhere rather than a table of special
# cases, and it lands where it should at both ends: a 4-core laptop
# gets 3, a 128-core server with 64 GB is held to 13 by memory rather
# than running 128 compilers into swap.
#
# BUILD_PAR in the environment still wins, for a caller that knows
# better than any of this.
#
module BuildJobs

  GB          = 1024 * 1024 * 1024
  RAM_PER_JOB = 4 * GB
  RESERVE     = 6      # leave one sixth of each free

  module_function

  def total_ram

    case Etc.uname.fetch(:sysname)
      when "Linux"
        kb = File.read("/proc/meminfo")[/^MemTotal:\s+(\d+) kB/, 1]
        return kb && kb.to_i * 1024
      when "Darwin"
        out = `sysctl -n hw.memsize 2>/dev/null`.strip
      when "FreeBSD"
        out = `sysctl -n hw.physmem 2>/dev/null`.strip
      else
        return nil
    end

    return out.empty? ? nil : out.to_i

  rescue StandardError
    # Not knowing how much memory there is only costs the RAM
    # ceiling; the CPU one still applies.
    return nil
  end

  # `cores` and `ram` are arguments so that the arithmetic can be
  # tested without a machine of the right shape.
  def compute(cores: Etc.nprocessors, ram: total_ram)

    by_cpu = cores - [cores / RESERVE, 1].max
    return [by_cpu, 1].max if ram.nil? || ram <= 0

    by_ram = (ram - ram / RESERVE) / RAM_PER_JOB
    return [[by_cpu, by_ram].min, 1].max
  end
end

# `or` rather than `||` here was a precedence bug: it bound after the
# assignment, so BUILD_PAR was nil when unset and the "" was dead.
BUILD_PAR = getenv("BUILD_PAR", BuildJobs.compute.to_s)

def get_human_arch_name(arch)
  return "noarch" if arch.nil?
  return "host" if arch == HOST_ARCH
  return arch.name
end

def prepend_to_global_path(path)
  assert { path.directory? }
  path = path.to_s()
  parts = (ENV["PATH"] || "").split(File::PATH_SEPARATOR)
  parts.unshift(path) unless parts.include?(path)
  ENV["PATH"] = parts.join(File::PATH_SEPARATOR)
end

def with_saved_env(vars, &block)
  saved = vars.to_h { |v| [v, ENV[v]] }
  return block.call()
ensure
  saved&.each { |k,v| ENV[k] = v }
end

# One word of a command line, written the way a person would type it:
# bare when it needs nothing, single-quoted when it needs anything.
#
# Shellwords.escape is the wrong tool here, and was used for years.
# It is written for a string about to be handed to a shell, so it
# backslashes every character that is not plainly safe -- `=` among
# them -- and prints `make V\=1 -j20` for a command nobody would ever
# type that way. These lines are read far more often than they are
# pasted, and they have to survive both.
SHELL_BARE_WORD = /\A[\w@%+=:,.\/-]+\z/

def shell_word(w)
  w = w.to_s
  return w if w.match?(SHELL_BARE_WORD)

  # Inside single quotes every character is itself, which leaves only
  # the quote to place: close, an escaped one, open again.
  return "'" + w.gsub("'") { "'\\''" } + "'"
end

# A whole command line: what somebody could paste into a shell to run
# exactly this. The log's record of what ran, and the hint that tells
# a user what to run, are the same sentence and are written once.
def cmd_to_s(argv) = argv.map { |a| shell_word(a) }.join(" ")

# The environment of one command, written the way somebody would type
# it. A nil value is a variable REMOVED for this command, which
# `VAR=` -- the empty string -- would misreport as merely blank, so it
# is spelled the way a shell spells it.
def env_to_s(env)

  unset = env.select { |_, v| v.nil? }.keys.sort
  set = env.reject { |_, v| v.nil? }

  words = unset.map { |k| "-u #{k}" } +
          set.map { |k, v| "#{k}=#{shell_word(v)}" }

  return words.join(" ") if unset.empty?
  return "env " + words.join(" ")
end

# `env` adds variables for this command only, and is logged with it:
# a build step that behaves differently because of one has to say so,
# or the log stops being a record of what ran.
def run_command(out, argv, env: nil)
  assert { argv.is_a? Array }
  assert { argv.length > 0 }
  assert { env.nil? || env.is_a?(Hash) }

  cmd_str = cmd_to_s(argv)
  cmd_str = env_to_s(env) + " " + cmd_str if env && !env.empty?
  info "Run: #{cmd_str}"

  if !out
    ok = Program.run(argv, env: env || {})
  else
    File.open(out, "wb") do |fh|
      ok = Program.run(argv, env: env || {}, out: fh)
    end
  end

  error "Command failed" if !ok
  return ok
end

# A tree gone, whatever its modes, or an error that says why it is not.
# FileUtils.rm_rf leaves what it cannot remove and says nothing: the files
# of a directory that is read-only, as some sources have them. What is
# moved to that path next would land inside of what is left.
def remove_tree(path)
  return if !File.exist?(path)
  Find.find(path.to_s) { |p|
    File.chmod(0700, p) if File.lstat(p).directory?
  }
  FileUtils.rm_r(path)
end

# `text` as the content of the file at `path`, whole or not at all: written
# beside its place and renamed over it. Whoever reads the file, and whatever
# stops this, finds the old content or the new, and never a part of one.
def write_whole(path, text)
  tmp = "#{path}.#{Process.pid}.tmp"
  FileUtils.mkdir_p(File.dirname(path))
  begin
    File.write(tmp, text)
    File.rename(tmp, path)
  ensure
    FileUtils.rm_f(tmp)
  end
end

def stable_sort(array, &cmp)

  cmp ||= ->(a, b) { a <=> b }

  array.each_with_index
       .sort do |(a, ia), (b, ib)|
         c = cmp.call(a, b)
         c = 0 if c.nil? # be tolerant; Ruby expects -1/0/1,
                         # but some comparators return nil
         c == 0 ? (ia <=> ib) : c
       end
       .map(&:first)
end

