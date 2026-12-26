# SPDX-License-Identifier: BSD-2-Clause
#
# THE ENVIRONMENT EVERY BUILD STARTS FROM.
#
# A build is what its recipe says, whoever starts it and from whichever
# shell. But a program inherits the environment of the one that runs it:
# a CFLAGS, a MAKEFLAGS, a PKG_CONFIG_PATH or an ARCH exported in the shell
# reached every configure and every make, changed what they built, and left
# no trace, since the record of an install is made of its recipe.
#
# So a build sees the variables named here and no other. It is the list of
# what is let in, not of what is kept out: a variable that nobody thought of
# stays outside. Whatever else a build needs comes in by the doors that say
# it: a step's own `env`, what the dependencies publish (BuildEnv), the
# cross compiler of a target package (PackageManager#with_cc), the stack's
# (Package#with_stack_toolchain), cargo's (CargoBuild). Those set ENV while
# they are open, over what is here.
#
# Its standard input is a part of that, inherited in the same way: there is
# nothing on it. The configure of ncurses makes one check more when it is no
# terminal, so what was built depended on where the build was started from;
# and a program with a question to ask, seen by nobody since the output goes
# to a log, would wait for ever. It finds the end of the file at once.
#
# Around the whole of Executor.build and of Package#configure, so that a
# program is in it whoever starts it: a step, `patch`, a `make clean`, a
# check of what was built. What is not a build steps out of it: the fetch of
# a source, which has the network to reach (SourceRef#download). The menu of
# -C is a build's program too, but for the user, on the user's terminal; the
# build that follows it is one like any other (Package#rebuild_from_config).
#
# Not in any digest, as the compilers of those doors are not: the values are
# the same for every build, and a change here is a change of the package
# manager, to be judged as one.
#
require_relative 'early_logic'

