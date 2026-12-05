# Mjolnir

Mjolnir is Electric Fence (EF), the classic guard page memory debugger,
made thread safe and taught to explain what it catches instead of just
crashing.

Electric Fence gives every allocation its own guard page and uses
`mprotect()` to make a freed page permanently inaccessible, so a use
after free should turn into an instant, precise segmentation fault
instead of a silent, hard to reproduce bug. In practice, on a real
multithreaded program, the original tool misses this almost every time,
because its own internal bookkeeping table has no real synchronization.
Two threads calling `malloc()` or `free()` at once can corrupt that
table, and the guard page protection either never gets set, gets set on
the wrong address, or gets clobbered by the other thread.

Mjolnir fixes that locking bug, then goes further: it adds an internal
log of every allocation and free, a classifier that uses that log to
tell apart a clean use after free from a trickier ABA style reuse, and
a signal handler that turns a bare `SIGSEGV` into a readable report
naming the fault address, which thread allocated and freed it, and
which bug type it is.

## What is in this repository

```
Mjolnir/
  src/                  the allocator itself (efence.c, page.c, print.c)
  tests/                eftest.c, tstheap.c (original EF's own tests),
                         UAF_test_harness.c (the concurrent race used to
                         grade this project), sanity_uaf.c (a small,
                         deterministic use after free used to sanity
                         check the report layer itself)
  reports/              benchmark and report generation scripts, and
                         the vendored original EF source used as the
                         "before" baseline (see below)
  SConstruct            build entry point, see "Building" below
```

## The two build modes

Mjolnir builds from a single source tree in two modes, selected on the
command line:

```
scons                 # locking fix only, nothing else. Produces
                       # src/libefence.a and src/libefence.so

scons timestamp=1     # locking fix, PLUS the event log, bug
                       # classifier, and structured report layer.
                       # Produces src/libefence_ts.a and
                       # src/libefence_ts.so
```

Both modes compile the exact same `efence.c`; the only difference is
the `MJOLNIR_TIMESTAMP` preprocessor flag and the output library name.
That is deliberate: it means a comparison between the two modes is a
true apples to apples measurement of what the reporting layer costs or
catches on top of the locking fix alone, not a comparison between two
different code paths.

Build both modes before running anything else:

```
scons
scons timestamp=1
```

This also builds `bin/eftest` and `bin/tstheap` (EF's own original
tests, now linked against whichever mode was built last),
`bin/UAF_test_harness`, and `bin/sanity_uaf`.

## The locking fix

The original `lock()`/`unlock()` in `efence.c` used `getpid()` to
decide whether the calling thread already owned the lock. `getpid()`
returns the same value for every thread in a process, so that check
could never actually tell two threads apart: a second thread calling
`lock()` while a first thread already held it would see
`mutexpid == getpid()` (true for both of them), believe it already
owned the lock, and walk straight into the critical section alongside
the first thread.

The fix is a real `PTHREAD_MUTEX_RECURSIVE` mutex, set up exactly once
via `pthread_once()`. Recursive locking is required, not just a plain
mutex, because `calloc()` calls `malloc()` while holding the lock,
`realloc()` calls `free()` while holding the lock, and
`allocateMoreSlots()` calls both internally. The same thread
legitimately needs to re-enter the critical section without
deadlocking on itself.

A second, smaller bug sat next to it: `malloc()` checked
`allocationList == 0` and called an unguarded `pthread_mutex_init()`
*before* taking any lock at all, which is itself a race the first time
two threads call `malloc()` at once. The fix moves the lock to the very
start of `malloc()`, so only one thread ever runs `initialize()`.

## The slot allocator, 2-level per-thread log, classifier, and report layer

All of this lives behind `#ifdef MJOLNIR_TIMESTAMP` in `efence.c` and is
only present in the `timestamp=1` build.

**128-byte slot allocator with virtual page aliasing.** Requests up to 1024 bytes
(8 slots) are served from 128-byte slots, 32 per 4 KB page. Each live block gets
its own private virtual mapping (`mmap MAP_SHARED`) of a physical page in a `memfd`.
When freed, only that block's private virtual mapping is marked `PROT_NONE`, so
concurrent neighbour slots continue operating while stale accesses to the freed
slot fault immediately on the exact instruction.

