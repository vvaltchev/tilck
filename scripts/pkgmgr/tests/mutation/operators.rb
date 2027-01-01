# SPDX-License-Identifier: BSD-2-Clause
#
# MUTATION OPERATORS: the ways a line of the logic core can be wrong.
#
# Line coverage says a line ran. It cannot say whether any test would
# have noticed had the line been wrong, and every bug this package
# manager has had was on a line that ran, under a test that passed.
# The question worth asking is the second one, and the way to ask it
# is to make the line wrong on purpose and run the suite: a mutant the
# suite kills is a line the tests defend; a mutant that survives is a
# test that does not exist, named to the line.
#
# The operators here are not generic. Each is a bug this tree has
# actually had, or its nearest neighbour:
#
#   O1  a comparison flipped              ==/!=  </<=  >/>=
#   O2  a conjunction flipped             && <-> ||
#   O3  a negation dropped                !x -> x
#   O4  one conjunct dropped              a && b -> a, -> b
#   O5  a guard deleted                   `return x if c` / `next if c`
#   O6  a fallback dropped                a || b -> a
#   O7  "all" and "nothing" swapped       nil <-> "ALL", :all <-> nil
#   O8  a filter inverted                 select/reject, any?/all?
#   O9  a scope not passed                pkg_dirname -> name;
#                                         coords(v) -> coords()
#   O10 a value of the machine said       "$HOST_CC" -> "#{HOST_CC_CMD}"
#       where a recipe names it
#   O11 one half of a list left out       f(a) + g(b) -> f(a), -> g(b)
#   O12 a pattern that reaches further    "*.diff" -> "**/*.diff"
#       down
#   O13 a link followed that is not to    File.join(d, n) ->
#       be, or not followed that is         File.realpath(File.join(d, n));
#                                         File.realpath(x) -> x
#   O14 a block outside of what it is to  BaseEnv.enter { x } ->
#       run in                              proc { x }.call
#   O15 what is at a path left there,     take_out(p) -> nil;
#       with something else to go there     undo.keep(p) -> nil
#   O16 a file written over in its place    write_whole(p, t) ->
#                                             File.write(p, t)
#   O17 what is to go in one instant        File.rename(p, q) ->
#       deleted file by file where it is      remove_tree(p)
#   O18 a walk over all that is needed,     walk(r, g) { true } ->
#       cut at what is installed              { !installed.include?(_1) }
#   O19 what we started not told, or a      signal(s) -> nil;
#       lock neither taken nor let go         f.flock(m) -> nil
#   O20 a program without what it is        given[LOCKS + i] = f -> nil
#       to have from its start
#   O21 a part that is accepted by itself,  undoing(undo) { } ->
#       and not with what it is a part of     undoing { }
#   O22 what is judged, not there for who   w.counting(p) -> w
#       judges it
#   O23 no word left for whoever comes      hold_place(d, from: o) -> nil
#       after a kill
#   O24 what a killed build had set aside,  settle(r, a) -> nil
#       not looked for
#   O25 a build in the place of an install  Replace.new(install: i,
#       that does not know of it              build: b) -> b
#   O26 a stack that was named, and not     f(w, stack: s, needed: n) ->
#       passed on                             f(w, stack: nil, needed: n)
#   O27 what is asked only where it is      add_sources(d) { x } ->
#       lacking, asked in any case            (v = x; add_sources(d) { v })
#   O28 what is installed not told to who   resolve_target(r, n, v,
#       looks for a version there             world: w) -> world: nil
#   O29 that only what a build uses is      f(w, stack: s, needed: n) ->
#       asked about, and not passed on        f(w, stack: s, needed: false)
#
# Two operators retired with the shapes they made: "a scope not
# opened" (with_target_coords narrowed, board_for and target_arch
# read as globals) and "a scope not restored" (@x = prev -> nil).
# A scope is a value handed to whoever asks now (scope.rb); there is
# no block to open and nothing to put back.
#
# Row 4 of the bug table (a recipe judged at the wrong stack) is O9;
# row 2 (nil where "ALL" was meant) is O7; row 3 (an arch matched as
# a whole coordinate) is O4.
#
# A parse tree, like the lint: a site is a node, the mutant is a
# byte-range rewrite of the original source, and nothing is matched
# by regex. See ruby_tree.rb for the parser.
#

