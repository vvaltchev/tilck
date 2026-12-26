# SPDX-License-Identifier: BSD-2-Clause

require_relative 'early_logic'
require_relative 'arch'
require_relative 'version'
require_relative 'package'
require_relative 'cache'
require_relative 'package_manager'

#
# Freedoom — the game data blob (IWAD) needed to run fbDOOM. Upstream
# ships `freedoom-<ver>.zip` release assets under
# github.com/freedoom/freedoom/releases/download/v<ver>/<asset>.
#
# Packaged separately from fbDOOM to model a clean runtime dependency:
# the engine and the data are independent upstream projects that only
# happen to be shipped side-by-side in Tilck's FAT image. `fbdoom`
# depends on `freedoom` in the pkgmgr dep graph.
#
# Restricted to the x86 family. Tilck only *runs* fbDOOM on i386 today,
# but x86_64 stays installable so fbdoom's cross-compile path is
# exercised there (freedoom is fbdoom's runtime dep, so it must be
# available for every arch where fbdoom is installable).
#
# The upstream release layout puts a `v<ver>/` segment between the
# URL base and the asset, which the remote name carries the way
# host_gcc's does; the cache keeps the bare asset name. Downloaded, not
# cloned: the release-download URL says so to the heuristic, and the
# flag says so to a reader.
#
FREEDOOM_SOURCE = SourceRef.new(
  name:           'freedoom',
  url:            GITHUB + '/freedoom/freedoom/releases/download',
  tarname:        ->(ver) { "freedoom-#{ver}.zip" },
  remote_tarname: ->(ver) { "v#{ver}/freedoom-#{ver}.zip" },
  fetch_via_git:  false,
)

class FreedoomPackage < Package

  def initialize
    super(
      name: 'freedoom',
      source: FREEDOOM_SOURCE,
      on_host: false,
      is_compiler: false,
      arch_list: X86_ARCHS.values,
      dep_list: []
    )
  end

  def expected_files(ver = nil) = [
    ["freedoom1.wad.gz", false],
  ]

  # Discard everything else the zip ships (docs, freedoom2.wad, etc.):
  # we only use freedoom1.wad.gz and freedoom2.wad alone is ~20MB of
  # wasted disk space.
  def build_steps(ver = default_ver) = [
    Run(argv: ["gzip", "-f", "freedoom1.wad"]),
    Prune(keep: ["freedoom1.wad.gz"]),
  ]

  # An install_impl of its own did all this until 2026-12-25, the unzip
  # too, under a recipe that was empty; and it had always done it with
  # these commands.
  def former_recipes = {
    [] => [
      Run(argv: ["gzip", "-f", "freedoom1.wad"]),
      Prune(keep: ["freedoom1.wad.gz"]),
    ],
  }

  # The build consumes its source: what is left of one that was
  # interrupted is extracted again.
  def clean_build(dir) = false
end

pkgmgr.register(FreedoomPackage.new())
