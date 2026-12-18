# Docs
Everything that helps people understand and learn from this project.

- Tutorials, notes, design explanations, paper summaries: add as .md files here.
- `docs/papers/README.md`: Annotated list of related research papers and foundational links.

## Relevant Links and Research References

- **HWASanIO: Detecting C/C++ Intra-object Overflows with Memory Shading**:
  [ACM DOI: 10.1145/3589250.3596139](https://dl.acm.org/doi/pdf/10.1145/3589250.3596139)  
  Explores fine-grained memory shading for intra-object spatial safety, contrasting with hardware page-guard isolation.

- **Bruce Perens on Understanding Ownership and Electric Fence**:
  [LinkedIn Post: Understanding Ownership Share](https://www.linkedin.com/posts/bruce-perens_understanding-ownership-share-7401705770792505345-_cv2/)  
  Original author of Electric Fence discusses memory ownership, safety models, and the origins of guard-page debuggers.

## Index
- [docs/papers/README.md](papers/README.md) — Comprehensive guide to related papers (ASan, Oscar, TSan, Cling, FreeGuard, DangSan, FreeSentry, HWASanIO).
- [docs/LAZYLIST_REPORT.md](LAZYLIST_REPORT.md) — Benchmark comparison of Mjolnir, ASan, TSan, and Valgrind on a concurrent lazy linked list.
- [docs/CHROMIUM_REPORT.md](CHROMIUM_REPORT.md) — Evaluation of Mjolnir on headless Chromium and PDFium unit tests and regression PDFs.
- [docs/CHANGES_EXPLAINED.md](CHANGES_EXPLAINED.md) — Concise walkthrough of the 2-level hashmap log, coordinated rdtsc ordering, inline PC assembly, and catch rate optimizations.