require_relative '../ruby_tree'

module Mutation

  Site = Struct.new(:file, :line, :op, :from, :to, :range) do
    def id = "#{File.basename(file)}:#{line}:#{op}:#{range.begin}"
    def to_s
      "#{File.basename(file)}:#{line}@#{range.begin}  #{op}  #{from} -> #{to}"
    end
  end

  RELATIONAL = { :== => "!=", :!= => "==", :< => "<=", :<= => "<",
                 :> => ">=", :>= => ">" }.freeze

  FILTERS = { select: "reject", reject: "select", any?: "all?",
              all?: "any?", find: "reject" }.freeze

  # Bare calls whose replacement answers from the wrong thing.
  AMBIENT = { pkg_dirname: "name" }.freeze

  # The calls that run a block in the environment of a build, or of the
  # shell again (BaseEnv); with the sysroot of a stack held, or the build of
  # a package; and with no stop in its middle (Stops).
  ENVIRONMENTS = %i[enter leave holding_the_sysroot holding_the_build
                    later].freeze

  # The calls that make a path free: what is there goes, or goes aside. The
  # word that an install is whole among them (Whole).
  FREES = %i[take_out keep rm_rf remove_tree discard unsay
             clear_place].freeze

  # The questions that -H narrows to one host stack, and --needed-by-tilck to
  # what a build uses. What each of the two says when it is not passed on.
  NARROWED = %i[stale_installs plan_rebuild plan_upgrade check_updates
                needs_of_target missing_dependencies].freeze
  NOT_NARROWED = { "stack" => ["O26", "nil"],
                   "needed" => ["O29", "false"] }.freeze

  # Who takes a version that is installed for one, if told what is.
  OF_WHAT_IS_THERE = %i[resolve_target resolve_version].freeze

  # The calls that reach another process: a signal, a lock.
  TELLS = %i[signal flock].freeze

  # What a program of a build has from its start: a group of its own, and
  # the locks. Named by the index it is put at.
  STARTS_WITH = /\A(:pgroup|LOCKS\b.*)\z/

  # What a token stands for on this machine: said in a recipe, another
  # recipe to the next shell.
  SAID = { "$HOST_CC" => '#{HOST_CC_CMD}', "$HOST_CXX" => '#{HOST_CXX_CMD}',
           "$PAR" => '#{BUILD_PAR}' }.freeze

  module_function

  # Every site in `src`, restricted to the byte ranges in `within`
  # (nil = the whole file).
  def sites(file, src, within: nil)

    tree = RubyTree.new(src)
    out = []

    tree.each_node { |node, up|
      at = tree.start_of(node)
      next if within && !within.any? { |r| r.cover?(at) }
      mutate(tree, node, up, file, out)
    }

    return out
  end

  # A default parameter value is an interface, not a decision: `ver =
  # nil` says the caller may omit it. Rewriting it to "ALL" changes
  # what callers that omit it get, which no test of THIS file can be
  # expected to pin; the callers' tests do. Not a site.
  def default_value?(up) = %i[opt_param kw_param].include?(up[0]&.type)

  # --- calls, as Ripper splits them ------------------------------------
  #
  # `f(a) { }` is three nodes: fcall inside method_add_arg inside
  # method_add_block. The name sits on the innermost, and "the call"
  # a rewrite replaces is the outermost.

  CALL_KINDS = %i[call command_call vcall fcall command].freeze
  WRAPPERS = %i[method_add_arg method_add_block].freeze

  def leaf?(x) = x.is_a?(RubyTree::Node) && x.leaf?

  # Is this a call, whatever it is wrapped in?
  def called?(x)
    return x.is_a?(RubyTree::Node) &&
           (CALL_KINDS + WRAPPERS).include?(x.type)
  end

  # The name leaf of a call node.
  def name_leaf(node)
    case node.type
    when :call, :command_call then node.children[2]
    else node.children[0]
    end
  end

  def call_name(node)
    leaf = name_leaf(node)
    return leaf?(leaf) ? leaf.text.to_sym : nil
  end

  def receiver(node)
    return %i[call command_call].include?(node.type) ? node.children[0] : nil
  end

  # The outermost node of the call `node` names.
  def unit_of(node, up)
    top = node
    up.each { |p|
      break if !WRAPPERS.include?(p.type) || !p.children[0].equal?(top)
      top = p
    }
    return top
  end

  # The argument nodes of a call unit.
  def args_of(x)

    return [] if !x.is_a?(RubyTree::Node)

    case x.type
    when :method_add_block          then args_of(x.children[0])
    when :method_add_arg            then args_of(x.children[1])
    when :command                   then args_of(x.children[1])
    when :command_call              then args_of(x.children[3])
    when :arg_paren, :args_add_block then args_of(x.children[0])
    when :list                      then x.nodes
    else []
    end
  end

  # The `&blk` argument of a call unit, if any.
  def block_arg_of(x)

    return nil if !x.is_a?(RubyTree::Node)

    case x.type
    when :method_add_block          then block_arg_of(x.children[0])
    when :method_add_arg            then block_arg_of(x.children[1])
    when :command                   then block_arg_of(x.children[1])
    when :command_call              then block_arg_of(x.children[3])
    when :arg_paren                 then block_arg_of(x.children[0])
    when :args_add_block
      b = x.children[1]
      return b.is_a?(RubyTree::Node) ? b : nil
    else nil
    end
  end

  # The arguments of a call that have a name, {name => node}.
  def named_args(tree, args)
    last = args.last
    return {} if !last.is_a?(RubyTree::Node) || last.type != :bare_assoc_hash
    return last.children[0].nodes.to_h { |a|
      [tree.text(a.children[0]).delete_suffix(":"), a]
    }
  end

  def add(out, file, tree, range, op, to)
    from = tree.src[range]
    return if from == to
    out << Site.new(file, tree.line_of(range.begin), op, from, to, range)
  end

  def mutate(tree, node, up, file, out)

    case node.type
    when :binary
      left, op, right = node.children

      # O1: the operator token only, so `a == b` stays `a != b`.
      if RELATIONAL.key?(op)
        add(out, file, tree, node.op_range, "O1", RELATIONAL[op])
      end

      if op == :"&&" || op == :and
        add(out, file, tree, node.op_range, "O2", "||")
        add(out, file, tree, node.range, "O4", tree.text(left))
        add(out, file, tree, node.range, "O4", tree.text(right))
      end

      if op == :"||" || op == :or
        add(out, file, tree, node.op_range, "O2", "&&")
        add(out, file, tree, node.range, "O6", tree.text(left))
      end

      # O11: a sum of what two calls answer. A list of what decides
      # something, made of two, was once made of one: the inputs of a
      # build were its patches, and not the files its recipe reads.
      if op == :+ && called?(left) && called?(right)
        add(out, file, tree, node.range, "O11", tree.text(left))
        add(out, file, tree, node.range, "O11", tree.text(right))
      end

    when :unary
      # O3
      op, operand = node.children
      if op == :! || op == :not
        add(out, file, tree, node.range, "O3", tree.text(operand))
      end

    when *CALL_KINDS
      name = call_name(node)
      recv = receiver(node)
      unit = unit_of(node, up)
      args = args_of(unit)
      blocked = unit.type == :method_add_block

      # O8
      if FILTERS.key?(name)
        add(out, file, tree, name_leaf(node).range, "O8", FILTERS[name])
      end

      # O9: a bare call answered from the wrong thing.
      if AMBIENT.key?(name) && recv.nil?
        add(out, file, tree, unit.range, "O9", AMBIENT[name])
      end

      if name == :coords && recv.nil? && args.length == 1
        add(out, file, tree, unit.range, "O9", "coords()")
      end

      # O13: a file by its name, and what the name leads to. The command
      # of the C++ compiler was once followed to the C driver.
      if recv && tree.text(recv) == "File" && name == :join
        add(out, file, tree, unit.range, "O13",
            "File.realpath(#{tree.text(unit)})")
      end
      if recv && tree.text(recv) == "File" && name == :realpath &&
         args.length == 1
        add(out, file, tree, unit.range, "O13", tree.text(args[0]))
      end

      # O14: what the block does, in the environment that is there. Every
      # build once ran in that of the shell.
      if ENVIRONMENTS.include?(name) && blocked
        block = tree.src[unit.children[0].range.end...unit.range.end]
        add(out, file, tree, unit.range, "O14", "proc#{block}.call")
      end

      # O15: what is there, left there. An install that was refused once
      # stayed, and the old one was put back inside of it.
      if FREES.include?(name) && !args.empty?
        add(out, file, tree, unit.range, "O15", "nil")
      end

      # O16: truncated, and then written. In a directory that is there: a
      # mutant that dies because there is none says nothing of this.
      if name == :write_whole && args.length == 2
        path, text = args.map { |a| tree.text(a) }
        add(out, file, tree, unit.range, "O16",
            "(FileUtils.mkdir_p(File.dirname(#{path})); " \
            "File.write(#{path}, #{text}))")
      end

      # O17: the end is the same, and whoever stops it finds a part.
      if recv && tree.text(recv) == "File" && name == :rename
        add(out, file, tree, unit.range, "O17",
            "remove_tree(#{tree.text(args[0])})")
      end

      # O19: a make was once left running by a package manager that ended.
      if TELLS.include?(name) && !args.empty?
        add(out, file, tree, unit.range, "O19", "nil")
      end

      # O21: a stop between the two instants once left the old install with
      # the sysroot of the new one.
      if name == :undoing && blocked && args.length == 1
        add(out, file, tree, unit.children[0].range, "O21", "undoing")
      end

      # O22: a check that finds no install has nothing against it, and says
      # that all is well.
      if name == :counting && recv
        add(out, file, tree, unit.range, "O22", tree.text(recv))
      end

      # O23: a rebuild that was killed once left nothing at the place of the
      # install, and the check had nothing to report.
      if name == :hold_place && !args.empty?
        add(out, file, tree, unit.range, "O23", "nil")
      end

      # O24: the old install, set aside by a rebuild that was killed, was
      # once deleted by the next.
      if %i[settle forget_the_kept].include?(name) && !args.empty?
        add(out, file, tree, unit.range, "O24", "nil")
      end

      # O25: built as where there is none, an install that is there is
      # skipped, or removed for it first.
      if name == :new && recv && tree.text(recv) == "Replace" &&
         (as = tree.text(args.last)[/\bbuild: (.*)\z/m, 1])
        add(out, file, tree, unit.range, "O25", as)
      end

      # O26: --rebuild took -H and rebuilt every stack. O29: a stale GCC that
      # no build of Tilck uses stopped them all.
      if NARROWED.include?(name)
        given = named_args(tree, args)
        NOT_NARROWED.each { |arg, (op, all)|
          next if !given.key?(arg)
          add(out, file, tree, given[arg].range, op, "#{arg}: #{all}")
        }
      end

      # O28: -u refused the name of an old version that is there.
      if OF_WHAT_IS_THERE.include?(name) && !args.empty? &&
         tree.text(args.last).start_with?("world:")
        add(out, file, tree, args.last.range, "O28", "world: nil")
      end

      # O27: a digest of every file in the cache, taken before anybody had
      # looked whether a record lacks one.
      if name == :add_sources && blocked
        asked = tree.text(unit.children[0])
        block = tree.src[unit.children[0].range.end...unit.range.end]
        add(out, file, tree, unit.range, "O27",
            "(v = (#{block.strip[1...-1].strip}); #{asked} { v })")
      end

    when :assign
      # O20: started without it, a program was told alone, and what it had
      # started was not; and the lock of its build was free under it.
      to = node.children[0]
      if to.type == :aref_field &&
         tree.text(to.children[1]).match?(STARTS_WITH)
        add(out, file, tree, node.range, "O20", "nil")
      end

    when :if_mod, :unless_mod
      # O5: a modifier guard whose whole body is one return/next.
      _cond, stmt = node.children
      if %i[return return0 next].include?(stmt.type)
        add(out, file, tree, node.range, "O5", "nil")
      end

    when :var_ref
      leaf = node.children[0]
      if leaf.type == :@kw && leaf.text == "nil" && !default_value?(up)
        add(out, file, tree, node.range, "O7", '"ALL"')
      end

      # O18: that what is installed has all that it needs, taken for
      # granted. A package was once removed, and built again after the
      # one that needs it.
      call = up.find { |p| p.type == :method_add_block }&.children&.first
      call = call.children[0] if call&.type == :method_add_arg
      if leaf.type == :@kw && leaf.text == "true" && call &&
         call_name(call) == :walk
        add(out, file, tree, node.range, "O18", "!installed.include?(_1)")
      end

    when :string_literal
      parts = node.children[0].nodes
      if parts.length == 1 && parts[0].type == :@tstring_content &&
         parts[0].text == "ALL" && !default_value?(up)
        add(out, file, tree, node.range, "O7", "nil")
      end

      # O12: the files right in a directory, and the ones of every
      # directory under it: the patches of an install's own arch were
      # once those of all.
      if parts.length == 1 && parts[0].type == :@tstring_content &&
         parts[0].text.start_with?("*.")
        add(out, file, tree, node.range, "O12", "\"**/#{parts[0].text}\"")
      end

    when :symbol_literal
      leaf = node.children[0].children[0]
      if leaf?(leaf) && leaf.text == "all" && !default_value?(up)
        add(out, file, tree, node.range, "O7", "nil")
      end

    when :@tstring_content
      # O10: each token in the text, where the text is a string's.
      if up[1]&.type == :string_literal
        node.text.scan(/\$\w+/) { |tok|
          at = node.range.begin + $~.begin(0)
          add(out, file, tree, at...at + tok.length, "O10",
              SAID.fetch(tok, tok))
        }
      end

      # A word of %w[] is a string and one of %i[] a symbol.
      words = up[1]&.type == :array ? up[1].opener : nil
      if %i[on_qwords_beg on_words_beg].include?(words) && node.text == "ALL"
        add(out, file, tree, node.range, "O7", "nil")
      end
      if %i[on_qsymbols_beg on_symbols_beg].include?(words) &&
         node.text == "all"
        add(out, file, tree, node.range, "O7", "nil")
      end

    end
  end

  # The source with one site rewritten.
  def apply(src, site)
    out = src.dup
    out[site.range] = site.to
    return out
  end

  # Byte ranges of the named methods in a file, for files where only
  # some methods are in scope.
  def method_ranges(src, names = nil)

    tree = RubyTree.new(src)
    want = names&.map(&:to_s)&.to_set
    out = []

    tree.each_node { |n, _|
      next if !%i[def defs].include?(n.type)
      name = n.type == :def ? n.children[0].text : n.children[2].text
      out << n.range if want.nil? || want.include?(name)
    }

    return out
  end

  # Lines excused by `# mutation: equivalent -- <reason>`: on the line
  # itself when it shares the line with code, or on the line BELOW
  # when the annotation stands alone (which is what keeps a long line
  # under eighty columns). Sites on an excused line are skipped, and
  # check-annotations requires each to still sit on a site.
  #
  # `# mutation: excluded -- <reason>` is for a line that is wrong when it
  # is mutated, and must not run so: the suite runs on somebody's desktop.
  # A test that runs nothing holds such a line, and the run names it.
  def equivalent_lines(src) = marked_lines(src, /equivalent|excluded/)

  def excluded_lines(src) = marked_lines(src, /excluded/)

  def marked_lines(src, kind)
    out = {}
    src.each_line.with_index(1) { |l, i|
      m = l.match(/#\s*mutation:\s*(?:#{kind})\s*--\s*(.+)$/)
      next if !m
      alone = l.strip.start_with?("#")
      out[alone ? i + 1 : i] = m[1].strip
    }
    return out
  end
end
