# Handoff: the storage-stack session, as of 2026-12-22

For a new session that has to pick this work up without the conversation.
Read it first, then the two documents it points to. Written by the architect
session (Claude Fable 5.2) before a reboot of the owner's machine.

## Where everything is

- Branch `exp-work`, pushed, clean, at `f65446da7`. The three kernel CI
  workflows are green on that head (runs 51231687724, 51231691355,
  51231695033).
- `docs/plans/storage-stack-review.html` (draft 19): the owner's document.
  Findings, proposals P1 to P11, open defects, roadmap, open questions.
  Short versions first, details folded; section 10 is a guided tour of the
  code that changed, as side-by-side diffs.
- `docs/plans/io-cursor-plan.md`: the working plan and log. Every decision,
  every commit, every CI run, and the rules of the work. The most complete
  record.
- `docs/plans/memory-management-todo.md`: the owner's informal notes on the
  allocator and on memory commitment.
- `scripts/dev/claude/doc_hashes check|remap <files>`: keeps the commit
  hashes those documents cite in step with a rewritten history.
- Two extra worktrees next to this checkout, for agents working in
  parallel: `../tilck2` (branch `exp-wt2`) and `../tilck3` (`exp-wt3`), each
  with a symlink to this checkout's toolchain. Both are clean; reset their
  branch to `exp-work` before giving one to an agent. Their branches are
  local only: never push them.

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
  times as separate processes); pushes; has an agent dispatch the three
  kernel workflows (`ci-i386.yml`, `ci-riscv64.yml`, `ci-x86_64.yml`, never
  the toolchain ones; they must be dispatched by hand on `exp-*` branches)
  and diagnose failures.
- A fix goes into the commit that introduced the problem, by a
  non-interactive rebase, and the branch is force-pushed: allowed on
  `exp-work` until it is merged. A defect older than the branch gets its own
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
- Build and CI: the workflows pass `KRN_TIMER_HZ=500` (they ran at 250 Hz
  since July under a misnamed flag); stale config templates removed;
  `cmake_run -DRELEASE=1` works as documented.
- 57 defects found, 37 fixed, 20 open.

## What is waiting for the owner

1. The `interactive` CI job is flaky, for two reasons on master, both
   diagnosed and reproduced (details in the plan, under the CI run at
   `21c9fa24d`). Three fixes were proposed and not made:
   - `tui_term_setup()` (`userapps/common/tui_layout.c`) saves the terminal
     settings only the first time it is called (a tested 9-line patch; dp
     calls it again after the tracer returns and saves its own raw mode);
   - the `dp` and `tracing` interactive tests wait for the shell prompt
     after their final `q` (they type the next command while dp exits, and
     dp's `tcsetattr(TCSAFLUSH)` discards it);
   - `tests/runners/run_interactive_test` prints the last four screens when
     a test fails (a 20-line patch).
2. Fourteen local defects that need no decision: D-43 to D-57 without
   D-50. D-46 leaves two directory entries with one name; D-56 can leave a
   task stopped after `SIGCONT`.
3. The design discussion, next topic P2 (the shared open-file object), then
   P3 onward; P11 (memory commitment) after the I/O and filesystem work.
   Open questions Q13 (D-19) and Q14 (D-21).

## Known gaps

- No CI workflow runs the clang build generators, and they do not configure
  locally (the toolchain reports host packages that need a rebuild): the
  new code was never compiled with clang's stricter warnings.
- x86_64: `get_page_state()` is `NOT_IMPLEMENTED()`; the cursor was never
  run there. CI only builds that port.
- The scheduler unit tests depend on test order (they fail when shuffled or
  repeated in one process); older than this work.
- The two coverage jobs of CI still run at 250 Hz.
