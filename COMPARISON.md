# Comparing Mjolnir with ASan and TSan

When looking at memory debuggers and race detectors, people usually think of AddressSanitizer (ASan) and ThreadSanitizer (TSan). Both of them are great tools, but they work in a completely different way compared to Mjolnir. This page covers where Mjolnir is better, where the sanitizers are better, and when you should pick each one.

## Quick Summary

| Feature | ASan | TSan | Mjolnir |
|---|---|---|---|
| Needs recompiling with source code | Yes | Yes | No |
| Works on closed source binaries | No | No | Yes |
| Works inside precompiled shared libraries | No | No | Yes |
| CPU speed during normal memory operations | Slower | Much slower | Full native speed |
| False positive rate | Very low | Low | Zero |
| Memory catch mechanism | Compiler checks and shadow memory | Compiler checks and vector clocks | Hardware MMU page protection |
| Tight race catch rate | High | Very high | Lower catch rate |
| Max allocations under full protection | Millions | Millions | Limited by kernel map limit |

## Where Mjolnir Stands Out

### 1. Zero Recompilation Needed
Both ASan and TSan require you to have the original source code. You have to recompile your entire project using special compiler flags like `-fsanitize=address` or `-fsanitize=thread`. 

Mjolnir does not need the source code at all. It works as a shared library that you plug in using `LD_PRELOAD`. You can take any binary that is already built, even a closed source executable or a release build from a vendor, and run it with Mjolnir immediately.

### 2. Full Native Speed on Normal Operations
ASan and TSan add extra instructions before almost every single memory read and write in your program. Because of this, ASan usually slows down your program by about two times, and TSan can slow it down by five to fifteen times.

Mjolnir never touches your application instructions. There is zero instrumentation added to your loops or data calculations. Once memory is allocated, your code reads and writes to that memory at full hardware speed with zero delay. The only time Mjolnir does work is during malloc and free calls.

### 3. Catches Errors in Third Party Libraries and Assembly
If your project links against a proprietary third party shared library, or uses hand written assembly, ASan and TSan cannot check those memory accesses because the compiler never instrumented them.

Mjolnir protects memory using the CPU hardware itself. When a block is freed, Mjolnir tells the operating system to mark that virtual page as inaccessible. Any thread that tries to read or write to that memory will trigger a hardware page fault immediately. It does not matter if the access came from your code, an assembly routine, or a closed source binary.

### 4. Zero False Positives
TSan can sometimes report false positives if you use custom lock free structures or non standard memory barriers. 

Mjolnir cannot give a false positive. Because it relies on hardware page faults, a bug report only prints when a real instruction touched memory that had already been freed.

## Where ASan and TSan Are Better

### 1. Tight Multithreaded Races
TSan tracks happens before ordering directly in memory, so it can detect data races even if memory was never freed. ASan updates its shadow bytes in user memory very quickly. 

Mjolnir relies on the operating system kernel and page table changes to protect memory when free is called. Calling the kernel takes some time, so on tight multithreaded races where another thread reads the pointer in the exact same moment it is being freed, Mjolnir has a lower catch rate compared to compiler based tools.

### 2. Large Number of Allocations
When running with full protection enabled, Mjolnir gives blocks their own virtual page aliases. Linux has a system limit on how many memory mappings a single process can create, which is usually around 65000 mappings. ASan and TSan do not have this mapping limit because they use shadow memory instead of separate page mappings.

## Which Tool Should You Use

* Use TSan if you have full source code and your main goal is finding data races between threads.
* Use ASan if you have full source code and you want general checking for buffer overflows and simple bugs during everyday development.
* Use Mjolnir if you have an already compiled binary, if you need to test closed source libraries, or if you need to catch use after free bugs without slowing down your core calculations.
