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
kind, name = ENV.fetch("STOP_AT").split
event = { "load" => :class, "call" => :call }.fetch(kind)

TracePoint.new(event) { |tp|
  here = kind == "load" ? File.basename(tp.path) : tp.method_id.to_s
  next if here != name
  tp.disable
  handler = Signal.trap("INT", "DEFAULT")
  Signal.trap("INT", handler)
  handler.call(Signal.list["INT"])
}.enable
