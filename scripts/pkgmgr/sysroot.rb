# SPDX-License-Identifier: BSD-2-Clause

#
# The composed sysroot: one directory tree that every portable
# package's headers, libraries and programs appear in -- the stack's
# merged prefix, QEMU and the compiler included -- built as a symlink
# farm over the packages' own install directories.
#
# Packages keep installing into <pkg>/<ver>/install/ the way every
# other package in the tree does, so versions stay independently
# installable and removable. The sysroot is a VIEW over the versions a
# resolution selected — the version solver decides which, this renders
# the decision.
#
# A merged prefix rather than a per-package -I/-L list is not a
# convenience: a 95-library GTK stack contains packages that assume a
# single prefix, and a per-package -L list produces an RPATH nothing
# can use. It is also what lets a package bake an absolute --prefix
# naming the sysroot and have that path be true.
#
# A composition that changes anything is a full rebuild rather than an
# update. Stale links from a version that is no longer selected are the
# failure mode that would be hardest to notice, and rebuilding a few
# thousand symlinks costs milliseconds.
#
# Pure filesystem work: no Package objects, no global state.
#

require 'fileutils'
require 'pathname'
require_relative 'early_logic'

module Sysroot

  # Two packages installing the same file. Left as an error rather than
  # a last-one-wins merge: which of the two won would depend on install
  # order, and the result would differ between machines.
  class ConflictError < StandardError; end

  # Not part of a sysroot.
  #
  # A sysroot exists to compile against, and documentation is
  # definitionally not that. Excluding it is not only tidiness:
  # usr/share/info/dir is a generated INDEX that every GNU package
  # writes its entry into, so any two autotools packages collide there
  # by construction — a real conflict in the file, and a meaningless
  # one for our purposes.
  EXCLUDED = ["usr/share/info", "usr/share/man", "usr/share/doc",
              "usr/share/gtk-doc"].freeze

  # Translations, same argument. GTK alone ships 238 .mo files and the
  # stack as a whole 123 languages for 2.9 MB, none of which anything
  # here reads: the toolchain speaks English.
  #
  # Filtered in the VIEW rather than removed from the installs, and
  # that distinction is the point. Most of these packages expose no
  # nls option at all -- gtk3, gdk-pixbuf and at-spi2-core have none,
  # only glib does -- so the alternative was deleting files out of
  # each package's install directory after the fact, which would make
  # every install a lie about what its build produced. A sysroot is a
  # view over installs, so a view is the honest place to narrow it.
  LOCALE_DIR = "usr/share/locale"
  KEPT_LOCALES = ["C", "en", "en_US", "en_GB"].freeze

  module_function

  def excluded?(rel)

    return true if EXCLUDED.any? { |d| rel == d || rel.start_with?(d + "/") }
    return false if !rel.start_with?(LOCALE_DIR + "/")

    # usr/share/locale/<lang>/... -- keep only the English ones.
    lang = rel.delete_prefix(LOCALE_DIR + "/").split("/").first
    return !KEPT_LOCALES.include?(lang)
  end

  #
  # `target` made the symlink farm over `fragments`, and never seen as a
  # part of it.
  #
  # What the farm has to be is computed first, as a value, and compared
  # with the one that is there: when they are the same nothing is touched.
  # Else it is written at `aside`, which has to be on the same filesystem,
  # and moved in whole. The block is called right before that, to take away
  # what is at `target`.
  #
  # Between the two there is no farm, for as long as a rename takes, or a
  # copy where a rename is refused (Executor.take_out): no call that
  # Linux, FreeBSD and macOS all have exchanges two directories.
  # Who can hit that instant is whoever looks a path up in the farm: a
  # program of the stack that is being started, since its loader is in
  # there, or that is loading a library; and a build in the same stack by
  # another package manager. And a run that is killed in it leaves none,
  # for the next one that writes to compose (Executor.run).
  #
  # Returns the number of links in the farm.
  #
  def compose(target, fragments, aside:)

    want = farm(target, fragments)

    if read(target) != want
      remove_tree(aside)
      write(aside, want)
      yield
      FileUtils.mkdir_p(File.dirname(target))
      File.rename(aside, target)
    end

    return want.count { |_, what| what != :dir }
  end

  # The farm over `fragments` as it is to be at `target`: {path in it =>
  # :dir, or what the link there says}, each directory before what is in
  # it.
  #
  # A fragment is either a directory that is already sysroot-shaped
  # (usr/include/..., usr/lib/...), or a [dir, subpath] pair grafting
  # dir at <target>/<subpath>. The pair form exists for packages whose
  # own layout is not sysroot-shaped but part of which belongs in the
  # sysroot anyway: GCC keeps libstdc++ and libgcc_s in lib64/, and
  # they are built against our glibc even though GCC itself is not a
  # stack package.
  #
  # Directories are real directories so two fragments can contribute to
  # the same one; files are symlinks to the fragment that owns them.
  def farm(target, fragments)

    target = Pathname.new(target.to_s)
    out = {}
    owner = {}      # path in the farm => fragment that provided it

    for frag in fragments
      dir, sub = frag.is_a?(Array) ? frag : [frag, nil]
      dir = Pathname.new(dir.to_s)
      next if !dir.directory?

      add_dir(out, sub.to_s) if sub

      for rel in entries(dir) do
        next if excluded?(rel)

        src = dir / rel
        at = sub ? File.join(sub.to_s, rel) : rel

        # A directory in two fragments is normal: usr/lib holds files
        # from every library. Mirror it rather than linking it, or the
        # second fragment would have nowhere to put its files.
        if src.directory? && !src.symlink?
          add_dir(out, at)
          next
        end

        if owner.key?(at)
          raise ConflictError,
                "#{at} is provided by both #{owner[at]} and #{dir}"
        end
        raise ConflictError, not_both(at) if out.key?(at)

        # Relative to the link's own directory, so that the farm holds
        # together when the tree is moved, copied or mounted at another
        # path. The farm and what it links to live under one stack, so
        # every link is a ../ walk to pkgs/; a fragment from elsewhere
        # would simply get a longer walk.
        add_dir(out, File.dirname(at))
        owner[at] = dir
        out[at] = src.relative_path_from((target / at).dirname).to_s
      end
    end

    return out
  end

  # The directory `path` in a farm, and the ones above it.
  def add_dir(farm, path)
    return if path == "." || farm[path] == :dir
    raise ConflictError, not_both(path) if farm.key?(path)
    add_dir(farm, File.dirname(path))
    farm[path] = :dir
  end

  def not_both(path)
    return "#{path} is a directory in one package and a file in another"
  end

  # The farm that is at `target`, the same way, or nil where there is no
  # directory. A file is in no farm, and makes this one unlike any.
  def read(target)
    return nil if !File.directory?(target)
    return entries(target).to_h { |rel|
      at = File.join(target, rel)
      [rel, if File.symlink?(at) then File.readlink(at)
            elsif File.directory?(at) then :dir
            else :file
            end]
    }
  end

  # `farm`, which add_dir has put in an order that can be written.
  def write(dir, farm)
    FileUtils.mkdir_p(dir)
    farm.each { |rel, what|
      at = File.join(dir, rel)
      what == :dir ? Dir.mkdir(at) : File.symlink(what, at)
    }
  end

  # The path of everything under `dir`, but not what is behind a link.
  def entries(dir)
    return Dir.glob("**/*", File::FNM_DOTMATCH, base: dir.to_s)
              .reject { |rel| rel == "." }
  end
end
