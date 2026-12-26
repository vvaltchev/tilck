# SPDX-License-Identifier: BSD-2-Clause

require 'digest'
require_relative 'record'
require_relative 'recipe'

#
# What a package was built FROM, recorded beside what was built.
#
# Without this, "installed" means only "a directory with that name and
# version exists". It does not mean the artifact matches the sources,
# and the difference is not theoretical:
#
#   $ ls scripts/patches/libglycin/2.2.alpha.7/
#   0001-no-sandbox-outside-usr.diff
#   $ ./scripts/build_toolchain -s host_libglycin
#   INFO: All requested packages are already installed
#
# The patch changed the artifact's behaviour completely and pkgmgr
# still called the unpatched build current. The same shape shipped a
# gdk-pixbuf that could not decode an icon while reporting success.
#
# Recorded, not content-addressed: the path stays legible (see
# docs/plans/toolchain5.md), and staleness is DETECTED rather than
# made unreachable. That is a weaker guarantee than Nix's and a
# deliberate trade.
#
module BuildInputs

  FILE = ".build_inputs"

  #
  # Which scheme computed the `recipe` digest in a record.
  #
  #   1  the recipe was the SOURCE of the Ruby that built the package
  #   2  the recipe is the STEPS where a package declares them, and
  #      the source where it does not
  #   3  the recipe is the steps, for every package -- an empty
  #      recipe included, which under 2 was still hashed as source
  #   4  the record is spelled key: value (Record); the host
  #      libraries an install links are recorded (syslib lines)
  #   5  the sources the install was built from are recorded (source
  #      lines): each cache file by name, with what other/pkg_hashes
  #      pinned it to
  #   6  the recipe names the host's compiler ($HOST_CC, $HOST_CXX);
  #      until 5 it said the command, /usr/bin/gcc, and the digest of
  #      the few recipes that need one had it inside. And the file
  #      lines, the patches until 5, are also the files of the
  #      repository the recipe reads: a config copied in
  #   7  the file lines name the patches applied to this install;
  #      until 6 they named those of every architecture, which only
  #      the installs of that one have
  #
  # Recorded but NOT compared. A record written under 1 for a package
  # whose recipe was already a step list is still valid -- the digest
  # has not moved -- and comparing the number would call every such
  # install stale for no reason. It is read for what a digest cannot
  # say of itself: that it was computed another way. Such a digest is
  # put in today's terms where that can be done (restate), and is
  # incomparable where it cannot: "rebuild because your sources
  # changed" is the wrong thing to say about that.
  #
  FORMAT = 7

  # The last format whose digests this one cannot compare with.
  LAST_INCOMPARABLE = 2

  # The last format whose digests have the command of the host's
  # compiler in them, and whose file lines are the patches alone.
  LAST_SAYING_THE_COMMAND = 5

  # The last format whose file lines are the patches of every
  # architecture.
  LAST_NAMING_EVERY_PATCH = 6

  # Absolute paths are rewritten to tokens before being recorded, so
  # that the file is stable across machines and still diffable by eye.
  # The parallelism goes too: -j is a property of the machine, not of
  # what was built.
  module_function

  def normalize(text)

    out = text.to_s.dup
    out = out.gsub(TC.to_s, "$TC")
    out = out.gsub(MAIN_DIR.to_s, "$SRC")
    out = out.gsub(Dir.home, "$HOME") rescue out
    out = out.gsub(/-j\d+/, "-j$PAR")
    return out
  end

  def digest_file(path)
    return "missing" if !File.file?(path)
    return "sha256:" + Digest::SHA256.file(path.to_s).hexdigest[0, 32]
  end

  # The comparable part: everything knowable WITHOUT running a build.
  # argv is recorded too, but only for a human reading the file -- it
  # cannot be compared, because it is not known until the build runs.
  # `sources` are the cache files the install was built from, by name,
  # each with the pin other/pkg_hashes held it to (SourcePins): the
  # upstream's bytes, or the commit we cloned. `syslibs` are the
  # host's shared libraries the install's binaries resolve to
  # (SystemLibs.of_install), each with its digest as it was when the
  # install was built: on a rolling distro they are the only
  # statement of what the install was built against, and an install
  # is stale when one of them has changed under it. Absolute paths on
  # purpose, since they name the host's files, not the tree's.
  def pairs(recipe:, files:, argv: nil, sources: {}, syslibs: {})
    out = [["format", FORMAT], ["recipe", recipe]]
    for path in files.sort_by(&:to_s) do
      out << ["file", file_line(path, digest_file(path))]
    end
    for name, pin in sources.sort_by { |n, _| n.to_s } do
      out << ["source", "#{name} #{pin}"]
    end
    for path, digest in syslibs.sort_by { |p, _| p.to_s } do
      out << ["syslib", "#{path} #{digest}"]
    end
    out << ["argv", normalize(argv)] if argv
    return out
  end

  def render(recipe:, files:, argv: nil, sources: {}, syslibs: {})
    return Record.render(pairs(recipe: recipe, files: files, argv: argv,
                               sources: sources, syslibs: syslibs))
  end

  # The sources a record names, as {name => pin as written}.
  def sources_of(dir)
    path = dir / FILE
    return {} if !path.file?
    return read_any(File.read(path))["source"].to_h { |v|
      n, p = v.split(" ", 2)
      [n, p.to_s]
    }
  end

  # `sources` added to a record that names none, its other lines as
  # they are: what the backfill writes for an install from before
  # sources were recorded. Nothing for a record that already has
  # them, or that is not there.
  def add_sources(dir, sources)
    path = dir / FILE
    return false if !path.file? || sources.empty?
    kv = read_any(File.read(path))
    return false if kv["source"].any?
    # A record this scheme cannot compare stays as it is: spelled
    # anew it would read as a disagreement about the recipe, and
    # :old_format is the true answer.
    return false if kv["format"].first.to_i <= LAST_INCOMPARABLE
    kv["source"] = sources.sort_by { |n, _| n.to_s }.map { |n, p| "#{n} #{p}" }
    Record.write(path, pairs_of(kv, format_kept(kv)))
    return true
  end

  # A record's lines in the order every record has them, under
  # `format`.
  def pairs_of(kv, format)
    return [["format", format]] +
           %w[recipe file source syslib argv].map { |k| [k, kv[k]] }
  end

  # The format of a record rewritten with its digests as they are: its
  # own, or the last that has every line and still computes a digest
  # as the older ones did. Never today's by the mere rewriting: that
  # would claim a digest nobody computed.
  def format_kept(kv)
    return [kv["format"].first.to_i, LAST_SAYING_THE_COMMAND].max
  end

  # A record, as text, in today's terms: as a build would have written
  # it today, as far as the record and what else the install says can
  # tell. What cannot be told stays as it is written, and compares equal
  # to nothing of today.
  #
  # Nothing here writes. A record stays as the build left it, and is
  # read this way each time: a checkout of an older commit reads the
  # same file, in its own terms.
  #
  # `former` is {what the recipe was => the steps that ran}, for a
  # package whose recipe did not say all of them (Package#former_recipes).
  # A digest of the first is made the one of the second, whichever format
  # it is recorded in: no build since then writes it.
  def restate(text, steps, former:, copies:, patch_dirs:, &commands)
    kv = read_any(text)
    format = kv["format"].first.to_i

    _, ran = former.find { |said, _| kv["recipe"] == [Recipe.digest(said)] }
    kv["recipe"] = [Recipe.digest(ran)] if ran
    if format <= LAST_NAMING_EVERY_PATCH
      kv["file"] = kv["file"].reject { |l| foreign_patch?(l, patch_dirs) }
    end
    if format <= LAST_SAYING_THE_COMMAND
      kv = with_the_token(kv, steps, copies, &commands)
    end
    return Record.render(pairs_of(kv, FORMAT))
  end

  # Is this file line about a patch of another architecture? Until
  # LAST_NAMING_EVERY_PATCH a record named all there were under the
  # directory of the version, and a build has only ever applied those
  # that are right in one of `dirs` (Package#patch_dirs): the version's,
  # and its own architecture's under it. So the line says nothing about
  # this install, whatever has become of the patch since.
  def foreign_patch?(line, dirs)
    own = dirs.map { |d| normalize(d.to_s) }
    path = line.split.first
    return path.start_with?(own.first + "/") &&
           !own.include?(File.dirname(path))
  end

  # A record from when a recipe said the command of the host's compiler
  # (LAST_SAYING_THE_COMMAND), as one that names it.
  #
  # Its digest cannot equal one computed now. But it can be computed
  # again as it was then: the steps of today with the command where the
  # token is. If that gives the digest in the record, the install was
  # built by these very steps, and the record gets today's digest of
  # them. If no command gives it, some step was another, and the record
  # keeps the digest it has: it will not compare equal, which is the
  # truth.
  #
  # So the commands, the [cc, cxx] pairs to try, can be as many as one
  # likes: a wrong one proves nothing, and a digest that matches
  # proves every other word of the recipe. The block gives them, and
  # is asked only when the digest is not today's already.
  #
  # Nor did such a record say what was in the files of the repository
  # its recipe read. `copies` does, {file => the copy the install was
  # built from, which it still has}: the record gets the line a build
  # would write today, with the digest of the copy, and is compared
  # with the file as any other. A copy that is gone is "missing", and
  # equal to no file. What the record does say of a file stands.
  def with_the_token(kv, steps, copies, &commands)
    built = kv["recipe"].first
    today = Recipe.digest(steps)
    same = built == today || commands.call.any? { |cc, cxx|
      built == Recipe.digest(steps, { "HOST_CC" => cc, "HOST_CXX" => cxx })
    }
    return kv if !same
    files = copies.map { |f, copy| file_line(f, digest_file(copy)) }
                  .reject { |l| kv["file"].any? { |x| same_file?(x, l) } }
    return kv.merge("recipe" => [today], "file" => kv["file"] + files)
  end

  # A file and the digest of what was in it, as a line says them.
  def file_line(path, digest) = "#{normalize(path.to_s)} #{digest}"

  # Are two such lines about one file?
  def same_file?(a, b) = a.split.first == b.split.first

  # The record in `dir` made to say that what was in the file `path`
  # when the install was built has `digest`: for an install built again
  # in place, from another content of that one file. Its other lines
  # are as true as they were, and the format is what says how to read
  # them. An install with no record has nothing to correct.
  def record_file(dir, path, digest)
    at = dir / FILE
    return if !at.file?
    kv = read_any(File.read(at))
    line = file_line(path, digest)
    kv["file"] = kv["file"].reject { |l| same_file?(l, line) } + [line]
    Record.write(at, pairs_of(kv, kv["format"].first.to_i))
  end

  # The system libraries a record names, as {path => digest then}.
  def syslibs_of(dir)
    path = dir / FILE
    return {} if !path.file?
    return read_any(File.read(path))["syslib"].to_h { |v|
      p, d = v.split(" ", 2)
      [p, d.to_s]
    }
  end

  # Which of a record's system libraries have changed under it: gone,
  # or with another digest now. {path => "missing" | "changed"}.
  def syslibs_changed(dir)
    return syslibs_of(dir).filter_map { |p, then_digest|
      now = File.file?(p) ? digest_file(p) : "missing"
      next nil if now == then_digest
      [p, now == "missing" ? "missing" : "changed"]
    }.to_h
  end

  # The record as {key => [values]}, whichever spelling wrote it: the
  # `key value` of formats 1..3 (a `file` line padded to a column),
  # or the `key: value` of 4.
  def read_any(text)
    return Record.parse(text) if text.lines.first.to_s.start_with?("format: ")
    kv = Hash.new { |h, k| h[k] = [] }
    for line in text.lines do
      k, v = line.chomp.split(" ", 2)
      kv[k] << v.to_s.strip if k
    end
    return kv
  end

  # Which scheme wrote this record. A record from before the line
  # existed is a 1, which is what it was; no record is no scheme,
  # and nil says so rather than a number.
  def format_of(dir)
    path = dir / FILE
    return nil if !path.file?
    f = read_any(File.read(path))["format"].first
    return f ? f.to_i : 1
  end

  # The lines that decide whether an install matches its sources,
  # spelled one way whichever format wrote them. Everything else in
  # the file is for a human to read.
  COMPARABLE = ["recipe", "file", "source"].freeze

  # The keys a record is judged on: the comparable ones it has. A
  # record from before sources were written says nothing about them,
  # and is judged on what it says -- not called stale for a line it
  # could not have. Once it has source lines, they count.
  def judged_keys(text)
    kv = read_any(text)
    return COMPARABLE.select { |k| k != "source" || kv[k].any? }
  end

  # BOTH sides of the comparison go through this, which is what makes
  # the promise true: adding an informational field cannot make every
  # install look stale. Only the recorded side was filtered, and the
  # `format` line -- the first informational line that is always
  # written -- promptly made eight healthy installs read changed.
  #
  # The order of a key's lines says nothing: two sides that name the
  # same files with the same digests are the same.
  def comparable_lines(text, keys: COMPARABLE)
    kv = read_any(text)
    return keys.flat_map { |k| kv[k].sort.map { |v| "#{k}: #{v}" } }
               .join("\n")
  end

  # Read back the comparable lines only, on the keys the record is
  # judged on.
  def comparable(dir)
    path = dir / FILE
    return nil if !File.file?(path)
    text = File.read(path)
    return comparable_lines(text, keys: judged_keys(text))
  end

  def write(dir, recipe:, files:, argv: nil, sources: {}, syslibs: {})
    Record.write(dir / FILE, pairs(recipe: recipe, files: files, argv: argv,
                                   sources: sources, syslibs: syslibs))
  end

  # A record of an older spelling rewritten in this one, its digests
  # kept as they are: not a new judgement, the same one in the shape
  # every record has now. Nothing for a record already in it.
  def rewrite_in_place(dir)
    path = dir / FILE
    return false if !path.file?
    text = File.read(path)
    return false if text.start_with?("format: ")
    kv = read_any(text)
    return false if kv["format"].first.to_i <= LAST_INCOMPARABLE
    Record.write(path, pairs_of(kv, format_kept(kv)))
    return true
  end
end