module BaseEnv

  # The same on every machine.
  FIXED = {
    # The messages a tool prints, the order it sorts in and the way it
    # writes a number are not the user's language. UTF-8, because sources
    # have names and strings in it.
    "LANG"   => -> { "C.UTF-8" },
    "LC_ALL" => -> { "C.UTF-8" },

    # A step writes to a log. Set rather than missing, since a program that
    # asks for the terminal's name takes "dumb" for an answer and no name
    # for an error.
    "TERM"   => -> { "dumb" },

    # A build runs under the toolchain, which sits inside this checkout, and
    # an upstream build that asks git about its own tree -- a version banner
    # from `git describe` -- must not be answered by ours: a pack carries no
    # .git, so git would walk up and find Tilck's, and micropython once
    # printed our commit as its version. Discovery stops at the toolchain.
    "GIT_CEILING_DIRECTORIES" => -> { TC.to_s },

    # ...and a git that a build runs never asks for a name or a password: the
    # output of a step goes to a log, so the question would be seen by nobody
    # and the build would wait for ever. The configure of a recent QEMU gets
    # a subproject this way. As for a fetch of ours (Cache).
    "GIT_TERMINAL_PROMPT" => -> { "0" },

    # HOME is let in for what is said below, and two other things come with
    # it that are no part of a build. The Python packages a user installed
    # for themselves: our own Python of the same version would read them, and
    # QEMU's configure takes a meson it finds there before the one it ships.
    # And pip's configuration, the user's and the machine's, which can send
    # an install elsewhere than where the recipe put it.
    "PYTHONNOUSERSITE" => -> { "1" },
    "PIP_CONFIG_FILE"  => -> { File::NULL },

    # Python saves the bytecode of a module it imports beside the module, and
    # the modules a build imports are in the installs of other packages: our
    # Python and our meson. An install would change after it was recorded, and
    # hold what the builds since happened to import. The price is a slower
    # start: meson's takes 0.4 seconds and not 0.1. What compiles modules on
    # purpose, as an install of Python code does, still writes them.
    "PYTHONDONTWRITEBYTECODE" => -> { "1" },
  }.freeze

  # What only the machine can say, each with the reason why a build cannot
  # do without. As the shell has it, or not there at all.
  LET_IN = {
    "PATH" =>
      "where the host's tools are: Homebrew's and the ports' are in no " \
      "default place. With what the package manager put in front of it",
    "HOME" =>
      "where rustup and cargo keep what they run, unless told otherwise, " \
      "and what brew refuses to start without",
    "TMPDIR" =>
      "where there is room to write, when it is not /tmp: macOS gives " \
      "each user a directory",
    "DEVELOPER_DIR" =>
      "which Xcode the compiler of macOS is from: the one that was asked " \
      "its version for the coordinates has to be the one that builds",
  }.freeze

  # ...and what one kind of work needs besides, let in for it alone.
  BESIDES = {
    # A program for the user, on the user's terminal: menuconfig.
    terminal: {
      "TERM"          => "which terminal it is",
      "TERMINFO"      => "where that terminal is described, when it brings " \
                         "its own description",
      "TERMINFO_DIRS" => "the same, for more than one place",
    },

    # cargo gets the crates while it builds, each checked against the sum
    # in Cargo.lock: what the network looks like changes nothing of them.
    cargo: {
      "CARGO_HOME"    => "where cargo is, when it is not under HOME",
      "RUSTUP_HOME"   => "where the compiler is that rustup's rustc runs, " \
                         "when it is not under HOME",
      **%w[http_proxy https_proxy all_proxy no_proxy
           HTTPS_PROXY ALL_PROXY NO_PROXY].to_h { |v|
        [v, "the way to the network, where there is a proxy in it"]
      },
      "SSL_CERT_FILE" => "whom to trust there",
      "SSL_CERT_DIR"  => "the same, as a directory",
    },
  }.freeze

  # The standard input as the programs we start inherit it: the descriptor,
  # and not STDIN, which reads ahead into a buffer of its own.
  INPUT = IO.for_fd(0, autoclose: false)
  NOTHING = File.open(File::NULL)

  # What is the shell's own, for as long as a build's is in its place.
  Shell = Data.define(:env, :input)
  @shell = nil

  # The environment a build starts from, as a value: also for a question to
  # the machine whose answer is compared with what a build found.
  def self.vars(besides = nil)
    return FIXED.transform_values(&:call)
                .merge(from_shell(LET_IN))
                .merge(besides ? self.besides(besides) : {})
  end

  # What the shell has of the variables one kind of work needs.
  def self.besides(kind) = from_shell(BESIDES.fetch(kind))

  # Is ENV that of a build?
  def self.open? = !@shell.nil?

  # Run the block with ENV and the standard input as a build has them, and
  # put the shell's back.
  def self.enter(besides = nil, &block)
    raise "INTERNAL ERROR: a build started by a build" if open?
    shell = Shell.new(env: ENV.to_h, input: INPUT.dup)
    input = besides == :terminal ? shell.input : NOTHING
    return swapped(vars(besides), input, shell, &block)
  ensure
    shell&.input&.close
  end

  # Run the block with what is the shell's, from inside a build or not.
  def self.leave(&block)
    return block.call if !open?
    return swapped(@shell.env, @shell.input, nil, &block)
  end

  # ENV is `env` and the standard input `input` for the block, and `shell`
  # is what is kept of the shell's.
  def self.swapped(env, input, shell)
    before, was, kept = ENV.to_h, INPUT.dup, @shell
    @shell = shell
    ENV.replace(env)
    INPUT.reopen(input)
    return yield
  ensure
    INPUT.reopen(was)
    was.close
    ENV.replace(before)
    @shell = kept
  end

  # Those of `names` that the shell has, whatever ENV is at the moment.
  def self.from_shell(names)
    shell = @shell ? @shell.env : ENV
    return names.keys.to_h { |k| [k, shell[k]] }.compact
  end

  private_constant :INPUT, :NOTHING, :Shell
  private_class_method :swapped, :from_shell
end
