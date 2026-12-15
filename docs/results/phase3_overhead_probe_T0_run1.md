# overhead_probe

- kernel: Linux 6.18.44-fc-v1523
- compiler: GNU 13.3.0, build type: Release
- hypervisor: yes (virtual machine)
- permitted cpus: 2, physical cores: 2, NUMA nodes: 1 (numa info available)
- kernel.numa_balancing: 0, THP: always [madvise] never
- tasks per repetition: 200000, repetitions: 7 (1 warmup, not counted), statistic: median
- scope: scheduling overhead with EMPTY tasks only. Single NUMA node: no locality conclusion possible.

## external-submit (1 producer thread), 200000 items

| workers | policy | median ms | Mitems/s | ns/item | steals(same/remote) | failed steals | parks | empty sweeps | queue-lock contended / acquisitions |
|---|---|---|---|---|---|---|---|---|---|
| 1 | none | 249.13 | 0.80 | 1245.7 | 0/0 | 0 | 19208 | 44598 | 9.28% (264098 / 2844598) |
| 2 | none | 124.46 | 1.61 | 622.3 | 0/0 | 0 | 20646 | 60376 | 5.44% (155638 / 2860376) |
| 2 | random | 111.99 | 1.79 | 559.9 | 194148/0 | 1194 | 9746 | 27149 | 4.78% (144616 / 3022491) |
| 2 | topology-aware | 130.53 | 1.53 | 652.7 | 226666/0 | 1368 | 11630 | 32568 | 5.40% (165131 / 3060602) |
| 4 (oversub) | none | 74.34 | 2.69 | 371.7 | 0/0 | 0 | 13707 | 63137 | 2.47% (70658 / 2863137) |
| 4 (oversub) | random | 93.90 | 2.13 | 469.5 | 386854/0 | 6869 | 13730 | 41656 | 2.97% (96249 / 3235375) |
| 4 (oversub) | topology-aware | 113.36 | 1.76 | 566.8 | 472772/0 | 7887 | 15763 | 48075 | 3.31% (110123 / 3328734) |

## fan-out (1 worker spawns all tasks), 200000 items

| workers | policy | median ms | Mitems/s | ns/item | steals(same/remote) | failed steals | parks | empty sweeps | queue-lock contended / acquisitions |
|---|---|---|---|---|---|---|---|---|---|
| 1 | none | 17.98 | 11.12 | 89.9 | 0/0 | 0 | 7 | 14 | 0.00% (0 / 2800028) |
| 2 | none | 18.26 | 10.95 | 91.3 | 0/0 | 0 | 7 | 14 | 0.00% (0 / 2800028) |
| 2 | random | 214.02 | 0.93 | 1070.1 | 1395279/0 | 1 | 10816 | 26443 | 7.27% (307001 / 4221737) |
| 2 | topology-aware | 237.20 | 0.84 | 1186.0 | 1399840/0 | 5 | 9589 | 25086 | 6.93% (292703 / 4224945) |
| 4 (oversub) | none | 20.99 | 9.53 | 105.0 | 0/0 | 0 | 8 | 16 | 0.00% (0 / 2800030) |
| 4 (oversub) | random | 161.73 | 1.24 | 808.6 | 1379056/0 | 4047 | 18788 | 54244 | 3.51% (148532 / 4237359) |
| 4 (oversub) | topology-aware | 135.48 | 1.48 | 677.4 | 1399650/0 | 3499 | 12183 | 35801 | 3.81% (161511 / 4238965) |

## parallel_for grain=1, 200000 items

| workers | policy | median ms | Mitems/s | ns/item | steals(same/remote) | failed steals | parks | empty sweeps | queue-lock contended / acquisitions |
|---|---|---|---|---|---|---|---|---|---|
| 1 | none | 13.78 | 14.51 | 68.9 | 0/0 | 0 | 7 | 14 | 0.00% (0 / 2800014) |
| 2 | none | 42.12 | 4.75 | 210.6 | 0/0 | 0 | 13 | 27 | 0.00% (0 / 2800027) |
| 2 | random | 41.47 | 4.82 | 207.3 | 40/0 | 2 | 8 | 18 | 0.00% (46 / 2800060) |
| 2 | topology-aware | 44.65 | 4.48 | 223.2 | 37/0 | 1 | 7 | 18 | 0.00% (43 / 2800056) |
| 4 (oversub) | none | 44.58 | 4.49 | 222.9 | 0/0 | 0 | 24 | 50 | 0.00% (0 / 2800050) |
| 4 (oversub) | random | 44.51 | 4.49 | 222.6 | 142/0 | 4 | 19 | 46 | 0.00% (69 / 2800191) |
| 4 (oversub) | topology-aware | 44.65 | 4.48 | 223.3 | 155/0 | 3 | 21 | 49 | 0.00% (76 / 2800207) |

## parallel_for grain=4096, 10000000 items

| workers | policy | median ms | Mitems/s | ns/item | steals(same/remote) | failed steals | parks | empty sweeps | queue-lock contended / acquisitions |
|---|---|---|---|---|---|---|---|---|---|
| 1 | none | 2.76 | 3627.58 | 0.3 | 0/0 | 0 | 0 | 0 | 0.00% (0 / 57344) |
| 2 | none | 1.57 | 6376.20 | 0.2 | 0/0 | 0 | 14 | 28 | 0.00% (0 / 57372) |
| 2 | random | 1.59 | 6299.59 | 0.2 | 17/0 | 0 | 13 | 27 | 0.01% (6 / 57388) |
| 2 | topology-aware | 1.59 | 6284.79 | 0.2 | 11/0 | 0 | 11 | 22 | 0.01% (3 / 57377) |
| 4 (oversub) | none | 2.20 | 4541.72 | 0.2 | 0/0 | 0 | 27 | 54 | 0.00% (0 / 57398) |
| 4 (oversub) | random | 1.82 | 5505.53 | 0.2 | 85/0 | 2 | 23 | 54 | 0.05% (31 / 57485) |
| 4 (oversub) | topology-aware | 1.79 | 5589.44 | 0.2 | 73/0 | 1 | 18 | 40 | 0.03% (20 / 57458) |

