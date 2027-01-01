# linebounce

[![CI](https://github.com/shloksharmawork/linebounce/actions/workflows/ci.yml/badge.svg)](https://github.com/shloksharmawork/linebounce/actions/workflows/ci.yml)
![C++20](https://img.shields.io/badge/C%2B%2B-20-blue)
![Clang](https://img.shields.io/badge/Clang-18-orange)
![License: MIT](https://img.shields.io/badge/license-MIT-green)

Deterministic C++20 unit tests for cache-line ownership transfers, true/false sharing, and counterfactual layout replay.

![linebounce terminal demo](assets/demo.svg)

`linebounce` links a small uninstrumented runtime against Clang's ThreadSanitizer compiler hooks (`-fsanitize=thread`) and runs your threads under a deterministic single-token scheduler (`splitmix64` quanta). Instead of chasing noisy wall-clock microbenchmarks, it gives exact, repeatable cache-line transfer counts that can fail CI via `LB_EXPECT_LE`.

> **Hardware disclaimer:** Every count below comes from a sequential cache-line ownership model — **not** hardware performance counters. Do not claim wall-clock speedups until results are validated with `perf c2c` on multi-core bare-metal hardware.

## Why this exists (and what it is not)

Prior tools such as **Predator** (PPoPP 2014) already predict false sharing via compiler instrumentation beyond a single execution. `linebounce`'s narrow goal is **exact, seed-repeatable regression counts and counterfactual `relocate().replay()` checks inside unit tests** on Linux with Clang 18.

## Quick start (Linux, Clang 18)

Requirements: `clang++-18`, `cmake` (>= 3.20), `llvm-18` (for `llvm-symbolizer-18` attribution), `build-essential`.

```bash
cmake -B build -DCMAKE_CXX_COMPILER=clang++-18 -DLB_USER_OPT=-O1
cmake --build build -j
ctest --test-dir build --output-on-failure
```

To verify under `-O2` as well:

```bash
cmake -B build-o2 -DCMAKE_CXX_COMPILER=clang++-18 -DLB_USER_OPT=-O2
cmake --build build-o2 -j
ctest --test-dir build-o2 --output-on-failure
```

> **Note:** `liblinebounce.a` itself is always compiled **without** `-fsanitize=thread`. Only instrumented user/test targets pass `-fsanitize=thread -mllvm -tsan-instrument-read-before-write=true`.

## API sketch

```cpp
#include "linebounce/linebounce.hpp"

auto res = lb::run({.seed = 42, .quantum = 8, .line = 64}, {
    [] { /* thread 0 */ },
    [] { /* thread 1 */ },
});

// Counterfactual: predict transfers if `obj.b` moved to its own cache line.
auto pred = res.trace.relocate(&obj.b, sizeof(obj.b), lb::fresh_line).replay();

// Enforce a regression budget in CI.
LB_EXPECT_LE(res.transfers, 1000);
```

- `lb::run(cfg, tasks)` — executes up to 64 threads under a deterministic single-token scheduler (`quantum` drawn uniformly from `[1, cfg.quantum]`).
- `lb::sweep(base, seeds, quanta, make_tasks)` — sweeps multiple seeds and scheduler quanta and returns `min / median / max` buckets.
- `res.trace.relocate(addr, len, dest | lb::fresh_line | lb::fresh_aligned_line).replay()` — replays the captured trace with relocated byte ranges.
- `res.top_sites(k)` — attributes transfers to source locations via `llvm-symbolizer` / `llvm-symbolizer-18` (falls back to raw hex offsets if unavailable).
- `lb::ensure_no_aslr(argc, argv)` — re-execs once with `ADDR_NO_RANDOMIZE` on Linux so stack/binary addresses match across launches.

`TraceView` is a non-owning view over the trace from the most recent `lb::run()` call; calling `lb::run()` again invalidates earlier `TraceView` handles.

## Measured results

All outputs below were measured on Ubuntu 24.04 (WSL2) with **Clang 18.1.3** and **CMake 3.28.3**.

### Test suite (`ctest --output-on-failure`)

| Test | `-O1` | `-O2` | What it checks |
|---|---:|---:|---|
| `symbol_coverage` | Passed (0.03s) | Passed (0.01s) | Zero unresolved `__tsan_*` symbols via `nm -u` on `torture_symbols` |
| `model_differential` | Passed (0.94s) | Passed (0.97s) | 100,000 random traces match a naive per-byte `ReferenceModel` (64B & 128B) |
| `atomic_correctness` | Passed (0.45s) | Passed (0.43s) | `uint8_t`, `uint16_t`, `uint32_t`, `uint64_t` atomic ops & CAS |
| `adversarial_fixtures` | Passed (0.37s) | Passed (0.37s) | Same-byte true sharing, identity replay, 64B vs 128B, straddling access, `std::mutex`, 8 threads, spin loop |
| `replay_equals_edit` | Passed (21.63s) | Passed (21.49s) | Counterfactual `relocate().replay()` matches real padded edit on 200/200 seeds |
| `determinism_100_launches` | Passed (5.74s) | Passed (5.71s) | Identical trace hash across 100 separate process launches |
| `demo_counters` | Passed (1.28s) | Passed (1.66s) | Packed vs padded counters + counterfactual replay + symbol attribution |
| `demo_spsc` | Passed (44.74s) | Passed (38.81s) | Reload vs cached SPSC queue across 4 quanta × 30 seeds |

### Demo: `demo counters`

Under `-O1` (`./build/demo counters`):

```text
counters/packed             transfers=8948   true=0      false=8948   cold=2 upgrades=8949
  predicted: move b -> new  transfers=0      true=0      false=0
counters/padded (real edit) transfers=0      true=0      false=0
counters/packed (rerun)     transfers=8948   identical_hash=yes
  site: void inc_loop<Packed>(Packed&, bool, int) (.../demos/demo_main.cpp:75:23)  transfers=4474 (true=0, false=4474)
  site: void inc_loop<Packed>(Packed&, bool, int) (.../demos/demo_main.cpp:75:23)  transfers=4474 (true=0, false=4474)
```

Under `-O2` (`./build-o2/demo counters`), totals and replay are identical (`8948` → predicted `0` → real edit `0`, `identical_hash=yes`), while loop unrolling splits attribution across multiple inlined `std::__atomic_base<unsigned long>::fetch_add` call sites (`487`, `473`, `467`, ... at `bits/atomic_base.h:635:16`) instead of two `demo_main.cpp:75:23` entries.

### Demo: `demo spsc` (30 seeds per quantum, transfers per item)

Always report the full sweep across quanta rather than a single ratio — the gap shrinks substantially at larger quanta:

Under `-O1`:

```text
SPSC queue, transfers per item, 30 seeds per quantum (min / median / max)
  q<=4    reload: 1.701 / 1.706 / 1.712   cached: 0.496 / 0.508 / 0.518
  q<=16   reload: 0.796 / 0.805 / 0.811   cached: 0.297 / 0.307 / 0.316
  q<=64   reload: 0.231 / 0.236 / 0.242   cached: 0.108 / 0.115 / 0.120
  q<=256  reload: 0.066 / 0.069 / 0.073   cached: 0.055 / 0.057 / 0.058
```

Under `-O2`:

```text
SPSC queue, transfers per item, 30 seeds per quantum (min / median / max)
  q<=4    reload: 1.701 / 1.706 / 1.712   cached: 0.490 / 0.501 / 0.509
  q<=16   reload: 0.796 / 0.805 / 0.811   cached: 0.267 / 0.274 / 0.283
  q<=64   reload: 0.231 / 0.236 / 0.242   cached: 0.094 / 0.099 / 0.103
  q<=256  reload: 0.066 / 0.069 / 0.073   cached: 0.048 / 0.050 / 0.052
```

Median `reload / cached` ratios range from **3.36×** (`q<=4`) down to **1.21×** (`q<=256`) under `-O1`, and from **3.41×** (`q<=4`) down to **1.38×** (`q<=256`) under `-O2`.

## How it works

1. **Compiler instrumentation:** User code compiles with Clang's `-fsanitize=thread -mllvm -tsan-instrument-read-before-write=true`.
2. **Replacement TSan runtime (`src/tsan_shim.cpp`):** Implements `__tsan_*` entry points for 1–16B aligned/unaligned/volatile/`_pc` reads and writes, ranges, vptr ops, `memset`/`memcpy`/`memmove`, fences, and 8–128-bit atomics (`SEQ_CST`), guarded by a `thread_local bool g_in_hook` reentrancy guard.
3. **Single-token scheduler (`src/runtime.cpp`):** One token executes across up to 64 threads with `splitmix64` quanta in `[1, quantum]`. `pthread_mutex_lock` is wrapped with try-lock + yield via `--wrap=pthread_mutex_lock`; `pthread_cond_wait` and `pthread_cond_timedwait` abort explicitly because condvars can deadlock under single-token scheduling. A 5-second watchdog detects stalls.
4. **Coherence & sharing model (`src/model.cpp`):** Tracks 64-byte or 128-byte cache lines using 128-bit byte masks (`Mask128`), counting cold misses, `first_touch_remote_dirty`, upgrades, transfers, and Dubois-style `true_sharing` vs `false_sharing` (`true_sharing + false_sharing == transfers`). Runtime data structures avoid STL allocations inside hooks.

## Limitations & validity conditions

- **Counterfactual replay validity:** `trace.relocate(...).replay()` matches an actual source-layout change **only when scheduling and control flow are address-independent** (no pointer hashing, address-dependent branching, or allocator-layout feedback).
- **Model vs silicon:** No store buffer, relaxed/acquire-release reordering, hardware prefetcher, cache-capacity eviction, or NUMA/directory protocol modeling. Validate significant changes with `perf c2c` on target hardware.
- **No condition variables:** `pthread_cond_wait` and `pthread_cond_timedwait` are intentionally rejected under single-token scheduling.
- **128-bit atomics:** `__tsan_atomic128_*` shims exist (serialized with a spinlock to avoid `-latomic`), though `tests/test_atomics.cpp` currently exercises 8/16/32/64-bit widths only.
- **Platform:** Linux x86-64 / Clang 18 tested (`personality(ADDR_NO_RANDOMIZE)` and `llvm-symbolizer-18`).
- **One intermittent watchdog observation during early testing:** One `-O2` `demo_spsc` run aborted once at the 5s watchdog threshold in WSL2; six subsequent standalone `-O2` runs plus the full `-O1` and `-O2` `ctest` suites passed with bit-identical results. The watchdog diagnostic now includes `done_mask` alongside `token` and `last_pc`.

## Prior art

- **Predator** — Tongping Liu, Chen Tian, Ziang Hu, and Emery D. Berger, *PPoPP 2014* (compiler-instrumented false sharing prediction beyond a single run).
- **True vs false sharing classification** — Michel Dubois, Jonas Skeppstedt, Livio Ricciulli, Krishnan Ramamurthy, and Per Stenström, *The Detection and Elimination of Useless Misses in Multiprocessors*, *ISCA 1993*.
- **Linux `perf c2c`** — hardware cache-to-cache (HITM) sampling on real multi-core CPUs.

## Patent notice

Futurewei holds US patents related to predicting/detecting false sharing, including **US 9,547,599**, **US 9,678,883**, and **US 10,402,292**. This project is released under the MIT License for educational and research purposes; if you plan to use it commercially, review applicable patents with counsel first.

## License

MIT — see [LICENSE](LICENSE).
