# SPDX-License-Identifier: BSD-2-Clause

require 'io/console'

module Term

  # Basic ANSI colors (used by package status display)
  RED = "\e[0;31m"
  GREEN = "\e[0;32m"
  YELLOW = "\e[1;33m"
  BLUE = "\e[1;34m"
  MAGENTA = "\e[1;35m"
  WHITE = "\e[1;37m"
  RESET = "\e[0m"

  # xterm-256 colors (used by test runner and system tests)
  GREEN256 = "\e[38;5;40m"
  DARK_GREEN256 = "\e[38;5;28m"
  RED256   = "\e[38;5;196m"
  YELLOW256 = "\e[38;5;220m"
  CYAN256  = "\e[38;5;75m"
  GRAY256  = "\e[38;5;245m"

  # Text attributes
  BOLD = "\e[1m"
  DIM  = "\e[2m"

  # Reusable decorations
  HLINE = "#{DIM}#{"─" * 72}#{RESET}"

  module_function

  # How wide a line may be on `io`: 80 unless io is a terminal whose
  # width is known, then that width, capped -- a line of prose does
  # not get better past 120 columns, however wide the window.
  def columns(io = $stdout, default: 80, max: 120)
    return default if !io.tty?
    cols = (io.winsize[1] rescue 0)
    return cols > 0 ? [cols, max].min : default
  end

  # Can we ask the user a question and expect an answer?
  def interactive? = STDIN.tty? && STDOUT.tty?

  # Ask a yes/no question on the terminal.
  #
  # Returns `default` on EOF -- a closed stdin, a pipe, a CI runner --
  # so that a non-interactive run can never block forever waiting for
  # an answer that is not coming. That also means this cannot tell
  # "the user pressed enter" from "there is nobody there": a caller
  # whose question must not be answered by default has to check
  # interactive? before asking.
  def ask_yes_no(question, default: true)
    print "#{question} #{default ? "[Y/n]" : "[y/N]"}: "
    answer = STDIN.gets&.strip&.downcase
    return default if answer.nil? || answer.empty?
    return answer.start_with?("y")
  end

  # Ask which of `choices` it is to be, {key => what it does}: the key, or
  # nil if there is nobody to ask. The last one is for a user who only
  # presses enter, so it has to be the one that does no harm. What is none
  # of them is asked again.
  def choose(question, choices)
    return nil if !interactive?
    show_choices(choices)
    *others, default = choices.keys
    loop do
      print "#{question} [#{[*others, default.upcase].join("/")}]: "
      answer = STDIN.gets&.strip&.downcase
      return nil if answer.nil?
      return default if answer.empty?
      return answer if choices.key?(answer)
    end
  end

  def show_choices(choices)
    choices.each { |key, what| puts "  #{key}  #{what}" }
  end

  def makeWhite(s) = "#{WHITE}#{s}#{RESET}"
  def makeRed(s) = "#{RED}#{s}#{RESET}"
  def makeGreen(s) = "#{GREEN}#{s}#{RESET}"
  def makeDarkGreen(s) = "#{DARK_GREEN256}#{s}#{RESET}"
  def makeYellow(s) = "#{YELLOW}#{s}#{RESET}"
  def makeBlue(s) = "#{BLUE}#{s}#{RESET}"
  def makeMagenta(s) = "#{MAGENTA}#{s}#{RESET}"

end
