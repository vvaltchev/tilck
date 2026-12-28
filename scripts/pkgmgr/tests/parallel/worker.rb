# SPDX-License-Identifier: BSD-2-Clause
#
# ONE PACKAGE MANAGER, IN ITS OWN PROCESS, installing one package into
# a throwaway tree: what test_parallel.rb runs several of at once.
#
# The tree is the one TCROOT_PARENT names (early_logic.rb), so that
# every path the package manager derives points into it; the source
# is a real tarball the test serves over HTTP, so that the fetch, the
# partial file, the pin check, the cache's record, the temporary
# directory and the staging directory are all the real thing, and
# contended for. The build itself is a fake: it holds the staging directory
# until the test says that the others have arrived, by making the file
# <go>, and writes one file. (If nobody says it, it fails.)
#
#   ruby worker.rb <name> <url> <file> <pin> <go> [<marker>]
#
# With a marker, the install is checked once it is in place, and the first of
# the processes to do so refuses it: the one that makes the file of that
# name. It takes a while, in which one that does not wait for the check
# would be done with the install.
#
# Exit status is the install's: 0 when the package is installed at
# the end, whichever process did it.
#
require_relative '../../main'

# Never a real tree: the wrapper exports TCROOT, and a worker that
# inherited it would build into the developer's toolchain. The tree
# must be under the parent the test made.
if !TC.to_s.start_with?(ENV.fetch("TCROOT_PARENT") + "/")
  abort "worker: refusing to run against #{TC}"
end

name, url, file, pin, go, marker = ARGV

# What it says is read while it runs.
$stdout.sync = true

class ParallelFakePackage < Package
  def initialize(name, url, file, go, marker)
    @go = go
    @marker = marker
    super(name: name, on_host: true, is_compiler: false,
          host_tier: :portable, arch_list: ALL_HOST_ARCHS.values,
          dep_list: [],
          source: SourceRef.new(name: name, url: url,
                                tarname: ->(_v) { file },
                                fetch_via_git: false))
  end

  def default_ver = Ver("1.0")
  def expected_files(ver = nil) = [["built-by", false]]
  def build_steps(ver = default_ver) = [Run(log: "b.log", argv: ["true"])]

  def install_impl_internal(install_dir)
    1000.times { break if File.exist?(@go); sleep 0.02 }
    return false if !File.exist?(@go)
    File.write(install_dir / "built-by", "#{Process.pid}\n")
    return true
  end

  def verify_postconditions(dir, ver)
    return true if @marker.nil? || File.exist?(@marker)
    File.write(@marker, "")
    sleep 0.3
    return false
  end
end

pkgmgr.pins = { file => SourcePins.parse_pin(pin) }
pkgmgr.register(ParallelFakePackage.new(name, url, file, go, marker))
ok = pkgmgr.install(name)
exit(ok ? 0 : 1)
