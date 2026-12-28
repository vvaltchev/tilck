# SPDX-License-Identifier: BSD-2-Clause
#
# WHAT THE PACKAGE MANAGER IS ALLOWED TO READ.
#
# Every logic bug this tree has had was one bug: a question about a
# specific installation, answered from ambient state -- the global
# ARCH, the global BOARD, the stack that happened to be current --
# instead of from that installation's own coordinates. Six spellings
# of it were fixed one at a time, each found by a real command doing
# the wrong thing, because nothing said where the next one was.
#
# This is the thing that says. It parses every file of the package
# manager and reports:
#
#   R1  a read of ARCH, BOARD, DEFAULT_BOARD or HOST_VER_GCC anywhere
#       but the definitions, the CLI boundary, and the two accessors
#       that own the answer (PackageManager#target_arch, #board_for,
#       #current_host_stack);
#
#   R2  an identity comparison on a PART of a coordinate --
#       `e.arch == arch`, `x.compiler == cc` -- outside the value
#       object that IS the identity. An arch is two thirds of a
#       coordinate; matching on it took both boards of riscv64.
#
#   R4  a read of what is only true of this machine -- the command of
#       its compiler, its arch, its OS -- anywhere but the definitions
#       and the owners. A recipe names such a value by a token
#       (Package#build_tokens): one that says it is another recipe to
#       another shell. That no recipe holds one, however it got there
#       -- in a heredoc, whose inside the parser does not give -- is
#       TestNoRecipeSaysTheMachine's to check; this names the line.
#
#   R5  a use of ENV, or of getenv, anywhere but its owners. A variable
#       of the shell that a build step reads is a part of the build that
#       its recipe does not say. BaseEnv is what a build starts from;
#       each of the doors that add to it is on the list, by method.
#
#   R6  a use of the standard input -- STDIN, $stdin, a bare gets, a
#       program that is given one (`in:`, or Program's `input:`) --
#       anywhere but its owners, or a door of BaseEnv opened anywhere but
#       where it is known to be. A build has nothing on its standard input
#       because it is all inside of BaseEnv.enter: what could give it the
#       user's terminal back is one of these.
#
#   R7  a program started, or a signal sent, anywhere but in Program.
#       What has to be true of every program of a build is made true
#       there; one that is started elsewhere has none of it, and nobody
#       would notice before it matters.
#
#   R8  a signal handled, or a rescue of what ends us, anywhere but in
#       Stops. A stop goes from where it comes to the end of the run, and
#       says itself there: who catches it on the way makes a failure of it,
#       or a second message.
#
# There was a third rule, R3, on writes to the scope variables outside
# the methods that opened and closed them. A scope is a value now
# (scope.rb): nothing holds one, so nothing can leave one open.
#
# A parse tree, not regexes: a string "ARCH=x86" in a make invocation
# is not a read, a comment is not a read, and a receiver is not a bare
# name. See ruby_tree.rb for the parser and why it is the one it is.
#
# It is a test, so a new reader fails the suite the day it is written,
# with file, method and line. An allowlist entry needs a reason, and
# the test that the entry still names a real method is what stops the
# list from rotting.
#

require 'pathname'
require_relative '../ruby_tree'

