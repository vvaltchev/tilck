# SPDX-License-Identifier: BSD-2-Clause

#
# The portability audit: the enforcement half of a package's declared
# tier.
#
# A host package's directory says where it can run, and it says so
# UPFRONT: --prefix and RPATH are baked in at configure time, so the
# tier is declared (Package#host_tier) before anything is built and
# can never be an outcome of the build. This is what makes the
# declaration true. A package that says portable and then references
# something outside the toolchain fails its install; one that says
# distro is making no such promise and is not asked to keep it.
#
# The property being enforced is not purity. Nothing here cares that
# the system GCC bootstrapped ours, or that cargo fetched crates over
# the network. It cares about ONE thing: can another machine sharing
# this toolchain consume this package as it stands, or must it rebuild
# it? A reference to a system library means the version is the
# distro's to choose, not ours, and the answer is "rebuild".
#
# It has to be checked rather than reasoned about, because it rots
# silently: one configure script slipping -I/usr/include or -L/usr/lib
# through is enough, nothing fails at the time, and the breakage
# surfaces months later on a different distro. Building for the host's
# own triple — which is what keeps configure scripts able to run their
# test programs — trades exactly this risk for that convenience, and
# is only a good trade if the risk is detected.
#
# Three things are checked per ELF file:
#
#   * the interpreter: an executable whose ELF interpreter is the
#     system loader will load the system libc no matter what else is
#     right;
#   * RPATH / RUNPATH: every entry must be inside the toolchain or
#     $ORIGIN-relative;
#   * resolved libraries: where each DT_NEEDED actually comes from.
#
# The checking is pure and lives in check_refs; reading the ELF files
# is the thin shell around it.
#

require 'pathname'
require 'shellwords'

