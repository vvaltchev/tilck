# SPDX-License-Identifier: BSD-2-Clause
#
# A CTRL-C AT A GIVEN POINT of a package manager that runs in a process of
# its own: this file is loaded before it (ruby -r), by test_stops.rb.
#
# STOP_AT says where:
#
#   "load <file>"     when the first class or module of that file begins
#   "call <method>"   when a method of that name is called for the first time
#
# There, what handles an INT is called, as Ruby does when one comes. No
# signal is sent.
#
# SUCH A PROCESS DOES NOTHING BUT COME TO ITS STOP. It is asked for real
# things, an install among them, on the machine of whoever runs the suite. If
# the method that STOP_AT names had another name one day, or if somebody made
# nothing of the stop, it would go on and do them: fetch a compiler, and
# build. So it never gets to the network or to a program, before its stop or
# after it. It ends right there, says why, and its status is NOT_STOPPED.
#
# The names that this rests on are Ruby's, and not ours to change: whatever
# we fetch goes through Net::HTTP, what a build runs through Process.spawn
# (Program, the one place: R7), and the installer of a system package through
# Kernel#system.
#
require 'net/http'

NOT_STOPPED = 99

kind, name = ENV.fetch("STOP_AT").split
event = { "load" => :class, "call" => :call }.fetch(kind)
was = "never reached"

{
  "the network, by Net::HTTP#start" => [Net::HTTP, :start],
  "a program, by Process.spawn"     => [Process.singleton_class, :spawn],
  "a program, by Kernel#system"     => [Kernel, :system],
}.each { |what, (owner, method)|
  owner.prepend(Module.new {
    define_method(method) { |*, **|
      $stdout.flush
      STDERR.puts "STOP_AT \"#{kind} #{name}\" was #{was}: the run came to " \
                  "#{what}, and is ended there"
      exit!(NOT_STOPPED)
    }
  })
}

TracePoint.new(event) { |tp|
  here = kind == "load" ? File.basename(tp.path) : tp.method_id.to_s
  next if here != name
  tp.disable
  was = "reached, and nobody stopped"
  handler = Signal.trap("INT", "DEFAULT")
  Signal.trap("INT", handler)
  handler.call(Signal.list["INT"])
}.enable
