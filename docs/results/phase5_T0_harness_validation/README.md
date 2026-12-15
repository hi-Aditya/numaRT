# Phase 5 harness validation run (T0): NOT EVIDENCE

Produced by `numart_bench run --tier T0 --scale small --reps 7 --warmup 2` (RelWithDebInfo build) on the 2-vCPU, single-node KVM guest.
It exists to show that the harness runs end to end and produces the documented files
(21 cells, every checksum verified against the sequential reference, all C-vs-D rows
`not measured (single node)`, no placement comparison). The timings are those of a shared VM:
do not quote them, and in particular they say nothing about NUMA. Data sizes at `small`
scale are far below 4x LLC (see `size_ok` / `meta.txt`).

`summary.csv`, `comparisons.csv` and `placement_comparisons.csv` are a pure function of `raw.csv` and `meta.txt`:
`numart_bench summarize --out <this dir>` re-derives them and reports `IDENTICAL` for each (re-checked in Phase 6).
`docs/RESULTS.md` is generated from these files by `scripts/gen_results.py`.
