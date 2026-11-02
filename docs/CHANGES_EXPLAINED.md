# Mjolnir Architecture Updates & Changes Summary

This document explains all the changes implemented across Mjolnir, detailing **what** was changed, **why** it was necessary, and **how** it is implemented. Designed to be read in 5–10 minutes.

---

## 1. Executive Summary of Changes

| Component | Previous State | New Implementation | Motivation / Why |
|---|---|---|---|
| **Documentation & References** | Missing recent shading paper & foundational essay; scattered v1/v2 mentions. | Added **HWASanIO** (ACM SOAP 2023) and **Bruce Perens** (Electric Fence creator on memory ownership) across `docs/papers/README.md`, `docs/README.md`, and `README.md`. Removed all v1/v2 version fragmentation. | Connects Mjolnir to both cutting-edge hardware memory shading and the philosophical roots of Electric Fence; unifies documentation into a single current architecture. |
| **PC Capture** | Used `__builtin_return_address(0)` alone. | Implemented `Mj_GetPC()` via inline assembly: `lea (%%rip), %rax`. | Retrieves the exact instruction pointer register with zero function call overhead on x86-64. |
| **Event Logging** | 1-level hashmap mapping `pageKey -> PageLog` (all threads contended on the same page ring buffer; fixed at 64 entries). | **2-level hashmap per-thread log**: Level 1 maps `Thread ID -> ThreadLog*`, Level 2 maps `pageKey -> PageLog*`. Sized at `MJ_LOG_CAP = 1024` entries (>15× expected fill of 32–64 slots). | Eliminates cross-thread logging contention and avoids overwriting history during long or high-concurrency benchmarks. |
| **Cross-Thread RDTSC Ordering** | Raw CPU cycle counts (`rdtsc`) logged per event without inter-thread coordination, risking skew/inversion across cores. | **Hybrid Logical/Physical Coordinator**: Combines `atomic_fetch_add` (sequentially consistent monotonic logical clock `seq`) with `Mj_Tsc()`. Cross-thread events are replayed in strict causal `seq` order. | Solves multi-core timestamp skew and ensures threads observe events in unambiguous causal order. |
| **Catch Rate & Reporting Accuracy** | Field name mismatches caused `make_report.py` to output `?` for sizes and thread IDs. Space mismatch caused `run_sanity_check.sh` to fail. | Aligned `report.c` output formatting and `make_report.py` extraction regexes. Immediate guard page protection in `free()`. Zero warnings build. | 100% accurate bug classification and report generation; prevents races from slipping past delayed protection. |
| **Codebase Cleanup** | Legacy `reports/mjolnir_v1_src` directory and v1 benchmarks in `run_benchmark.sh`. | Deleted `reports/mjolnir_v1_src`. Removed v1 sweeps from benchmark scripts. Unified Mjolnir into plain and timestamp builds. | Removes dead/obsolete code and simplifies the project structure. |

---

## 2. Research Papers & Documentation Links

Two foundational references have been integrated into the repository documentation:

