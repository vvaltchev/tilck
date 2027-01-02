# Handoff: the storage-stack session, as of 2026-12-29

For a new session that has to pick this work up without the conversation.
Read it first, then the two documents it points to. Written by the architect
session (Claude Fable 5.2) before a reboot of the owner's machine.

## Where everything is

- `docs/plans/ROADMAP.md`: one page with the whole direction of the
  project, each area pointing to its plan file. `CLAUDE.md` says to read
  it before proposing a design. `docs/plans/multi-kernel.md`: the draft of
  the owner's idea for more than one CPU (one instance of the OS per CPU,
  never SMP).
- Branch `exp-work`, pushed and clean. The last entries of the plan's log
  say which head the three kernel CI workflows last ran on, and how they
  ended.
- `master` was fast-forwarded to `exp-work` twice, by the owner's decision:
  on 2026-12-23 at `0661de8c0`, on 2026-12-24 at `c0f3e4b94`, after the
  three kernel workflows passed on that head, and on 2026-12-28 at
  `a356ea707`, after all ten workflows (the kernel ones, the package
  manager and the six toolchain ones) passed on `e32068ae3`, its parent.
  On 2026-12-29 at `0f28c7fc6`, with P2, after the four workflows that
  build no toolchain passed on that commit. Later that day at
  `a6525b3d5`, with seven local defects fixed, and at `40a085530`, with
  four more and two small costs. The last time was on 2026-12-30 at
  `0ed5a4754`, with six more. Each time after the three kernel workflows
  passed on that commit. `exp-work` is the
  owner's name for the unstable branch: the work goes on there, and is merged
  again when he says so. His condition for a merge: every CI workflow
  green on the head to merge, and the review's HTML up to date.
- `docs/plans/storage-stack-review.html` (draft 44): the owner's document.
  Findings, proposals P1 to P12, open defects, roadmap, open questions.
  Short versions first, details folded; section 10 is a guided tour of the
  code that changed, as side-by-side diffs.
- `docs/plans/io-cursor-plan.md`: the working plan and log. Every decision,
  every commit, every CI run, and the rules of the work. The most complete
  record.
- `docs/plans/memory-management-todo.md`: the owner's informal notes on the
  allocator and on memory commitment.
- `docs/plans/TODO.md`: work that the owner decided to do later, each entry
  with what it takes to pick it up.
- `docs/plans/shared-open-file.md`: P2's design and the log of that work.
- `docs/plans/preemption-disabled-study.html`, `lock-ranking.html`,
  `sleeping-locks-review.html` and `irq-locks.html`: the work on the locks
  (`preempt_lock`, the order of all the locks, `irq_lock`), which began on
  2026-12-29 and has a session of its own.
- The defects that are left for later are issues in the owner's private
  repository `vvaltchev/tilck_issues` (his rule since 2026-12-29: a true
  bug, even a harmless one, is filed there). The review has the number of
  the issue next to each open defect. On the same day the owner asked for a
  trial of GitHub's projects and milestones there, for all the planned work.
  It's a trial: the documents of this directory stay the source.
- `scripts/dev/claude/doc_hashes check|remap <files>`: keeps the commit
  hashes those documents cite in step with a rewritten history.
- Four extra worktrees next to this checkout, for agents working in
  parallel: `../tilck2` to `../tilck5` (branches `exp-wt2` to `exp-wt5`),
  each with a symlink to this checkout's toolchain; five worktrees in all
  is the owner's limit. Reset a branch to `exp-work` before giving its
  worktree to an agent. The branches are local only: never push them.

## How the work is run (the owner's rules)

- The session is the architect: design discussion with the owner, one topic
  at a time, each settled before the next. All implementation, and routine
  operations such as dispatching CI and reading its logs, go to Opus agents
  (latest Opus, effort xhigh). The architect reviews every commit, runs its
  own checks, keeps the documents current.
- Order of a round: agent works in a worktree; the architect reviews the
  commits one by one; picks them onto `exp-work`; runs CI's own
  configurations locally (at least `gcc_fast_rel` and `minimal` with CI's
  flags from `.github/workflows/ci-i386.yml`, and the unit tests several
  times as separate processes), and always the interactive tests, on the
  build of CI's `interactive` job (the owner's rule since 2026-12-23,
  after a push went red on `vim1` and `vim2`); pushes; has an agent dispatch the three
  kernel workflows (`ci-i386.yml`, `ci-riscv64.yml`, `ci-x86_64.yml`, never
  the toolchain ones; they must be dispatched by hand on `exp-*` branches)
  and diagnose failures.
