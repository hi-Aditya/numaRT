# Phase 5 harness validation run (T0): NOT EVIDENCE

`numart_bench run --scale small --reps 7 --warmup 2` on the 2-vCPU, single-node KVM guest.
It exists to show that the harness runs end to end and produces the documented files
(21 cells, every checksum verified against the sequential reference, all C-vs-D rows
`not measured (single node)`, no placement comparison). The timings are those of a shared VM:
do not quote them, and in particular they say nothing about NUMA. Data sizes at `small`
scale are far below 4x LLC (see `size_ok` / `meta.txt`).