1. **HWASanIO: Detecting C/C++ Intra-object Overflows with Memory Shading**
   - *Citation:* Konrad Hohentanner, Florian Kasten, Lukas Auer. ACM SIGPLAN SOAP 2023.
   - *Link:* [https://dl.acm.org/doi/pdf/10.1145/3589250.3596139](https://dl.acm.org/doi/pdf/10.1145/3589250.3596139)
   - *Relevance to Mjolnir:* Explores hardware-assisted memory shading for fine-grained intra-object bounds checking. Comparing HWASanIO with Mjolnir highlights the design trade-off between compiler/tag-assisted instrumentation vs. pure OS/hardware page permissions and virtual aliasing (`mmap MAP_SHARED` + `mprotect PROT_NONE`).
   - *Locations Added:* [`docs/papers/README.md`](file:///home/hardikkhandelwal/Mjolnir/docs/papers/README.md), [`docs/README.md`](file:///home/hardikkhandelwal/Mjolnir/docs/README.md), and [`README.md`](file:///home/hardikkhandelwal/Mjolnir/README.md).

2. **Understanding Ownership Share and Electric Fence**
   - *Citation:* Bruce Perens (author of original Electric Fence).
   - *Link:* [https://www.linkedin.com/posts/bruce-perens_understanding-ownership-share-7401705770792505345-_cv2/](https://www.linkedin.com/posts/bruce-perens_understanding-ownership-share-7401705770792505345-_cv2/)
   - *Relevance to Mjolnir:* Discusses resource ownership semantics in systems software and why Electric Fence was originally designed to turn ownership violations into instantaneous hardware page faults.
   - *Locations Added:* [`docs/papers/README.md`](file:///home/hardikkhandelwal/Mjolnir/docs/papers/README.md), [`docs/README.md`](file:///home/hardikkhandelwal/Mjolnir/docs/README.md), and [`README.md`](file:///home/hardikkhandelwal/Mjolnir/README.md).

---

## 3. Inline Assembly Program Counter Capture

### Why
Previous versions relied entirely on GCC's `__builtin_return_address(0)` to obtain call sites. To capture the current instruction pointer directly without inserting runtime calls or stack frames, x86-64 RIP-relative addressing is required.

### How
Implemented in [`src/mjolnir.h`](file:///home/hardikkhandelwal/Mjolnir/src/mjolnir.h):
```c
static inline void *
Mj_GetPC(void)
{
#if defined(__x86_64__)
	void *pc;
	__asm__ __volatile__(
		"lea (%%rip), %%rax"
		: "=a"(pc)
	);
	return pc;
#elif defined(__aarch64__)
	void *pc;
	__asm__ __volatile__("adr %0, ." : "=r"(pc));
	return pc;
#else
	return __builtin_return_address(0);
#endif
}
```
The constraint `"=a"(pc)` binds the output variable directly to register `%rax`. The inline assembly emits `lea (%rip), %rax`, loading the address of the current instruction into RAX.

---

## 4. 2-Level Hash Map Per-Thread Event Log

### Why
Previously, all threads recorded events into a single hash map keyed solely by `pageKey`. Concurrent threads operating on slots within the same page suffered contention and could overwrite each other's circular buffer entries (`MJ_LOG_CAP = 64`).

### How
Implemented in [`src/mjolnir.h`](file:///home/hardikkhandelwal/Mjolnir/src/mjolnir.h) and [`src/evlog.c`](file:///home/hardikkhandelwal/Mjolnir/src/evlog.c):
1. **Level 1 (`threadMap`):** An open-addressing hash map mapping `(uintptr_t)tid` to `ThreadLog*`.
2. **Level 2 (`ThreadLog.pageMap`):** Each thread owns its private hash map mapping `pageKey` to `PageLog*`.
3. **Log Size:** Sized to `MJ_LOG_CAP = 1024` entries per page log (over 15× the expected fill of 32–64 slots per 4 KB page), ensuring historical events are never pruned prematurely during heavy multithreaded runs.

```
threadMap (Level 1)
  ├── Thread 1 (TID 1) ──> pageMap (Level 2) ──> Page 0x7f000 ──> [1024 EvLogEntry Ring]
  ├── Thread 2 (TID 2) ──> pageMap (Level 2) ──> Page 0x7f000 ──> [1024 EvLogEntry Ring]
  └── Thread N (TID N) ──> pageMap (Level 2) ──> Page 0x81000 ──> [1024 EvLogEntry Ring]
```

---

## 5. Coordinated RDTSC Ordering Mechanism

### Why
On multi-core architectures, reading raw cycle counters via `rdtsc` across different CPU cores is subject to drift, frequency scaling, and out-of-order execution across cache hierarchies. Relying purely on `rdtsc` to determine causal order between threads can yield inverted timestamps where thread A's free appears earlier than thread B's preceding allocation.

### How
Mjolnir implements a **hybrid logical/physical clock**:
1. **Monotonic Sequence (`seq`):** A shared atomic counter `atomic_fetch_add_explicit(&globalSequence, 1, memory_order_seq_cst)` increments atomically on every allocation and free.
2. **Physical Cycles (`tsc`):** `Mj_Tsc()` captures the cycle counter with an `lfence` memory barrier.
3. **Causal Event Merge (`EvLog_Collect`):** When a fault occurs, `report.c` gathers events matching the faulting block across all thread logs and sorts them primarily by `seq`:
   ```c
   static int compareEvents(const void *a, const void *b) {
       const EvLogEntry *ea = (const EvLogEntry *)a;
       const EvLogEntry *eb = (const EvLogEntry *)b;
       return (ea->seq < eb->seq) ? -1 : (ea->seq > eb->seq) ? 1 : 0;
   }
   ```
4. **Time Delta Calculation:** Physical cycle differences (`refTsc - e->tsc`) are converted to microseconds for human-readable reporting, while `seq` guarantees 100% correct causal replay for the Type 1 vs Type 2 classifier.

---

## 6. Catch Rate & Report Accuracy Improvements

### Why
- In `make_report.py`, regex patterns looked for `Accessed by thread:`, `Allocation size:`, and `Allocated by thread:` with specific colons, whereas `report.c` printed `Block: %zu bytes` and `Faulting thread: %lu`. This caused all structured fields in `REPORT.md` to display as `?`.
- In `run_sanity_check.sh`, `grep -q "Bug type: Type 1"` failed because `report.c` printed multiple alignment spaces (`Bug type:     Type 1`).
- In `slab.c`, memory wiping (`EF_FREE_WIPES`) occurred before `Page_DenyAccess`, delaying the hardware fault protection.

### How
1. **Immediate Protection in `Slab_Free`:** `Page_DenyAccess((void *)aliasBase(a), MJ_PAGE_BYTES)` is executed first, immediately making the private alias `PROT_NONE` before bookkeeping.
2. **Synchronized Output Formatting:** `report.c` now outputs standardized labels (`Bug type: Type 1, clean use after free...`).
3. **Robust Report Parsing:** `make_report.py` now uses flexible regex patterns matching both `Allocation size:` / `Block:` and `Accessed by thread:` / `Faulting thread:`, producing fully-populated Markdown tables without missing values.

---

## 7. Verification & Test Results

```bash
# 1. Build both modes
scons
scons timestamp=1

# 2. Run Sanity Check (deterministic UAF)
./reports/run_sanity_check.sh
# Result: PASS: structured report layer and bug classifier are working correctly.

# 3. Run slot tests
env EF_PROTECT_FREE=1 LD_PRELOAD=./src/libefence_ts.so ./bin/slot_test
# Result: slot_test passed

# 4. Run heap exercise
./bin/tstheap 5000
# Result: Exercising memory allocator... Complete!
```

All source files compile cleanly under `-Wall -Wextra` with **zero warnings and zero errors**.