- A fix goes into the commit that introduced the problem, by a
  non-interactive rebase, and the branch is force-pushed: allowed on
  `exp-work` until it is merged. Since the last merge of 2026-12-30 that
  means the commits after `0ed5a4754` only (the architect's reading: what is on
  `master` is not rewritten). A defect older than the branch gets its own
  commit. After a rewrite: `doc_hashes remap`.
- Each defect is reproduced first by a test that fails without its fix; one
  commit per defect, with its test.
- Do the task as asked and nothing beside it: an adjacent problem is said
  in one line, and the owner decides. No build, test run or CI dispatch the
  task does not need without saying its cost first.
- Tilck's behaviour needs a design reason to differ from Linux's; without
  one the difference is a bug. Where a difference stays within what a
  program may rely on, the deterministic choice wins (FIFO order for the
  writers of a pipe, as for the mutexes).
- Design: minimal abstractions, obviously correct, fail upfront or not at
  all, no temporary heap allocation in the middle of a system call, not a
  re-implementation of Linux or FreeBSD, original names and code.
- `printk()` is the last resort for debugging: always synchronous, never
  waits, never deferred to another task, allocates nothing, parses no escape
  sequences.
- Preemption windows are prevented in the design and the review: every new
  flag, bit or lock comes with its invariant and an assertion wherever it is
  set or cleared, and a stress run on a build where kernel code is preempted.
- Writing for the owner: short paragraphs, the conclusion first, tables for
  comparisons; the review document reads like a textbook, not a log.

## What is done

- P1, the I/O cursor: one copy between a caller and a filesystem, the
  upfront walk, 64 KB per call, the bounce buffer removed.
- The terminal rework that P1 needed (draw units, a raw `printk()`,
  `tty_printk()`), and `printk()`'s drawing bit held only with preemption
  disabled.
- Pipes: the write rules of Linux and POSIX, the FIFO line of writers (kept
  by the owner's decision; non-blocking writers skip it, to revisit when
  tuning for real time), readiness as on Linux.
- Mapped ramfs files (D-29 to D-32); ten local defects (D-24 to D-26, D-35
  to D-40, D-42), D-25 having become "trailing slashes as on Linux in every
  operation"; the race in `wth_run()` (D-50).
- The round of fourteen local defects (D-43 to D-57 without D-50), by four
  agents in parallel: thirteen fixed, D-48 in its first half only, and two
  met on the way (D-58, D-59). The common rules given to those agents are
  in the plan's log; the form worked and can be reused.
- Build and CI: the workflows pass `KRN_TIMER_HZ=500` (they ran at 250 Hz
  since July under a misnamed flag); stale config templates removed;
  `cmake_run -DRELEASE=1` works as documented.
