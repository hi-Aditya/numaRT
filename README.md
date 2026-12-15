# NumaRT

Topology-aware parallel execution runtime (Linux, C++20). Design and plan: `docs/`.
Status: Phase 6 (final validation) complete except the T2 result set: the central question is **unanswered** (`docs/RESULTS.md`).
Defend-it notes for the ten quality items: `docs/DEFEND.md`.
Correctness has been validated on an emulated 2-node machine (T1, `scripts/t1/run_t1.sh`).
Benchmarks: `numart_bench` (`docs/BENCHMARK_PLAN.md` section 9), one-command T2 runner `scripts/run_t2.sh`.
No NUMA PERFORMANCE claim exists yet: emulated timing is meaningless and no real multi-node hardware (T2) has been used.

```sh
cmake -S . -B build -G Ninja && cmake --build build && ctest --test-dir build --output-on-failure
# sanitizers (separate build dirs):
cmake -S . -B build-asan -G Ninja -DNUMART_SANITIZE=address,undefined
cmake -S . -B build-tsan -G Ninja -DNUMART_SANITIZE=thread
./build/examples/topo_dump [--json]   # what numart sees on this machine
```
A test reported `SKIPPED` was **not** verified. This repo's NUMA-performance claims
require multi-node hardware; see `docs/ROADMAP.md` section 3.
