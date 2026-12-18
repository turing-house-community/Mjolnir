# Chromium and PDFium Evaluation Report

Chromium reports that roughly 36% of its high severity security bugs are Use After Free (UAF) issues. This report covers what happened when we tested Mjolnir on both the full installed Chromium browser and standalone Chromium PDFium binaries.

All raw logs and CSV timings from these runs are saved under `reports/out/chromium_logs/`.

## 1. Full Chromium Browser Smoke Test

Stock Chromium ships with its own custom allocator called PartitionAlloc and uses multi-process sandboxing. When we first ran `LD_PRELOAD` against the system `chromium-browser` wrapper, two real compatibility issues showed up:

1. **Missing `malloc_usable_size()` hook:** Chromium and its system libraries called glibc's `malloc_usable_size()` on pointers allocated by Mjolnir. Because glibc tried to read its own chunk header 8 bytes before the block, it hit Mjolnir's guard page and faulted.
2. **Wrapper script interference:** `/usr/bin/chromium-browser` is a shell script, so `LD_PRELOAD` also preloaded Mjolnir into `bash` itself.

### Fix and Result
We implemented `malloc_usable_size()` in `src/efence.c` using `Slab_SizeOf()` and `slotForUserAddress()` under `EF_Lock()`, rebuilt Mjolnir, and ran the Chromium ELF binary directly:

```bash
EF_PROTECT_FREE=0 EF_DISABLE_BANNER=1 \
LD_PRELOAD=/home/hardikkhandelwal/Mjolnir/src/libefence_ts.so \
/usr/lib64/chromium-browser/chromium-browser --no-sandbox --headless --dump-dom https://example.com 2> /tmp/mjolnir_chrome.log
```

Chromium fetched and dumped the complete HTML DOM and exited cleanly with code `0` and `0` bytes of errors in `/tmp/mjolnir_chrome.log`.

## 2. Standalone PDFium Build (PartitionAlloc Disabled)

Because stock Chrome routes C++ `new` and `delete` through PartitionAlloc instead of `malloc` and `free`, we built Chromium's PDF engine (`pdfium_test`, `pdfium_unittests`, and `pdfium_embeddertests`) from source in two configurations:
- **Mjolnir target (`out/Mjolnir`):** Built normally with `pdf_use_partition_alloc = false` and `use_partition_alloc_as_malloc = false` so C++ allocations go through `malloc` and `free`.
- **ASan reference target (`out/ASan`):** Recompiled from scratch with `is_asan = true`.

### Reproducing Chromium Bug 1443100
We tested `FPDFStructTreeEmbedderTest.Bug1443100` (`core/fpdfdoc/cpdf_structtree.cpp`) after reverting its early return fix so `SetParent()` is called on an erased node.

| Allocator | Exit Code | Result | Observation |
|---|---:|---|---|
| glibc | 0 | Passed | No crash |
| Mjolnir timestamp (`EF_PROTECT_FREE=1`) | 0 | Passed | No dereference of the freed parent occurred in this test |
| ASan | 0 | Passed | No dereference occurred, so ASan also reported no crash |

This was an important observation: `Bug 1443100` leaves a dangling `UnownedPtr` without reading or writing through it during the test, so neither hardware page guards nor ASan shadow memory fire unless the dangling pointer is actually dereferenced.

### Regression PDFs (`pdfium_test`)
We also ran `pdfium_test` on three Chromium regression PDFs (`bug_757705.pdf`, `tagged_table_bad_parent.pdf`, and `named_dests_old_style_indirect.pdf`) under `glibc`, `Mjolnir timestamp` (`EF_PROTECT_FREE=0`), and `ASan`. All three exited with code `0` and zero false positives across every allocator.

## 3. Performance and Compatibility on 148 PDFium Unit Tests

To measure real overhead on Chromium C++ code, we ran 148 unit tests across 39 test suites (`CPDF*` and `StreamAccTest.*` in `pdfium_unittests`) using `EF_PROTECT_FREE=0` and `EF_ALLOW_MALLOC_0=1`:

| Allocator | Tests Passed | Exit Code | Wall Time (ms) | GTest Time (ms) | Notes |
|---|---:|---:|---:|---:|---|
| glibc | 148 / 148 | 0 | 11.3 ms | 7 ms | Normal system allocator |
| ASan | 148 / 148 | 0 | 61.6 ms | 32 ms | Requires full recompilation (`is_asan = true`) |
| Mjolnir plain (`libefence.so`) | 148 / 148 | 0 | 196.1 ms | 139 ms | Zero recompilation (`LD_PRELOAD`), 0 false positives |
| Mjolnir timestamp (`libefence_ts.so`) | 148 / 148 | 0 | 207.6 ms | 150 ms | Adds only 11.5 ms (5.8%) over Mjolnir plain |

## 4. Key Takeaways

1. **Zero recompilation works on real browsers:** After adding `malloc_usable_size()`, Mjolnir can be dropped into both `chromium-browser` and `pdfium_unittests` via `LD_PRELOAD` without touching build flags.
2. **Low logging overhead:** Across 148 Chromium PDFium unit tests, turning on Mjolnir's 2-level per-thread event log, coordinated sequence clock, and `rdtsc` timestamps added only 11.5 ms (about 5.8%) over the plain lock-and-slot build.
3. **Zero false positives:** All 148 unit tests and 3 regression PDFs passed cleanly under Mjolnir once `EF_ALLOW_MALLOC_0=1` was set for zero-byte test allocations.
4. **Custom allocators are the main boundary:** On stock Chromium binaries, PartitionAlloc handles C++ `new` and `delete` internally, bypassing `LD_PRELOAD`. Testing Chromium C++ allocations requires disabling PartitionAlloc at build time (`pdf_use_partition_alloc = false`).

In terms of runtime speed, Chromium and these short PDFium unit tests are actually the worst kind of match for Mjolnir. Because the unit tests spend most of their time inside `malloc` and `free` creating and freeing tiny temporary objects, Mjolnir pays the kernel `mmap` and `mprotect` cost on almost every step. By contrast, on workloads like the concurrent lazy linked list (`docs/LAZYLIST_REPORT.md`), threads spend most of their time traversing nodes and reading memory rather than allocating. Since Mjolnir adds zero compiler checks to normal loads and stores, those traversals run at full native CPU speed, which is why Mjolnir performs much faster relative to ASan and TSan there.
