# SPDX-License-Identifier: BSD-2-Clause

require_relative 'early_logic'
require_relative 'base_env'
require_relative 'cache'

# Buildroot's backup site: every release file a Buildroot release has
# fetched, under the package's Buildroot name, as its upstream
# published it -- Buildroot holds each to the digest in its .hash
# file. A mirror for upstream hosts that come and go.
BUILDROOT_SOURCES = "https://sources.buildroot.net"

# SourceRef describes an upstream source artifact that a Package can
# consume: a URL, how to derive cache/remote filenames and git tags
# from a version, and whether to fetch via `git clone` vs HTTP.
#
# SourceRef is independent from Package. Multiple Packages may share
# the same SourceRef instance (e.g. gnuefi_src and gnuefi both hold
# GNUEFI_SOURCE — the tarball is fetched once, consumed twice).
#
# A SourceRef is NOT installable, NOT listable by `build_toolchain -l`,
# and NOT a node in the dep graph. It is purely a fetch+extract
# primitive. User-visible behaviour belongs to Package.
#
# Typical usage:
#
#   ZLIB_SOURCE = SourceRef.new(
#     name: 'zlib',
#     url:  GITHUB + '/madler/zlib',
#   )
#
#   class ZlibPackage < Package
#     def initialize
#       super(source: ZLIB_SOURCE, ...)
#     end
#   end
#
# Simple string/format-based customization covers the common cases;
# Procs are accepted for anything more complex.
#
class SourceRef

  attr_reader :name, :url

  # @param name            [String]    logical name; also the default
  #                                    cache filename stem (<name>-<ver>.tgz).
  # @param url             [String]    upstream URL.
  # @param tarname         [Proc(ver)] override cache filename.
  # @param remote_tarname  [Proc(ver)] override remote filename
  #                                    (defaults to the cache filename).
  # @param git_tag         [Proc(ver)] override git tag/branch
  #                                    (defaults to ver.to_s).
  # @param dir_name        [Proc(ver)] override dir name inside the
  #                                    cache tarball (defaults to ver.to_s).
  # @param fetch_via_git   [Boolean]   explicit override of the
  #                                    git-vs-HTTP auto-detection.
  # @param mirrors         [Array]     more base URLs that publish the
  #   same files as `url`, asked in order when it does not serve one.
  #   A mirror is trusted for nothing: what it serves is held to the
  #   same pin. Downloaded sources only: a clone has no mirrors.
  # @param extra_files     [Array]     more downloads this source
  #   brings with it, each { url:, file: }: fetched into the cache
  #   beside the tarball and left there, for a recipe to name as
  #   "$CACHE/<file>". host_python installs a pinned wheel this way.
  #   Fetching belongs here, with the source, and not in the recipe:
  #   a recipe is what builds, and a download inside one is a reach
  #   outside the toolchain that the fingerprint cannot see.
  def initialize(name:, url:,
                 tarname: nil,
                 remote_tarname: nil,
                 git_tag: nil,
                 dir_name: nil,
                 fetch_via_git: nil,
                 mirrors: [],
                 extra_files: [])
    @name = name
    @url = url
    @tarname_proc = tarname
    @remote_tarname_proc = remote_tarname
    @git_tag_proc = git_tag
    @dir_name_proc = dir_name
    @fetch_via_git_explicit = fetch_via_git
    @mirrors = mirrors.freeze
    @extra_files = extra_files.map { |e|
      { url: e.fetch(:url), file: e.fetch(:file) }
    }.freeze

    # A mirror stands in for a host that serves files; a clone asks
    # its one remote, which would never consult one.
    assert { @mirrors.empty? || !fetch_via_git? }
  end

  attr_reader :extra_files

  # The cache filename: the upstream's own where the file is
  # downloaded as it is, and <name>-<ver> with the packer's
  # extension where we clone and pack it ourselves.
  def tarname(ver)
    return @tarname_proc.call(ver) if @tarname_proc
    return "#{@name}-#{ver}#{Cache::Pack::EXT}"
  end

  def remote_tarname(ver)
    @remote_tarname_proc ? @remote_tarname_proc.call(ver) : tarname(ver)
  end

  def git_tag(ver)
    @git_tag_proc ? @git_tag_proc.call(ver) : ver.to_s
  end

  def dir_name(ver)
    @dir_name_proc ? @dir_name_proc.call(ver) : ver.to_s
  end

  # Whether to fetch via `git clone` (true) vs HTTP download (false).
  # Auto-detect heuristic: github.com URLs pointing at a repo root
  # — i.e. NOT at a release asset (/releases/download/) and NOT at a
  # tag archive (/archive/). Non-github git servers (git.musl-libc.org)
  # must pass fetch_via_git: true explicitly.
  def fetch_via_git?
    return @fetch_via_git_explicit if !@fetch_via_git_explicit.nil?
    tarball = @url.include?("/releases/download/") ||
              @url.include?("/archive/")
    return @url.include?(GITHUB) && !tarball
  end

  # Every file this source puts in the cache for `ver`: the tarball
  # and what comes with it. Each is a name in other/pkg_hashes.
  def cache_files(ver) = [tarname(ver)] + @extra_files.map { |e| e[:file] }

  # What other/pkg_hashes names for a cache file of this source, or
  # nil where it names nothing yet.
  def pin(name) = pkgmgr.pins[name]

  # Fetch into the cache if not already there, and check what is
  # there against its pin either way: a source is what
  # other/pkg_hashes says it is, or it is refused (Cache). Which is why
  # the shell's environment may have a part in it, inside a build too:
  # the proxy, the keys and git's configuration are the user's.
  def download(ver) = BaseEnv.leave { fetch(ver) }

  private def fetch(ver)
    ok = if fetch_via_git?
      Cache::download_git_repo(
        @url, tarname(ver), git_tag(ver), dir_name(ver),
        pin: pin(tarname(ver))
      )
    else
      Cache::download_file(@url, remote_tarname(ver), tarname(ver),
                           mirrors: @mirrors, pin: pin(tarname(ver)))
    end
    return false if !ok
    return @extra_files.all? { |e|
      Cache::download_file(e[:url], e[:file], pin: pin(e[:file]))
    }
  end

  # Extract the cached tarball into the current working directory,
  # renaming the tarball's top-level dir to `dest_name`. The caller
  # is responsible for setting up the CWD before calling this.
  def extract(ver, dest_name)
    Cache::extract_file(tarname(ver), dest_name, pin: pin(tarname(ver)))
  end
end
