# Papers and references

These are the papers I used while working on Mjolnir, or that Mjolnir gets
compared against. I put them in one place so they are easy to find when
someone needs them. The PDFs sit next to this file, named as shown below.
If one is missing, the link is where to get it. USENIX papers are open
access, but ACM and IEEE ones are often paywalled, so for those I only
link and skip the PDF.

If you only have time for three, read ASan, Oscar and ThreadSanitizer.
They cover what Mjolnir is compared to, how Mjolnir's slot aliasing works,
and the kind of bug it is built to catch.

## What we compare against

**AddressSanitizer: A Fast Address Sanity Checker**
Serebryany, Bruening, Potapenko, Vyukov. USENIX ATC 2012.
https://www.usenix.org/system/files/conference/atc12/atc12-final39.pdf
(`asan-atc12.pdf`)

ASan is the tool most people reach for to find memory bugs in C and C++.
The compiler adds a check before every load and store, using a shadow
memory map, and freed memory goes into a quarantine so a late use after
free still gets caught. It is the main thing Mjolnir is measured against.
The big difference is that ASan checks every access in software, while
Electric Fence and Mjolnir let the hardware fault on a protected page.
The quarantine idea is also very close to what `EF_PROTECT_FREE` and the
freed slot queues in `slab.c` do.

**HWASanIO: Detecting C/C++ Intra-object Overflows with Memory Shading**
Hohentanner, Kasten, Auer. ACM SIGPLAN SOAP 2023.
https://dl.acm.org/doi/pdf/10.1145/3589250.3596139

HWASanIO extends hardware-assisted AddressSanitizer (HWASan) to detect
intra-object buffer overflows and sub-object spatial violations through
"memory shading" (tagging granules inside struct and array layouts).
It highlights the key contrast between software/hardware tag-based
sanitizers and page-permission debuggers like Mjolnir: memory shading can
check fine-grained intra-object boundaries at compile/tag time, whereas
Mjolnir provides zero-instrumentation, hardware-enforced isolation of
independent allocations using page aliasing without needing compiler
instrumentation or specialized pointer-tagging hardware.

**ThreadSanitizer: Data Race Detection in Practice**
Serebryany, Iskhodzhanov. WBIA 2009.
https://research.google/pubs/pub35604/
Mirror: https://cs.columbia.edu/~junfeng/11fa-e6121/papers/thread-sanitizer.pdf
(`tsan-wbia09.pdf`)

TSan finds data races by tracking which threads touched which memory and
in what order. I included it because the bug in our test harness is a race
that ends in a use after free: one thread frees a block while another is
still holding a pointer to it. TSan looks at the race. Mjolnir catches the
moment the freed memory is actually touched. They solve different halves
of the same problem.

## Papers behind the Mjolnir slot and alias design

**Oscar: A Practical Page-Permissions-Based Scheme for Thwarting Dangling Pointers**
Dang, Maniatis, Wagner. USENIX Security 2017.
https://www.usenix.org/conference/usenixsecurity17/technical-sessions/presentation/dang
PDF: https://people.eecs.berkeley.edu/~daw/papers/oscar-usenix17.pdf
(`oscar-usenix-security17.pdf`)

This is the one closest to what Mjolnir does for small objects. Oscar gives
every allocation its own virtual page, but lets many small allocations share
one physical page by mapping that page several times. Freeing an object only
revokes its own mapping, so a stale pointer faults right away while its
neighbours keep working. That is the trick behind Mjolnir's 128 byte slots:
32 slots share one physical page in a `memfd`, and each live block gets its
own virtual alias of it. Without this idea, moving to small slots would have
lowered the catch rate. If someone asks why the aliasing is there, this is
the paper to point to.

**Cling: A Memory Allocator to Mitigate Dangling Pointers**
Akritidis. USENIX Security 2010.
https://usenix.org/conference/usenixsecurity10/cling-memory-allocator-mitigate-dangling-pointers
PDF: https://usenix.org/legacy/event/sec10/tech/full_papers/Akritidis.pdf
(`cling-usenix-security10.pdf`)

Cling only reuses freed memory for objects of the same type and size, so a
dangling pointer can at worst see another object of the same kind. It is
related to how Mjolnir handles reuse when `EF_PROTECT_FREE=0`: freed slots
of one size wait in a queue and only get handed out again once enough have
piled up. The aim is the same, which is to keep freed memory protected for
as long as possible and keep reuse predictable.

**FreeGuard: A Faster Secure Heap Allocator**
Silvestro, Liu, Crosser, Lin, Liu. ACM CCS 2017.
https://arxiv.org/pdf/1709.02746
(`freeguard-ccs17.pdf`)

FreeGuard is a heap allocator that uses guard pages, canaries, and delayed
and randomised reuse of freed memory, while trying to stay fast. I read it
mostly for the canary idea. Small blocks in Mjolnir no longer have a guard
page right after them, and a canary in the unused part of a slot is one of
the ways overrun detection could be won back.

## Other ways of stopping use after free

These two do not use guard pages at all. They keep track of pointers
instead. I added them so the guard page approach can be compared fairly
with something different.

**DangSan: Scalable Use-after-free Detection**
van der Kouwe, Nigade, Giuffrida. EuroSys 2017.
https://download.vusec.net/papers/dangsan_eurosys17.pdf
Code: https://github.com/vusec/dangsan
(`dangsan-eurosys17.pdf`)

DangSan records every pointer that points into a heap object. When the
object is freed, all of those pointers are invalidated, so a later use
fails. It is built to scale across many threads, which is the same worry
behind moving the timestamps in Mjolnir to per-thread logs with coordinated
sequence ordering instead of a single contended global lock.

**FreeSentry: Protecting Against Use-After-Free Vulnerabilities Due to Dangling Pointers**
Younan. NDSS 2015.
https://www.ndss-symposium.org/ndss2015/ndss-2015-programme/freesentry-protecting-against-use-after-free-vulnerabilities-due-dangling-pointers/
(`freesentry-ndss15.pdf`)

FreeSentry also tracks where pointers to each object are stored, and
rewrites them when the object is freed so that a later use traps. The
tradeoff against guard pages is easy to see here. Pointer tracking costs
time on every pointer write, while guard pages cost memory and system
calls on every allocation and free.

## Where it all started

**Electric Fence**
Bruce Perens, 1988 and 1993.
The original source is in `reports/original_efence_src/`.

There is no paper for this one. The source and its man page are the
reference. The idea is simple: put an inaccessible page after every
allocation and make freed memory inaccessible, so the hardware stops the
program on the exact instruction that does the bad access. The comment at
the top of `efence.c` explains it in the author's own words.

**Understanding Ownership Share and Electric Fence**
Bruce Perens, 2024.
https://www.linkedin.com/posts/bruce-perens_understanding-ownership-share-7401705770792505345-_cv2/

Bruce Perens (the original author of Electric Fence) discusses the fundamental
nature of ownership, open-source sustainability, and the architectural principles
behind memory safety and tools like Electric Fence. The essay connects resource
ownership in systems programming directly to how debuggers must enforce clear
boundaries on allocated buffers.

## A few notes

I collected the links by searching, so they should be checked once before
the PDFs are committed, and the author lists are worth a quick look
against each paper's first page. Also check the licence before adding a
PDF that is not open access. This list is a starting point. The reference
lists inside ASan and Oscar are a good place to find more related work,
and I plan to keep adding to it.
