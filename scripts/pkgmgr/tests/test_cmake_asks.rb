# SPDX-License-Identifier: BSD-2-Clause
#
# WHAT CMAKE ASKS THE PACKAGE MANAGER, AND ABOUT WHAT.
#
# CMake asks two questions at every configure: is what is installed up
# to date (--check-for-updates), and where is it (--print-layout). Both
# are about one target, and the package manager takes the target from
# the environment, which in a configure is not where it is: with
# -DARCH=riscv64 the first question was asked about i386, and a stale
# u-boot was used without a word. So both pass PKGMGR_ENV, all of it.
#

require_relative 'test_helper'

class TestCMakeAsks < Minitest::Test

  include TestHelper
  include SourceAudit

  # Read when asked: the copies a mutant is judged in have the package
  # manager and not the build system.
  def cmake = File.read(MAIN_DIR / "CMakeLists.txt").gsub(/^\s*#.*$/, "")

  # What the package manager reads of the environment to know the tree
  # and the target it is asked about (early_logic.rb, main.rb).
  # TCROOT_PARENT is only another way to say TCROOT.
  ASKED_ABOUT = %w[TCROOT ARCH BOARD GCC_TC_VER CC CXX].freeze

  def test_every_question_says_what_it_is_about
    asked = cmake.scan(/COMMAND\s+([^)]*?\$\{PKGMGR_MAIN\}[^)]*?--[\w-]+)/)
                 .flatten.map { |c| c.split.join(" ") }
    how = "${CMAKE_COMMAND} -E env ${PKGMGR_ENV} ${PKGMGR_RUBY} " \
          "${PKGMGR_MAIN} -q "
    assert_equal [how + "--check-for-updates", how + "--print-layout"], asked

    # ...and there is no other way it is run.
    assert_equal asked.length, cmake.scan(/COMMAND[^)]*PKGMGR_MAIN/).length
  end

  def test_the_environment_is_the_whole_target
    env = cmake[/set\(PKGMGR_ENV\s+([^)]*)\)/, 1].split
    assert_equal ASKED_ABOUT, env.map { |v| v.split("=").first }
    assert env.all? { |v| v.match?(/\A\w+=\$\{\w+\}\z/) }, env.inspect
  end
end

# The other end of the same: an install that only riscv64 has is looked
# at when the question is about riscv64, and only then.
class TestTheCheckIsAboutOneTarget < Minitest::Test

  include TestHelper

  def test_an_install_of_another_target_is_not_looked_at
    reset_pkgmgr!
    with_fake_tc do
      rv = ALL_ARCHS["riscv64"]
      boot = FakePackage.new("boot", arch_list: [rv],
                                     board_list: ["qemu-virt"])
      pkgmgr.register(boot)
      fake_install(boot, at: Coords.target(rv, "qemu-virt", FAKE_GCC_VER),
                         record: :changed)
      ask = ->(arch, board) {
        with_context(ARCH: arch, BOARD: board) {
          run_cli("--check-for-updates", "-q")
        }
      }
      assert_equal [0, ""], ask.call(ALL_ARCHS["i386"], "pc")
      assert_equal [2, "NEEDS_REBUILD boot\n"], ask.call(rv, "qemu-virt")
      assert_equal [0, ""], ask.call(rv, "licheerv-nano")
    end
  end
end
