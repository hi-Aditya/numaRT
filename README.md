# NumaRT

Topology-aware parallel execution runtime (Linux, C++20). Design and plan: `docs/`.
Status: Phase 2 (worker runtime, no stealing yet) complete; see `docs/ROADMAP.md`.

```sh
cmake -S . -B build -G Ninja && cmake --build build && ctest --test-dir build --output-on-failure
# sanitizers (separate build dirs):
cmake -S . -B build-asan -G Ninja -DNUMART_SANITIZE=address,undefined
cmake -S . -B build-tsan -G Ninja -DNUMART_SANITIZE=thread
./build/examples/topo_dump [--json]   # what numart sees on this machine
```
A test reported `SKIPPED` was **not** verified. This repo's NUMA-performance claims
require multi-node hardware; see `docs/ROADMAP.md` section 3.
