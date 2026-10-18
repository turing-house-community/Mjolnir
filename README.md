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
`allocateMoreSlots()` calls both internally — the same thread
legitimately needs to re-enter the critical section without
deadlocking on itself.

A second, smaller bug sat next to it: `malloc()` checked
`allocationList == 0` and called an unguarded `pthread_mutex_init()`
*before* taking any lock at all, which is itself a race the first time
two threads call `malloc()` at once. The fix moves the lock to the very
start of `malloc()`, so only one thread ever runs `initialize()`.

## The timestamp event log, classifier, and report layer

All of this lives behind `#ifdef MJOLNIR_TIMESTAMP` in `efence.c` and is
only present in the `timestamp=1` build.

**Event log.** Every allocation and free appends one entry
`{address, size, type, thread_id, seq}` to a fixed-size array, using
`atomic_fetch_add()` on a global sequence counter so entries are
totally ordered across threads even without holding EF's own lock at
log time.

**Classifier.** When a guard page is hit, `classifyBug()` walks the log
for that exact address and finds the most recent free. If a later
allocation exists after that free, the address was handed back out
before the stale access happened — **Type 2, ABA style reuse**. If not,
it is a **Type 1, clean use after free**: accessed after being freed,
but never reused.

**Report layer.** `sigsegvHandler()` is installed with `sigaction()`
and `SA_SIGINFO` at the end of EF's own `initialize()`. On a fault, it:

1. Re-opens `allocationList` (EF keeps its own bookkeeping table
   access-denied except while actively mutating it under the lock; the
   handler runs outside that lock, so it must explicitly ask for
   access, or its own read of the table faults a second time).
2. Takes EF's lock, so no other thread can re-protect the table out
   from under the handler while it is still reading from it.
3. Finds which tracked slot the fault address falls in, replays the
   event log for that slot's address through the classifier, and
   prints the allocating thread, the freeing thread, and the Type 1 /
   Type 2 verdict.
4. Makes sure only the first thread to fault ever gets to print (any
   other thread that faults at nearly the same moment just blocks,
   rather than racing to print its own report or tearing the process
   down mid print with its own `_exit()`), flushes `stderr`, and exits
   with code 139.

A real bug in an earlier version of this layer is worth calling out
explicitly, because it is the kind of thing this project is itself
about: the very first working version of the report layer logged an
allocation event by reading `fullSlot->internalAddress` *after*
`Page_DenyAccess(allocationList, ...)` had already been called —
`fullSlot` is a pointer into `allocationList` itself, so that read
immediately re-faulted on the page that had just been protected. Every
run produced `eventLogCount == 0` and a fault matched to EF's own
internal bookkeeping slot, because the "bug" being reported was the
report layer catching itself. The fix was to read the slot's fields
into locals before denying access, not after.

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
than silently reuse it for the next allocation — without it, the exact
window this project is about can close before anything ever touches
it. The cost is that every allocation made while `EF_PROTECT_FREE=1` is
in effect becomes a permanent, unrecoverable mapping for the rest of
the process's life, and the kernel caps how many mappings a process may
hold (`vm.max_map_count`, usually 65530). `UAF_test_harness.c`'s
constants are sized to stay well under that ceiling across a full run.
If you raise them, check `cat /proc/sys/vm/max_map_count` first — going
over it does not look like a missed race, it looks like EF aborting
with `Internal error in allocator`, which is a failed `mprotect()`, an
entirely different and unrelated problem.

### Why Type 2 (ABA reuse) rarely shows up in this report

The classifier can identify a Type 2 ABA style reuse whenever the
event log shows a later allocation after the most recent free for the
same address. But `EF_PROTECT_FREE=1` — required for Type 1 detection
in the first place — also means a freed address is *never* handed back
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
  core count and scheduler noise on the machine it runs on — rerun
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

## Version 2: slot allocator, rdtsc, per page ring logs, PC in reports

**128 byte slots.** Requests up to 1024 bytes (8 slots) come from 128 byte
slots, 32 per 4 KB page. A slot address is 128 byte aligned, so its low 7
bits are flags (allocated, protected, retired, reused). A page address is
4 KB aligned, so its low 12 bits are page flags (closed, protected).
Bigger requests, valloc, and the allocator's own memory still use the
original guard page layout.

**Why catch rate does not drop.** One page has one protection setting, so
slots sharing a virtual page could not fault individually. Instead the
physical page lives in a memfd and every block gets its own virtual alias
of it. Freeing a block makes only that alias PROT_NONE (the slot
protection bit). Neighbours keep working, and a stale pointer still
faults on the exact instruction. When a page is full and has no live block
its home mapping is denied and its RAM is released (the page protection bit).
With EF_PROTECT_FREE=0, freed blocks go to a per size FIFO and are reused
only after 64 are waiting. Set EF_DISABLE_SLOTS=1 to turn slots off.

**Tradeoff.** A small block no longer has a guard page right after it, so
an overrun inside its own slot is not a fault any more. Use
EF_DISABLE_SLOTS=1 (or EF_PROTECT_BELOW=1) for the original overrun
test, for example `EF_DISABLE_SLOTS=1 LD_PRELOAD=... ./bin/eftest`.

**Timestamps and logs (timestamp build).** Events are stamped with rdtsc
(no shared counter, no lock contention). Logs are kept per page in a hash
map; each page has a 64 entry circular array with an `oldest` index, so old
events are overwritten and memory per page is fixed.

**Reports** now include the faulting program counter (function+offset and
file:line when addr2line and -g are available), read or write, and the
call site, thread and time of the allocation and the free. Type 2 now also
means a slot that was recycled (ambiguous, reported as such).

New test: `bin/slot_test` (run under LD_PRELOAD). Catch rate of the
harness is measured with `reports/run_benchmark.sh N`.
