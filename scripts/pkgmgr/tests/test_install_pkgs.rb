# SPDX-License-Identifier: BSD-2-Clause
#
# HOW THE SYSTEM'S PACKAGES GET INSTALLED: scripts/bash_includes/install_pkgs.
#
# The script is the real one, run by bash with its own directory first in
# PATH: there the distro's package manager finds nothing installed, and what
# it and sudo are asked to do is written down and not done.
#
# With no terminal the script used to run the package manager directly, as
# if that said that it was root. A user got an error about a lock.
#

require_relative 'test_helper'

class TestInstallPkgs < Minitest::Test

  include TestHelper
  include SourceAudit

  # What each family asks its package manager, unattended and not.
  FAMILIES = {
    "debian_family" => ["apt install -y", "apt install"],
    "fedora"        => ["dnf install -y", "dnf install"],
    "arch"          => ["pacman -S --noconfirm", "pacman -S --needed"],
  }.freeze

  # Not installed, says the first of each pair. A sudo that wants a password
  # says no to -n; and what it is asked to run, it runs.
  TOOLS = {
    "dpkg"   => "exit 1",
    "rpm"    => "exit 1",
    "apt"    => 'echo "apt $*" >> "$RAN"',
    "dnf"    => 'echo "dnf $*" >> "$RAN"',
    "pacman" => '[ "$1" == -Q ] && exit 1; echo "pacman $*" >> "$RAN"',
    "sudo"   => <<~'SH',
      if [ "$1" == -n ]; then
          [ "$SUDO_ASKS" == 1 ] && exit 1
          shift
      fi
      [ "$1" == true ] || echo sudo >> "$RAN"
      "$@"
    SH
  }.freeze

  # [exit code, output, the commands that ran] of a family's function. Who
  # runs it, and that it's not in CI, is said after script_utils has looked:
  # the suite runs as root too, and in CI.
  def install(family, root: false, sudo_asks: false)
    Dir.mktmpdir do |d|
      for name, body in TOOLS do
        File.write("#{d}/#{name}", "#!/usr/bin/env bash\n#{body}\n")
        File.chmod(0755, "#{d}/#{name}")
      end
      inc = MAIN_DIR / "scripts" / "bash_includes"
      env = { "PATH" => "#{d}:#{ENV["PATH"]}", "RAN" => "#{d}/ran",
              "SUDO_ASKS" => sudo_asks ? "1" : "0", "ARCH" => "i386",
              "CONTRIB_PACKAGES" => nil }
      out = IO.popen([env, "bash", "-c", <<~SH, err: [:child, :out]], &:read)
        source "#{inc}/script_utils"
        source "#{inc}/install_pkgs"
        function is_root { #{root}; }
        RUNNING_IN_CI=
        install_#{family}
      SH
      ran = File.exist?("#{d}/ran") ? File.readlines("#{d}/ran") : []
      return [$?.exitstatus, out, ran.map(&:chomp)]
    end
  end

  # The families, each with the start of its command, or of the one that it
  # has when somebody can answer.
  def each_family(attended: false)
    FAMILIES.each { |f, cmds| yield f, cmds[attended ? 1 : 0] }
  end

  def with_no_terminal
    File.open(File::NULL) { |null| with_input(null) { yield } }
  end

  def test_with_no_terminal_a_user_goes_through_sudo
    with_no_terminal do
      each_family do |family, cmd|
        rc, out, ran = install(family)
        assert_equal 0, rc, out
        assert_equal "sudo", ran[0], family
        assert_match(/\A#{cmd} .*\bcmake\b/, ran[1])
      end
    end
  end

  # Nobody can type the password: nothing runs, and the command is said.
  def test_with_no_terminal_and_a_sudo_that_asks_it_stops
    with_no_terminal do
      each_family do |family, cmd|
        rc, out, ran = install(family, sudo_asks: true)
        assert_equal 1, rc, family
        assert_empty ran
        assert_match(/as root:\n\n +#{cmd} .*\bcmake\b/, out)
      end
    end
  end

  def test_root_needs_no_sudo
    with_no_terminal do
      each_family do |family, cmd|
        rc, out, ran = install(family, root: true)
        assert_equal 0, rc, out
        assert_match(/\A#{cmd} /, ran[0])
        assert_equal 1, ran.length
      end
    end
  end

  def test_in_a_terminal_both_can_ask
    on_a_terminal do
      each_family(attended: true) do |family, cmd|
        rc, out, ran = install(family, sudo_asks: true)
        assert_equal 0, rc, out
        assert_equal "sudo", ran[0], family
        assert_match(/\A#{cmd} (?!-y)/, ran[1])
      end
    end
  end
end
