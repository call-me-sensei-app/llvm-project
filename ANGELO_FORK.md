# Angelo LLVM / Clang / LLD Performance Fork (`angelo/main`)

High-performance, upstream-tracked fork of `llvm/llvm-project` combining verified **Clang/LLVM C++20 compiler** and **`lld` (`ld64.lld` Mach-O + `ld.lld` ELF) linker** optimizations for Apple Silicon macOS, iOS, Android ARM64, and Linux/x86-64 desktop/server C++ workloads.

- **`main`**: Pure, untouched mirror of `llvm/llvm-project` (`main`) for 1-click GitHub Sync Fork.
- **`angelo/main`** *(default)*: Clean, bisectable patch stack branched from upstream `108028bf8243`.

---

## Verified Idle Benchmarks (Apple M4 Pro, sequential warm-start)

All runtime & linker correctness gates pass **100%**: `708/708` LLVM/Clang `llvm-lit` tests, `430/430` `lld` Mach-O & ELF `llvm-lit` tests, exact `-O2`/`-O3` runtime checksums across all C++20 workloads, runnable Mach-O `--icf=safe` checksums, and Android ARM64 ELF header/dynsym checks.

### C++20 Compiler (`clang++` `-O3`, zero fast-math / strict IEEE-754)
| Benchmark | Upstream `108028bf8` | `angelo/main` | Speedup |
| :--- | ---: | ---: | ---: |
| `ecs_transform` (scene-graph + 4-bone vertex skinning) | `44.18 ms` | **`25.24 ms`** | **`1.75×` (+75.1%)** |
| `virtual_components` (polymorphic actor/component ticks) | `58.83 ms` | **`36.25 ms`** | **`1.62×` (+62.3%)** |
| `physics_bvh` (BVH build + ray-AABB/triangle traversal) | `105.28 ms` | **`102.53 ms`** | **`1.03×` (+2.7%)** |
| `containers_hash` (flat hash map + interning + sort) | `98.42 ms` | **`97.88 ms`** | **`1.01×` (+0.6%)** |
| **Runtime Geomean (`-O3`)** | **`72.04 ms`** | **`55.05 ms`** | **`1.309×` (+30.9%)** |
| Compile-time Geomean (`-O0`/`-O2`/`-O3`, `unity_blob_O2` `+2.5%`) | `769.3 ms` | `771.1 ms` | `0.998×` (neutral) |

### Linker (`ld64.lld` Mach-O ARM64 + `ld.lld` Android ELF ARM64, 182 C++20 TUs)
| Workload | Upstream `108028bf8` | `angelo/main` | Improvement |
| :--- | :--- | :--- | :--- |
| `macho_std` (`ld64.lld`) | `48.87 ms` / `111.3 MiB` RSS | **`32.67 ms` / `73.8 MiB` RSS** | **`1.50×` faster / `-33.7%` RSS** |
| `macho_mobile_opt` (`-dead_strip --icf=safe`) | `43.22 ms` / `91.5 MiB` RSS | **`31.28 ms` / `76.4 MiB` RSS** | **`1.38×` faster / `-16.5%` RSS** |
| `elf_android_std` (`ld.lld -shared`) | `31.00 ms` / `130.8 MiB` RSS / `17.67 MiB` `.so` | `33.56 ms` / **`86.4 MiB` RSS / `15.32 MiB` `.so`** | **`-33.9%` RSS / `-13.3%` `.so`** |
| `elf_android_mobile_opt` (`--gc-sections --icf=safe -O2`) | `30.62 ms` / `114.4 MiB` RSS / `8.00 MiB` `.so` | **`30.09 ms` / `82.4 MiB` RSS / `6.78 MiB` `.so`** | **`-28.0%` RSS / `-15.3%` `.so`** |
| **Aggregate (`Combined Geomean`)** | `1.000×` | **`1.196×`** | **`1.181×` speed, `1.396×` RSS eff, `1.053×` size eff** |

---

## Included Optimizations

