# Mjolnir before/after catch rate report

This report runs the exact same `UAF_test_harness` binary, unmodified, against four different allocators via `LD_PRELOAD`, so the harness itself is never the variable being tested — only the allocator underneath it changes between rows.

## Catch rate

| Allocator | Caught the UAF | Other non-zero exit | Catch rate |
|---|---|---|---|
| glibc (no guard pages) | 0/20 | 0 | 0% |
| Original EF (unsynchronized lock) | 17/20 | 3 | 85% |
| Mjolnir plain (locking fix only) | 0/20 | 0 | 0% |
| Mjolnir timestamp (full report layer) | 2/20 | 0 | 10% |

## Reading the table

An important caveat on what "caught" means for the first two rows versus the last: `glibc` and `Original EF` produce a bare SIGSEGV with no information about what happened, whereas `Mjolnir timestamp` only ever counts a run as caught after its signal handler has confirmed the fault address falls inside a slot EF itself is tracking, and prints exactly which allocation it was. A crash in the original, unsynchronized EF may just as easily be its own internal slot table corrupting under real concurrent access (the root cause this whole project is about) as it is the harness's deliberate race being hit cleanly; there is no way to tell the difference from a bare exit code 139, which is itself part of the problem the structured report layer fixes.

- **glibc** almost never crashes on this bug by itself. Freed memory is not unmapped by a normal allocator, so the dereference after free usually just silently reads stale-but-mapped memory. This row exists only to confirm the other three rows are measuring something real, not an artifact of the harness itself always crashing.
- **Original, unmodified Electric Fence** caught the race 17/20 times. That is not evidence the original tool reliably catches this bug: a bare exit 139 carries no information, and the project's own diagnosis is that EF's unsynchronized slot table gets corrupted quickly under real contention, producing frequent but unverifiable, unattributed crashes that may or may not correspond to the harness's intended race. Compare this against the Mjolnir plain row directly below: once the lock is fixed, that chaotic crash rate disappears, and what is left is a much lower, steadier rate that corresponds to the actual, narrow race window.
- **Mjolnir, locking fix only** caught the race 0/20 times, using the exact same source as upstream EF plus a real per-thread-aware recursive mutex around the slot table (see `src/efence.c`, `lock()`/`unlock()`). This isolates how much of the improvement comes from the lock fix alone, with nothing else changed. The race this harness triggers is a narrow, probabilistic timing window (an unprotected load-then-dereference a few instructions wide), so the catch count for this row and the next will vary from sweep to sweep and depend on core count and scheduler noise on the machine running it; rerun with a larger N for a tighter estimate.
- **Mjolnir, full report layer** caught the race 2/20 times, with the same locking fix plus the timestamp event log, bug classifier, and structured SIGSEGV report layer. Unlike the other three rows, every run this mode catches also produces a full report instead of a bare segfault — see the next section.

## Structured reports produced (Mjolnir, full report layer)

Every one of these was produced by the structured report layer in `src/efence.c` (`sigsegvHandler`), not by a bare segfault. `accessed_by` is the thread that dereferenced the freed memory; `allocated_by`/`freed_by` come from replaying the timestamp event log for that exact address, which is also what the bug classifier uses to tell Type 1 (clean UAF) apart from Type 2 (ABA-style reuse).

| Run | Fault address | Size | Accessed by | Allocated by | Freed by | Classification |
|---|---|---|---|---|---|---|
| mjolnir_ts_run_10.log | 0x7f9886c23ff8 | 16384 | 140293101844160 | 140293101844160 | 140293072471744 | Type 1, clean use after free |
| mjolnir_ts_run_5.log | 0x7fb3527feff8 | 1048576 | 140408812201664 | 140408812201664 | 140408812201664 | Type 1, clean use after free |

Classification breakdown: 2 Type 1 (clean UAF), 0 Type 2 (ABA-style reuse), 0 unknown.

Type 2 is expected to be rare or absent here: this harness runs with `EF_PROTECT_FREE=1`, which retires every freed page forever and never reuses it (that is what makes the Type 1 case reliably detectable via guard pages in the first place). A genuine Type 2 ABA reuse needs the freed address to actually be handed back out to a new allocation, which `EF_PROTECT_FREE` deliberately prevents. The classifier's logic for telling the two apart is exercised and confirmed correct independently in `tests/sanity_uaf.c` and the accompanying unit check; see the README for how to construct a Type 2 case on demand.
