# SPDX-License-Identifier: BSD-2-Clause
#
# A process that runs one program, as the package manager does, for the
# tests that send it a signal (test_program.rb): it is told, and what is
# looked at is what becomes of the program. It sends no signal itself.
#
# usage: worker.rb <directory> <handlers> <grace> <log or "-"> <command>
#
# It holds the lock "build" of the directory for as long as it runs it, and
# ends in 20 seconds whatever happens to the program.
#
# In the directory, where the command runs, it writes "said", all that it
# prints, and "after": how much the program had written in "beat" when it
# was over for us, and how much a little later. The two are the same if
# nothing of it was left: one that lives writes every 0.02 seconds, so five
# lines would have come.
#
require_relative '../../program'

dir, handlers, grace, log, command = ARGV
Dir.chdir(dir)

Thread.new { sleep 20; exit!(9) }

Program.send(:remove_const, :GRACE)
Program.const_set(:GRACE, Float(grace))

$stdout.reopen("said", "a")
$stderr.reopen($stdout)
$stdout.sync = $stderr.sync = true

%w[INT TERM HUP QUIT].each { |sig|
  case handlers
  when "ours"                       # as Package#install_held has them
    Signal.trap(sig) { puts "handler: #{sig}"; exit 1 }
  when "none"                       # said, since a shell ignores INT for a &
    Signal.trap(sig, "DEFAULT")
  when "ignored"
    Signal.trap(sig, "IGNORE")
  end
}

def written
  return File.size("beat")
rescue Errno::ENOENT
  return 0
end

begin
  argv = ["sh", "-c", command]
  ok = Lock.held(dir, "build") {
    next Program.run(argv, input: File::NULL) if log == "-"
    File.open(log, "wb") { |f|
      Program.run(argv, out: f, input: File::NULL)
    }
  }
  puts "ended: #{ok.inspect}"
ensure
  first = written
  sleep 0.1
  File.write("after", "#{first} #{written}\n")
end