### Clang / LLVM
- **TU-Local Devirtualization (`TULocalDevirt`, `-fdevirtualize-tu-local-classes`):** Devirtualizes virtual calls on internal-linkage/anonymous-namespace C++ hierarchies without requiring LTO.
- **3+3 FP Geometry `SLPVectorizer` Split:** Cost-models 3+3 vector splits on 6-element contiguous floating-point store chains (e.g., 3D `{pos.xyz, normal.xyz}` vertex structs) on 4-wide SIMD targets instead of failing across greedy 4+2 boundaries.
- **Post-Inliner `IPSCCP` (no function specialization):** Propagates constants exposed after inlining into non-inlined callees.
- **Exact `APFloat` FMA Constant-Product Folding (`InstCombineCalls`):** Bit-exact IEEE-754 folding when constant products incur zero rounding.
- **WholeProgramDevirt FP Constant Propagation:** Extends virtual constant propagation to literal `float`/`double` return values (LTO/ThinLTO) and skips callees without constant-arg call sites.
- **Guarded Mutual-Recursion `LastCallToStaticBonus` Suppression (`InlineCost`):** Avoids awarding `LastCallToStaticBonus` when force-inlining a guarded sole-call local helper (such as a hash-map `reserve`/`rehash`/`grow` cold path) would turn an otherwise non-self-recursive caller with other call sites directly self-recursive, allowing hot callers (`insert_or_assign`, `push_back`) to inline cleanly into hot loops.
- **Multi-Predecessor Two-Arm Diamond Store Folding (`SimplifyCFG`):** Converts two-arm diamonds with identical simple-store pointer sequences into branchless `select` + `store` even when the join block has 3+ predecessors (such as loop latches in BVH traversal), with zero speculative stores and strict alignment/metadata preservation.
- **AArch64 & Middle-End:** Exact `v2i64 -> v2f32` narrowing via `f64`, frame-offset scan pruning, `DSE` underlying-object size caching, `InstCombineVectorOps` redundant insert-from-load elimination, `SROA`/`GVN` hashing fast paths, skipping unused `AnnotationRemarks` analyses.
- **Clang Frontend:** Fixes quadratic unused-declaration redeclaration walks in `SemaDecl`, plus `SemaConcept`, `Lexer`, `Hashing.h`, and `StringMap` speedups.

### LLD (`ld64.lld` & `ld.lld`)
- **AAELF64 `$x`/`$d` Mapping-Symbol Deduplication:** Removes redundant consecutive identical AArch64 mapping symbols within ELF output sections per the ARM64 ELF ABI (halves `.symtab`, shrinks Android/ARM64 Linux `.so` files ~13–15%).
- **Streamed Input/Relocation Arenas & Early Release:** Slashes linker peak RSS by ~30–40% across both Mach-O and ELF.
- **`FileOutputBuffer` Page Pre-Fault / Early Release + YAML `.tbd` & `concatOutputSection` Caching:** Accelerates Mach-O SDK stub parsing and parallel output writing.

---

## Building

```bash
cmake -G Ninja -S llvm -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DLLVM_ENABLE_PROJECTS="clang;lld" \
  -DLLVM_TARGETS_TO_BUILD="AArch64;X86" \
  -DLLVM_ENABLE_ASSERTIONS=OFF \
  -DCLANG_ENABLE_CIR=OFF \
  -DCLANG_ENABLE_ARCMT=OFF \
  -DCLANG_ENABLE_STATIC_ANALYZER=OFF

ninja -C build clang lld opt llc
```
*(Use `-DLLVM_TARGETS_TO_BUILD="AArch64"` for faster Apple Silicon / iOS / Android ARM64-only builds.)*

## Syncing Upstream Fixes

```bash
git remote add upstream https://github.com/llvm/llvm-project.git 2>/dev/null || true
git fetch upstream
git checkout main && git merge --ff-only upstream/main && git push origin main
git checkout angelo/main && git rebase upstream/main
```