**Inline assembly PC capture.** Program counter capture uses inline assembly
to read the instruction pointer directly without call overhead:
```c
lea (%%rip), %rax   ; Loads the address of the current instruction into RAX
```

**2-level per-thread event log.** Events are stored in a two-level hash map:
- **Level 1 (threadMap):** Keyed by thread ID (`pthread_t`), mapping to each thread's `ThreadLog`.
- **Level 2 (ThreadLog.pageMap):** Keyed by `pageKey`, mapping to that thread's `PageLog`.
- **Capacity:** Each `PageLog` holds a circular buffer of `MJ_LOG_CAP = 1024` entries,
  sized at least 10 times the expected fill capacity (~32-64 entries per page) so
  history is preserved without wrapping during benchmarks.

**Coordinated rdtsc ordering across threads.** Multi-core systems can experience
cycle counter skew or non-logical observation order across threads. Mjolnir
coordinates event timestamps by coupling physical CPU cycle counts (`rdtsc`) with
a globally coordinated atomic monotonic sequence clock (`atomic_fetch_add` with
sequentially consistent memory order). Cross-thread replays merge events by this
coordinated sequence number, guaranteeing strict causal total ordering across threads.

**Classifier.** When a fault occurs, `EvLog_Collect` aggregates and orders
all events for that page/slot across all threads. The classifier replays the causal
history: if a subsequent allocation occurred after the free for that slot, it is
classified as **Type 2 (reuse / ambiguous)**; otherwise, it is a clean
**Type 1 use-after-free**.

**Report layer.** `sigsegvHandler()` is installed with `sigaction()` and `SA_SIGINFO`.
On a fault, it:
1. Re-opens internal allocator metadata tables under `EF_Lock`.
2. Inspects the fault context (`ucontext_t`), capturing the faulting PC and access type (read/write).
3. Replays the coordinated 2-level per-thread event log for the faulting address.
4. Resolves symbols and file:line via `dladdr` and `addr2line`.
5. Prints a structured report with thread IDs, allocation site, free site, time deltas,
   and bug classification, then exits with code 139.

## Relevant Links and Documentation