module Portability

  Violation = Struct.new(:path, :kind, :detail) do
    def to_s = "#{path}: #{kind}: #{detail}"
  end

  # Not a file: the kernel maps the vDSO into every process and it
  # appears in any resolution list. It has no path to be outside of.
  VDSO = "linux-vdso.so.1"

  module_function

  # Does `ref` live under one of `allowed`?
  #
  # $ORIGIN-relative entries are fine by construction: they resolve
  # relative to the file being loaded, which is itself inside the
  # toolchain, and making the tree relocatable is the point of using
  # them.
  def allowed_ref?(ref, allowed)
    return true if ref.nil? || ref.empty?
    return true if ref.start_with?("$ORIGIN")
    return allowed.any? { |root| ref.start_with?(root.to_s + "/") }
  end

  # The whole judgement, with no filesystem involved: given what one
  # ELF file references, say what is wrong with it.
  #
  # interp:   PT_INTERP, or nil for a shared library
  # rpaths:   DT_RPATH and DT_RUNPATH entries, already split on ':'
  # resolved: { soname => resolved path or nil }
  def check_refs(path, interp:, rpaths:, resolved:, allowed:)

    out = []

    if !interp.nil? && !allowed_ref?(interp, allowed)
      out << Violation.new(path, "interpreter", interp)
    end

    for r in rpaths
      next if allowed_ref?(r, allowed)
      out << Violation.new(path, "rpath", r)
    end

    for soname, target in resolved
      next if soname == VDSO

      if target.nil?
        out << Violation.new(path, "unresolved", soname)
        next
      end

      next if allowed_ref?(target, allowed)
      out << Violation.new(path, "non-portable reference",
                            "#{soname} => #{target}")
    end

    return out
  end

  # Is this an ELF file a host of `abi` could execute?
  #
  # The audit asks whether a file would load system libraries ON THIS
  # HOST, which is a question only about binaries this host can
  # execute. QEMU makes that concrete: it ships guest firmware --
  # s390-ccw.img, s390-netboot.img -- as ELF binaries for other
  # architectures, whose interpreters name paths that will never
  # exist here (/lib/ld64.so.1) and never be resolved by anything.
  # Auditing them reports violations that no amount of correctness on
  # our part could fix. Which machine is "this host's" is the ABI's
  # to say (HostABI#elf_machine).
  #
  # The magic is read rather than shelling out, so a tree of thousands
  # of files costs one open() each.
  def elf?(path, abi:)

    return false if !File.file?(path) || File.symlink?(path)

    hdr = File.open(path, "rb") { |f| f.read(20) }
    return false if hdr.nil? || hdr.length < 20
    return false if hdr[0, 4] != "\x7fELF".b

    # Little-endian only: every machine in the table is, and a
    # big-endian header would need the other byte order for e_machine.
    return false if hdr[5].ord != 1

    return hdr[18, 2].unpack1("v") == abi.elf_machine

  rescue SystemCallError
    false
  end

  # --- reading actual files ------------------------------------------

  # What one ELF file declares: its interpreter and its RPATH/RUNPATH.
  #
  # Parsed out of readelf rather than by decoding the ELF ourselves:
  # we build binutils, so readelf is a tool we own, and a hand-rolled
  # parser would be a second thing to get right.
  def read_refs(path, readelf:)

    interp = nil
    rpaths = []

    out = `#{readelf} -lWd #{path.to_s.shellescape} 2>/dev/null`

    if (m = out.match(/\[Requesting program interpreter: ([^\]]+)\]/))
      interp = m[1]
    end

    out.scan(/\((?:RPATH|RUNPATH)\).*?\[([^\]]*)\]/) do |(val)|
      rpaths.concat(val.split(":"))
    end

    return { interp: interp, rpaths: rpaths }
  end

  # Where each shared library actually resolves, asked of the loader
  # itself rather than reimplemented. This is the ground truth: RPATH
  # and interpreter can both look right while a library still comes
  # from the system.
  #
  # Asked with LD_LIBRARY_PATH pointing at the system's library
  # directories, deliberately. Resolving correctly in a clean
  # environment proves very little: our loader has the sysroot compiled
  # in as its default search path, so a binary carrying no RPATH at all
  # resolves correctly when nothing competes and silently loads system
  # libraries when something does. Asking the hostile question instead
  # tests the property actually wanted — that the binary itself says
  # where its libraries live — and a binary that passes this passes the
  # clean case too, since DT_RPATH outranks LD_LIBRARY_PATH.
  #
  # Asked as ldd asks it, with LD_TRACE_LOADED_OBJECTS, which goes on
  # past a library that is nowhere and says so. The loader's --list ends
  # at the first of those with an error and no output, which is also what
  # it answers about an object it refuses: a program of glibc's linked to
  # a library of the host's alone, and audited with no hostile
  # environment, passed for having nothing to check.
  #
  # Returns nil when the file cannot be inspected this way (an object
  # the loader refuses), which the caller treats as "nothing to check"
  # rather than as a pass. The hostile directories are the host's
  # (HostABI#libdirs).
  def resolve_libs(path, loader:, abi:, hostile: true)

    env = "LD_TRACE_LOADED_OBJECTS=1 "
    env += "LD_LIBRARY_PATH=#{abi.libdirs.join(":")} " if hostile
    cmd = "#{env}#{loader.to_s.shellescape} #{path.to_s.shellescape}"
    return listed(`#{cmd} 2>/dev/null`)
  end

  # The loader's list, read: { soname => path, or nil for "not found" },
  # and nil when it said nothing.
  def listed(text)

    return nil if text.strip.empty?

    resolved = {}

    for line in text.lines
      if (m = line.match(/^\s*(\S+)\s+=>\s+(\S+)/))
        resolved[m[1]] = (m[2] == "not" ? nil : m[2])
      elsif (m = line.match(/^\s*(\S+)\s+\(0x[0-9a-f]+\)/))
        name = m[1]

        # A bare entry with a load address and no "=>" is already an
        # absolute path — the loader listing itself. It resolved to
        # where it is; only a "=> not found" is unresolved. Or it is
        # the vDSO, which has no path.
        resolved[name] = name if name.start_with?("/")
      end
    end

    return resolved
  end

  # Audit every ELF file under `root` that a host of `abi` executes.
  # Returns a list of Violations, empty when the tree is clean.
  def audit(root, allowed:, abi:, readelf: "readelf", loader: nil,
            hostile: true)

    out = []

    Dir.glob("**/*", base: root.to_s).each do |rel|
      path = File.join(root.to_s, rel)
      next if !elf?(path, abi: abi)

      refs = read_refs(path, readelf: readelf)
      resolved = loader ?
        resolve_libs(path, loader: loader, abi: abi, hostile: hostile) : nil

      out.concat(
        check_refs(path,
                   interp: refs[:interp],
                   rpaths: refs[:rpaths],
                   resolved: resolved || {},
                   allowed: allowed)
      )
    end

    return out
  end
end