- Three of the defects found in that round, picked by the owner: D-76 (a
  task that stops itself), D-69 (a failed fork and its parent), D-63 (a
  script's file left locked).
- D-77 (the ACPI worker threads never ran), after the owner answered Q16
  with option A: one commit that creates the init worker first and makes
  the self-enqueue check of `wth_enqueue_on()` only when the enqueue fails.
  Tested by its selftests only: see `docs/plans/TODO.md`.
- D-91, found by CI on 2026-12-23 and fixed the same day: a page's
  ref-count was changed with a plain `++` while `execve()` and `mmap()` map
  pages with preemption enabled, so updates were lost and a page of the RAM
  disk was freed while in use. The counts are atomics now. The way it was
  proven (a stress of shell loops, an audit of the counts) is in the commit
  message and can be reused for the next race of this kind.
- The round of 2026-12-23 on the local defects: four Opus agents, one per
  worktree, 54 commits (`3b0e370e3`..`189ab81dd`), 51 defects fixed: 25
  of the 26 local ones, D-19 and D-78 after the owner's answers to Q13
  and Q15, and 24 of the 43 that the agents met on the way (D-96 to
  D-138). Six were kernel panics that a program could cause. What it
  decided or changed beside the fixes is in the plan's log and in the
  review's list of fixed defects.
- A way to run one command per boot, given on the kernel's command line
  (i386): `scripts/dev/claude/vmrun`, and a section of `CLAUDE.md`. Use it
  for probes and for repeating a test; about 0.3 s per run.
- On 2026-12-24: D-81 (`1ca835f2b`), the stop of a task redone as in the
  classic UNIX kernels, by the architect at the owner's request ("you
  yourself implement [it] as it's tricky"); D-136 (`37956e07e`) and D-137
  (`ba9241999`), the two panics with a process that has no controlling
  terminal, by two agents.
- The rounds of 2026-12-24 to 2026-12-29: the shared page tables of a
  fork() on i386, the direct boot on every architecture, the input of the
  terminal and job control as on Linux, the package manager's rebuilds, the
  containers of CI, and the local defects up to D-200. The plan's log and
  section 8 of the review have the details.
- P2, the shared open file, on 2026-12-29: `docs/plans/shared-open-file.md`.
  `dup()` and `fork()` share one handle with a count of its references, so
  the position and the status flags are of the open file. A system call and
  a mapping have a reference too, and a mutex in the handle protects the
  position. It closed D-1, D-83, D-157, D-180, D-181 and D-209.
- 209 defects found, 197 fixed, 2 not defects (D-66, D-107), 10 open. The
  last four on 2027-01-01: D-41 and D-86 (`1edcddf64`: a program keeps the
  open file that it was loaded from), D-8 (`10b34c82b`) and D-33
  (`cd0ec8529`), with three more that have no number in the review
  (`25b2bd11e`, `7290d4e15`, `d5707f544`).

## What is waiting for the owner

1. The 10 open defects (review, section 8). Five are local and need no
   decision (D-188, and D-205 to D-208). Four wait for a proposal (D-125,
   D-149, D-163, D-198). One waits for an answer:
   D-155 (how a ramfs directory numbers its positions; the architect
   recommends a 64-bit number for each entry). D-21 and D-48 were fixed on
   2026-12-30, at the owner's request, by the session of the preempt lock
   (`29e97ed5b`, `72bc4d537`, `1ce3312cc`, `9804f816b`): Q14 is closed for
   now, see the review.
2. The design discussion: the part of P10 that needs nothing else is next,
   then P3 onward; P11 (memory commitment) after the I/O and filesystem
   work. P4 (the locking model) has a "to be revised" note: the owner likes
   a lock per inode, does not like his per-mount model, wants the cost of
   fine-grained locking evaluated, and expects a smarter proposal.
3. Two proposals that he postponed on 2026-12-29, not rejected:
   `docs/plans/sigstop.html` (four questions) and
   `docs/plans/syscall-restart.html` (six).

What he decided, and that a new session should know:

- The `lock` prefix of the atomics stays for now, +6.0% on a fork(). More
  than one CPU will mean one kernel for each CPU, never SMP: the way out is
  two kinds of atomics, an entry of `TODO.md`.
- The architecture tiers, in `ROADMAP.md`: aarch64 and x86_64 first, riscv64
  and i386 second for now. The LicheeRV Nano is second tier: the defects
  that concern only it are not chased.
- `ci-tc-*` pass `--boot loader`. `build_toolchain --system-tests` takes the
  default, so on riscv64 it does not boot the U-Boot that it builds.
- The clusters of the RAM disk are whole pages (D-131).
- User threads are coming soon: every design must hold for threads that
  share descriptors, mappings and signals.

## Known gaps

- No CI workflow runs the clang build generators, and they do not configure
  locally (the toolchain reports host packages that need a rebuild): the
  new code was never compiled with clang's stricter warnings.
- x86_64: `get_page_state()` is `NOT_IMPLEMENTED()`; the cursor was never
  run there. CI only builds that port.
- The scheduler unit tests depend on test order (they fail when shuffled or
  repeated in one process); older than this work.
- The two coverage jobs of CI still run at 250 Hz.
- The test `fmmap18` (a fork with `/dev/fb0` mapped) skips itself under the
  runner and in CI, whose QEMU has no video card; it was run by hand.
- Nothing automated boots riscv64 with more than 4 GB (D-59's fix).
- The path of a real ACPI event (interrupt, method, event enabled again)
  was not run with D-77's commit, and no test raises one:
  `docs/plans/TODO.md`.
- A script started by its `#!` line takes 32 arguments at most
  (`USERAPP_MAX_ARGS_COUNT`): a documented limit, and a difference from
  Linux.