module AmbientLint

  AMBIENT      = %i[ARCH BOARD DEFAULT_BOARD HOST_VER_GCC
                    HOST_OS_ARCH HOST_DISTRO HOST_CC].freeze
  MACHINE      = %i[HOST_CC_CMD HOST_CXX_CMD HOST_ARCH HOST_OS OS].freeze
  COMPARISONS  = %i[== != eql?].freeze
  READS_INPUT  = %i[gets readline readlines].freeze
  DOORS        = %i[enter leave].freeze

  # What starts a program, or signals one: of Kernel, bare or not, and of
  # those that have it for a purpose (an empty list is all they have). A
  # command between backticks is a node of its own.
  STARTS       = %i[system spawn exec fork].freeze
  STARTERS     = {
    "Kernel" => STARTS, "Open3" => [], "PTY" => [], "IO" => %i[popen],
    "Process" => %i[spawn exec fork daemon detach kill],
  }.freeze

  # What a stop is raised as, and what it is one of.
  STOPS        = /\b(SignalException|Interrupt|SystemExit|Exception|Stop)\b/

  # `arch` and `compiler` are each a part of a coordinate, and an
  # InstallInfo still carries them. `target_arch` is not one: it is
  # what a cross compiler produces code FOR, metadata a compiler
  # install has and nothing else does, so selecting a compiler by it
  # is the right question rather than a partial one.
  PARTIAL_KEYS = %i[arch compiler].freeze

  # The node types a method call comes as, in Ripper's tree: with a
  # receiver (call, command_call), bare (vcall), with arguments and
  # no parentheses (command), or one of those wrapped in the node that
  # adds the parenthesised arguments or the block.
  CALLS        = %i[call command_call vcall fcall command
                    method_add_arg method_add_block].freeze
  DEFS         = %i[def defs].freeze

  Violation = Struct.new(:rule, :file, :method, :line, :text) do
    def where = "#{file}##{method || "<top>"}"
    def to_s = "#{rule}  #{file}:#{line}  #{where}  #{text}"
  end

  module_function

  # Every *.rb of the package manager proper: the tests are not the
  # subject, and a test may hold a planted violation on purpose.
  def sources(dir)
    return Pathname.glob(dir / "*.rb").sort
  end

  def scan_dir(dir)
    return sources(dir).flat_map { |f| scan_file(f) }
  end

  def scan_file(path)
    src = File.binread(path.to_s)
    return scan_source(src, file: Pathname(path).basename.to_s)
  end

  # A source parsed once, for whoever asks: to parse them all is half a
  # second, and each entry of an allowlist is a question about one.
  def tree_of(src)
    @trees ||= {}
    return @trees[src] ||= RubyTree.new(src)
  end

  def scan_source(src, file: "<string>")
    tree = tree_of(src)
    out = []
    tree.each_node { |node, up| check(tree, node, up, file, out) }
    return out
  end

  def call_name(n)
    case n.type
    when :call, :command_call         then leaf_sym(n.children[2])
    when :vcall, :fcall, :command     then leaf_sym(n.children[0])
    when :method_add_arg, :method_add_block then call_name(n.children[0])
    end
  end

  def leaf_sym(x) = x.is_a?(RubyTree::Node) && x.leaf? ? x.text.to_sym : nil

  # [:def, name, ...] and [:defs, receiver, period, name, ...].
  def def_name(d)
    return d.children[0].text if d.type == :def
    return "self.#{d.children[2].text}"
  end

  def call?(x) = x.is_a?(RubyTree::Node) && CALLS.include?(x.type)

  # Is the innermost call around a node one of Program's?
  def for_program?(tree, up)
    call = up.find { |n| n.type == :method_add_arg }&.children&.first
    return call&.type == :call && tree.text(call.children[0]) == "Program"
  end

  # `up` is the chain of enclosing nodes, nearest first. The method a
  # violation is reported in is the nearest def on it; a
  # module_function module (Main, Layout) and a class body look the
  # same to this, and `def self.x` is "self.x".
  def check(tree, node, up, file, out)

    found = ->(rule) {
      scope = up.find { |n| DEFS.include?(n.type) }
      out << Violation.new(rule, file, scope && def_name(scope),
                           tree.line_of(node.range.begin),
                           tree.line_text(node))
    }

    case node.type
    when :var_ref
      leaf = node.children[0]
      if leaf.type == :@const
        found.call(:R1) if AMBIENT.include?(leaf.text.to_sym)
        found.call(:R4) if MACHINE.include?(leaf.text.to_sym)
        found.call(:R5) if leaf.text == "ENV"
      end
      found.call(:R6) if %w[STDIN $stdin].include?(leaf.text)

    when :fcall, :command, :vcall
      found.call(:R5) if call_name(node) == :getenv
      found.call(:R6) if READS_INPUT.include?(call_name(node))
      found.call(:R7) if STARTS.include?(call_name(node))
      found.call(:R8) if call_name(node) == :trap

    when :rescue
      what = node.children[0]
      found.call(:R8) if what && tree.text(what).match?(STOPS)

    when :assoc_new
      key = node.children[0]
      found.call(:R6) if key.type == :@label &&
                         (key.text == "in:" ||
                          key.text == "input:" && for_program?(tree, up))

    when :xstring_literal
      found.call(:R7)

    when :binary
      left, op, _right = node.children
      if COMPARISONS.include?(op) && call?(left) &&
         PARTIAL_KEYS.include?(call_name(left))
        found.call(:R2)
      end

    when :call, :command_call
      recv = node.children[0]
      if COMPARISONS.include?(call_name(node)) && call?(recv) &&
         PARTIAL_KEYS.include?(call_name(recv))
        found.call(:R2)
      end
      found.call(:R6) if DOORS.include?(call_name(node)) &&
                         tree.text(recv) == "BaseEnv"

      if (names = STARTERS[tree.text(recv).delete_prefix("::")])
        found.call(:R7) if names.empty? || names.include?(call_name(node))
      end
      found.call(:R8) if call_name(node) == :trap

    end
  end

  # The methods a file defines, as "name" / "self.name" -- what an
  # allowlist entry has to still point at.
  def methods_of(path)

    tree = tree_of(File.binread(path.to_s))
    out = []

    tree.each_node { |n, _|
      out << def_name(n) if DEFS.include?(n.type)
    }

    return out
  end

  # Drop the allowlisted violations. An entry is "file.rb" (the whole
  # file) or "file.rb#method"; a violation matches on either.
  def apply_allowlist(violations, allow)
    keys = allow.keys
    return violations.reject { |v|
      keys.include?(v.file) || keys.include?(v.where)
    }
  end
end
