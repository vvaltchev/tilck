# Handoff: the storage-stack session, as of 2026-12-23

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
  manager and the six toolchain ones) passed on `e32068ae3`, its parent. `exp-work` is the owner's
  name for the unstable branch: the work goes on there, and is merged
  again when he says so. His condition for a merge: every CI workflow
  green on the head to merge, and the review's HTML up to date.
- `docs/plans/storage-stack-review.html` (draft 42): the owner's document.
  Findings, proposals P1 to P12, open defects, roadmap, open questions.
  Short versions first, details folded; section 10 is a guided tour of the
  code that changed, as side-by-side diffs.
- `docs/plans/io-cursor-plan.md`: the working plan and log. Every decision,
  every commit, every CI run, and the rules of the work. The most complete
  record.
- `docs/plans/memory-management-todo.md`: the owner's informal notes on the
  allocator and on memory commitment.
- `docs/plans/TODO.md`: work that the owner decided to do later, each entry
  with what it takes to pick it up. One entry so far: an end-to-end test of
  ACPI events.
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
  `exp-work` until it is merged. Since the merge of 2026-12-28 that means
  the commits after `a356ea707` only (the architect's reading: what is on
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
- 143 defects found, 111 fixed, 2 not defects (D-66, D-107), 30 open.

## What is waiting for the owner

1. Nothing asked is unanswered. Q18 (the `lock` prefix of the atomics)
   was decided on 2026-12-23: the prefix stays, +6.0% on fork accepted for
   now; the way out is two kinds of atomics, an entry of `TODO.md`. The
   owner's statement behind it: more than one CPU will mean one kernel per
   CPU (an RT multi-kernel), never SMP; it is in the review's constraints.
   Under it, F-C1 and F-C6 were re-read (draft 28) and
   `realtime-roadmap.md` corrected. P4 (the locking model) carries a "to
   be revised" note: the owner likes a lock per inode, does not like his
   per-mount model, wants the cost of fine-grained locking evaluated, and
   expects a smarter proposal; on one CPU a bounded section with
   preemption off is a correct and cheaper lock for what never sleeps.
2. The 38 open defects (review, section 8). Twenty-four are local and
   need no decision (D-174 to D-197): see item 9. Eleven wait for a
   proposal (D-1, D-87: P2; D-8, D-41, D-83, D-86, D-149: the inode, P3
   and P10; D-157: P4; D-163: P10; D-33: P11; D-125: P5). Three wait for
   the owner (D-21, D-48: Q14, to decide with P3 and P4; D-155: how a
   ramfs directory numbers its positions).
3. P12's first step (Q17) is done, on 2026-12-24: `c8a2df2df` and
   `696387bb5`, the per-frame array in generic code, 8 bytes per frame with
   the count and the kind of owner, and a debug check on who gives a
   frame back. The other fields come with their first users (P5 first).
4. The design discussion, next topic P2 (the shared open-file object), then
   P3 onward; P11 (memory commitment) after the I/O and filesystem work.
5. A fork() that shares the page tables, on i386: done on 2026-12-24
   (`5aa2991f2`..`18cef68f8`, five commits by an agent, reviewed and picked).
   The description and the measurements are in the review (P12) and in
   `memory-management-todo.md`. Two entries of `TODO.md` come from it: the
   same on riscv64, and a fork() that reserves upfront the memory that its
   copies need (the owner's answer on the new failure points). Two defects
   found on the way are open: D-146 and D-147.
6. Direct boot (`-kernel` and `-append` on every architecture, runners with
   two boot modes): done on 2026-12-24, `4f078467e`..`53100c964`, nine commits by an
   agent, one per step of `direct-boot.md` (its section 13 has what was
   done and the numbers), plus `ed44a6ef6` (the text of `CLAUDE.md`).
   `boot-protocols.html` is the picture for the owner. Waiting for the
   owner: the default test mode passes `-noacpi` (the old runner's line);
   the licheerv-nano board's entry constant changed without a run on the
   board. Decided by the owner on 2026-12-24: the toolchain workflows
   (`ci-tc-*`) pass `--boot loader`, as they build the bootloaders; done,
   not run (those workflows are never dispatched from here).
   `build_toolchain --system-tests` still takes the default, so on riscv64
   it does not boot the U-Boot that it builds.
7. The architecture tiers the owner set on 2026-12-24 are in `ROADMAP.md`:
   aarch64 and x86_64 first, riscv64 and i386 second for now.
8. The round on the 24 local defects (2026-12-24, at the owner's request):
   23 fixed, one commit each, `4a952186f`..`b2a839d77`, by four
   Opus agents and the architect (D-130, in the scheduler). The agents met
   24 more defects, and the first CI run two (D-148 to D-173).
9. The second round of 2026-12-24, at the owner's request ("spawn opus
   agents to work on all the new defects"): 23 fixed in 25 commits,
   `bc1ed1f30`..`0519871a6`, by four Opus agents: 22 of the 23 local
   ones and D-131. The owner decided D-131 on 2026-12-24: the `-F` goes
   away from the build, and the configure step refuses a
   `FATPART_CLUSTER_SIZE` that is not a multiple of 8, because a cluster
   of the ramdisk must be whole pages for mmap; Tilck's FAT code follows
   the specification and does not change. His idea of small clusters laid
   out in runs of a page is in `TODO.md`, discarded for now. Not fixed:
   D-155 (a ramfs directory position after a removal), which waits for
   the owner: a number per entry (the agent's prototype is
   `d155-option-a.patch` in its scratchpad; the architect recommends it
   with a 64-bit number), keeping the removed entries, or leaving it.
   Also waiting for the owner, as possible objections: the default of
   `run_all_tests -t` became `any` (D-154); with 32-bit UEFI and more than
   896 MB the runtime services are not used (D-160); the type column of
   the memory map is two characters wide (D-162). The agents met 24 more
   defects, D-174 to D-197, all local. By the owner's rule they come
   before P2. The ones to do first: D-174 (on i386 a raw clone() call
   stops the kernel) and D-177 (on i386 a write to a ramfs file at 4 GB
   lands at its start). D-190, D-191 and D-195 are in the signal code and
   are the architect's.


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
- Tilck's `execve()` takes 32 arguments (`USERAPP_MAX_ARGS_COUNT`): a
  documented limit, and a difference from Linux that a long command line
  can hit.