- **HWASanIO: Detecting C/C++ Intra-object Overflows with Memory Shading**:  
  [ACM DOI: 10.1145/3589250.3596139](https://dl.acm.org/doi/pdf/10.1145/3589250.3596139)  
  Research on hardware-assisted memory shading for fine-grained intra-object bounds checking,
  contrasting with page-level permission and aliasing schemes.

- **Bruce Perens on Understanding Ownership and Electric Fence**:  
  [LinkedIn Post: Understanding Ownership Share](https://www.linkedin.com/posts/bruce-perens_understanding-ownership-share-7401705770792505345-_cv2/)  
  The creator of Electric Fence discusses memory ownership, safety models, and the
  architectural origins of guard-page debuggers.

- **Detailed Papers Guide**:  
  See [docs/papers/README.md](docs/papers/README.md) for annotations on ASan, Oscar, TSan, Cling, FreeGuard, DangSan, FreeSentry, and HWASanIO.

- **Walkthrough of Changes**:  
  See [docs/CHANGES_EXPLAINED.md](docs/CHANGES_EXPLAINED.md) for an overview of all architecture updates.

## Running the tests

```
# Original EF's own tests, now running against the fixed lock:
EF_PROTECT_FREE=1 LD_PRELOAD=./src/libefence_ts.so ./bin/eftest
EF_PROTECT_FREE=1 LD_PRELOAD=./src/libefence_ts.so ./bin/tstheap

# A small, deterministic use after free, to confirm the report layer
# and classifier themselves are working correctly:
./reports/run_sanity_check.sh
```

`UAF_test_harness` is built as a plain binary against the normal system
allocator, *not* linked against either `libefence`. Electric Fence (in
any of its forms) is injected into it at runtime with `LD_PRELOAD`, so
the exact same harness binary can be run against plain glibc, the
original unmodified EF, and both Mjolnir build modes without ever being
rebuilt:

```
EF_PROTECT_FREE=1 LD_PRELOAD=./src/libefence.so    ./bin/UAF_test_harness   # locking fix only
EF_PROTECT_FREE=1 LD_PRELOAD=./src/libefence_ts.so ./bin/UAF_test_harness   # full report layer
```

## Generating the before/after report

```
./reports/run_benchmark.sh [N]      # N defaults to 20
```

This builds both Mjolnir modes, compiles the original, unmodified
Electric Fence fresh from the vendored source under
`reports/original_efence_src/` (so the "before" baseline is always
built by the same compiler, on the same machine, as everything else),
and runs `UAF_test_harness` N times against four allocators: plain
glibc, original EF, Mjolnir with the locking fix only, and Mjolnir with
the full report layer. Every run's full output is saved under
`reports/out/logs/`, and `reports/out/REPORT.md` is a generated,
readable summary: a catch rate table, a plain-language read of what
each row actually shows (including the important caveat that a bare
crash from glibc or original EF carries no information about *what*
was caught, while every Mjolnir-timestamp catch comes with a verified,
attributed report), and a table of every structured report the full
build produced, with its Type 1 / Type 2 classification.

### A note on `EF_PROTECT_FREE` and `vm.max_map_count`

Every run above sets `EF_PROTECT_FREE=1`. This is required for Electric
Fence, in any of its forms here, to retire a freed page forever rather
than silently reuse it for the next allocation. Without it, the exact
window this project is about can close before anything ever touches
it. The cost is that every allocation made while `EF_PROTECT_FREE=1` is
in effect becomes a permanent, unrecoverable mapping for the rest of
the process's life, and the kernel caps how many mappings a process may
hold (`vm.max_map_count`, usually 65530). `UAF_test_harness.c`'s
constants are sized to stay well under that ceiling across a full run.
If you raise them, check `cat /proc/sys/vm/max_map_count` first. Going
over it does not look like a missed race, it looks like EF aborting
with `Internal error in allocator`, which is a failed `mprotect()`, an
entirely different and unrelated problem.

### Why Type 2 (ABA reuse) rarely shows up in this report

The classifier can identify a Type 2 ABA style reuse whenever the
event log shows a later allocation after the most recent free for the
same address. But `EF_PROTECT_FREE=1`, which is required for Type 1 detection
in the first place, also means a freed address is *never* handed back
out again, so a genuine Type 2 case essentially cannot occur under the
exact settings this benchmark uses. The classifier's Type 2 branch is
exercised directly in code (see `classifyBug()` in `src/efence.c`) and
is logically straightforward (an allocation event after the most
recent free event for the same address, before the next free), but
demonstrating it live would require either turning `EF_PROTECT_FREE`
off for part of a run (at which point a hit would be incidental,
landing in the new allocation's own dead page rather than a guaranteed
guard page fault) or constructing a direct unit test against
`classifyBug()` with a synthetic event sequence.

## Known limitations

- The harness's deliberate race is a narrow, probabilistic timing
  window (an unprotected load, then a dereference, a handful of
  instructions apart). The catch rate in any given sweep depends on
  core count and scheduler noise on the machine it runs on. Rerun
  `run_benchmark.sh` with a larger N for a tighter estimate, and expect
  it to vary between machines.
- A bare crash from plain glibc or the original, unmodified EF carries
  no information about what was actually hit. The benchmark counts any
  exit code 139 as "caught" for those two rows for a fair numeric
  comparison, but only Mjolnir's timestamp build verifies the fault
  landed in a tracked allocation and prints what it was.
- Type 2 (ABA reuse) classification is implemented and logically
  sound, but is not expected to appear in a live run under
  `EF_PROTECT_FREE=1`, for the reason above.
- Standard allocation entry points `malloc`, `calloc`, `realloc`, `memalign`,
  `posix_memalign`, `aligned_alloc`, and `valloc` are intercepted. `EF_FREE_WIPES=1` wipes
  freed slot memory before revoking virtual alias permissions, so wiping
  works cleanly without triggering false self-faults.

## Testing and verification

- Unit test for slots: `bin/slot_test` (run with `LD_PRELOAD=./src/libefence_ts.so ./bin/slot_test`).
- Heap verification: `bin/tstheap` (original EF test suite).
- Overrun testing: `EF_DISABLE_SLOTS=1 LD_PRELOAD=./src/libefence_ts.so ./bin/eftest`.
- Structured report & classifier verification: `./reports/run_sanity_check.sh`.
- Concurrent race benchmark: `./reports/run_benchmark.sh [N]`.
- Concurrent lazy list benchmark: `EF_PROTECT_FREE=1 LD_PRELOAD=./src/libefence_ts.so ./bin/lazylist_test 16 2000`.

## Strengths and Weaknesses Against Other Tools

### Strengths of Mjolnir
1. Zero recompilation needed. You do not need access to the source code or build system. You can drop Mjolnir into any precompiled binary or release build using `LD_PRELOAD`. Competing tools like ASan and TSan require full source code and custom compiler flags.
2. Native execution speed on memory operations. Mjolnir does not add any extra instructions to application code. Loops and calculations run at full hardware speed with zero delay. Compilers like ASan slow down code by about two times, and TSan slows down code by five to fifteen times.
3. Full protection across third party libraries and assembly. Mjolnir relies on the CPU memory management unit. If an uninstrumented shared library or raw assembly routine touches freed memory, the hardware triggers a fault immediately.
4. Zero false positives. Mjolnir only reports an issue when an instruction hits a real page fault on an invalid address. Tools like TSan often report harmless data races on intentional lock-free reads.

### Weaknesses and Trade-offs
1. Memory mapping limits. Under full protection, each small block uses a virtual page alias. Linux sets a system limit on process mappings, usually around 65000 mappings. Large programs allocating millions of objects need slot recycling enabled.
2. Lower catch rate on narrow concurrent races. Operating system kernel page table updates take a few microseconds. In multithreaded races where another thread reads a pointer in less than a nanosecond right as it is being freed, Mjolnir has a lower catch rate compared to compiler tools that update user shadow memory directly.

## Work Done and Contributions

### What was originally present
- The original Electric Fence codebase written by Bruce Perens.
- A basic page allocation system that placed one 4096 byte guard page after every allocation.
- An unsynchronized lock mechanism using `getpid()` that completely failed under real multithreading.

### What was added and improved by me
- Replaced the broken `getpid()` locking logic with a true recursive pthread mutex, allowing safe concurrent memory allocation across threads.
- Built a 128-byte slot allocator using virtual page aliasing through `memfd_create` and `MAP_SHARED`, letting small allocations up to 1024 bytes get private guard page protection without wasting full pages.
- Implemented a 2-level per-thread hashmap event log that tracks memory events per thread and per page with pre-allocated 1024 entry circular buffers.
- Added a globally coordinated sequence clock that links atomic sequence ordering with `rdtsc` cycle counts, ensuring true causal event ordering across different CPU cores.
- Implemented fast inline assembly using `lea (%%rip), %rax` to capture program counters directly.
- Created a structured signal handler for `SIGSEGV` that parses `ucontext_t`, resolves symbol names and line numbers with `dladdr`, prints the allocating and freeing thread IDs, and classifies the bug as clean Type 1 use-after-free or Type 2 slot reuse.
- Created automated test harnesses and benchmarks, including deterministic use-after-free verification, slot allocator unit checks, and concurrent lazy list testing.

## Credits and Acknowledgements

### Project Mentor
Special thanks and highest credits to Ajay Singh sir, who served as my project mentor throughout the whole semester. His guidance, advice on concurrency testing, and direction shaped the architecture and evaluation of Mjolnir.

### Concurrent Lazy List Implementation
The concurrent lazy linked list test harness in `tests/lazylist_test.c` is based on the algorithm by S. Heller, M. Herlihy, V. Luchangco, M. Moir, W.N. Scherer III, and N. Shavit from the paper "A Lazy Concurrent List-Based Set Algorithm" (OPODIS 2005). 

Implementation code and lock patterns are referenced and adapted from:
- Vincent Gramoli's Synchrobench: https://github.com/gramoli/synchrobench/blob/master/c-cpp/src/linkedlists/lazy-list/linkedlist-lock.h
- Ajay Singh sir's pop_setbench repository: https://gitlab.com/aajayssingh/pop_setbench/-/blob/master/ds/herlihy_lazylist/lazylist_impl.h?ref_type=heads

### Original Electric Fence
Credits to Bruce Perens and Alexander von Gluck IV for the foundational Electric Fence codebase.

