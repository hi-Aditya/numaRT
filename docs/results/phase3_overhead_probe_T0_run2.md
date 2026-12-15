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
| 1 | none | 240.54 | 0.83 | 1202.7 | 0/0 | 0 | 26341 | 63234 | 12.33% (352954 / 2863234) |
| 2 | none | 173.10 | 1.16 | 865.5 | 0/0 | 0 | 25797 | 78541 | 5.68% (163596 / 2878541) |
| 2 | random | 122.46 | 1.63 | 612.3 | 227379/0 | 890 | 10580 | 30269 | 2.91% (89027 / 3058538) |
| 2 | topology-aware | 116.63 | 1.71 | 583.1 | 169439/0 | 806 | 9458 | 26799 | 3.02% (90541 / 2997044) |
| 4 (oversub) | none | 103.33 | 1.94 | 516.7 | 0/0 | 0 | 17693 | 69482 | 2.19% (62850 / 2869482) |
| 4 (oversub) | random | 139.53 | 1.43 | 697.6 | 392202/0 | 6634 | 15024 | 44440 | 2.29% (74381 / 3243276) |
| 4 (oversub) | topology-aware | 125.96 | 1.59 | 629.8 | 367026/0 | 7565 | 15532 | 46620 | 2.51% (80934 / 3221211) |

## fan-out (1 worker spawns all tasks), 200000 items

| workers | policy | median ms | Mitems/s | ns/item | steals(same/remote) | failed steals | parks | empty sweeps | queue-lock contended / acquisitions |
|---|---|---|---|---|---|---|---|---|---|
| 1 | none | 17.05 | 11.73 | 85.2 | 0/0 | 0 | 7 | 14 | 0.00% (0 / 2800028) |
| 2 | none | 19.87 | 10.07 | 99.3 | 0/0 | 0 | 7 | 14 | 0.00% (0 / 2800028) |
| 2 | random | 205.71 | 0.97 | 1028.6 | 1390295/0 | 3 | 4951 | 12044 | 7.45% (313238 / 4202355) |
| 2 | topology-aware | 220.36 | 0.91 | 1101.8 | 1389937/0 | 3 | 7064 | 18067 | 7.39% (310983 / 4208021) |
| 4 (oversub) | none | 19.54 | 10.24 | 97.7 | 0/0 | 0 | 7 | 14 | 0.00% (0 / 2800028) |
| 4 (oversub) | random | 170.22 | 1.17 | 851.1 | 1370305/0 | 3831 | 19909 | 57399 | 3.26% (138043 / 4231549) |
| 4 (oversub) | topology-aware | 95.75 | 2.09 | 478.8 | 1339524/0 | 2244 | 8312 | 23763 | 1.62% (67480 / 4165545) |

## parallel_for grain=1, 200000 items

| workers | policy | median ms | Mitems/s | ns/item | steals(same/remote) | failed steals | parks | empty sweeps | queue-lock contended / acquisitions |
|---|---|---|---|---|---|---|---|---|---|
| 1 | none | 13.74 | 14.55 | 68.7 | 0/0 | 0 | 7 | 14 | 0.00% (0 / 2800014) |
| 2 | none | 51.29 | 3.90 | 256.5 | 0/0 | 0 | 13 | 27 | 0.00% (0 / 2800027) |
| 2 | random | 46.27 | 4.32 | 231.4 | 53/0 | 2 | 10 | 20 | 0.00% (64 / 2800075) |
| 2 | topology-aware | 39.55 | 5.06 | 197.7 | 36/0 | 4 | 7 | 15 | 0.00% (44 / 2800055) |
| 4 (oversub) | none | 38.77 | 5.16 | 193.9 | 0/0 | 0 | 15 | 39 | 0.00% (0 / 2800039) |
| 4 (oversub) | random | 39.65 | 5.04 | 198.3 | 144/0 | 9 | 18 | 45 | 0.00% (81 / 2800198) |
| 4 (oversub) | topology-aware | 39.59 | 5.05 | 197.9 | 139/0 | 12 | 18 | 46 | 0.00% (97 / 2800197) |

## parallel_for grain=4096, 10000000 items

| workers | policy | median ms | Mitems/s | ns/item | steals(same/remote) | failed steals | parks | empty sweeps | queue-lock contended / acquisitions |
|---|---|---|---|---|---|---|---|---|---|
| 1 | none | 2.81 | 3564.22 | 0.3 | 0/0 | 0 | 6 | 12 | 0.00% (0 / 57356) |
| 2 | none | 1.55 | 6463.49 | 0.2 | 0/0 | 0 | 14 | 28 | 0.00% (0 / 57372) |
| 2 | random | 1.50 | 6675.56 | 0.1 | 15/0 | 0 | 12 | 27 | 0.01% (5 / 57386) |
| 2 | topology-aware | 1.53 | 6540.57 | 0.2 | 11/0 | 0 | 10 | 24 | 0.01% (5 / 57379) |
| 4 (oversub) | none | 1.52 | 6592.01 | 0.2 | 0/0 | 0 | 26 | 54 | 0.00% (0 / 57398) |
| 4 (oversub) | random | 1.79 | 5597.37 | 0.2 | 79/0 | 0 | 19 | 46 | 0.03% (17 / 57469) |
| 4 (oversub) | topology-aware | 1.70 | 5881.36 | 0.2 | 78/0 | 0 | 15 | 34 | 0.03% (15 / 57456) |

## spin_sweeps ablation (2 workers, topology-aware)

| workload | spin_sweeps | median ms | ns/item | parks | steals | queue-lock contended |
|---|---|---|---|---|---|---|
| external-submit (1 producer thread) | 1 | 332.31 | 1661.6 | 353655 | 343083 | 4.30% |
| external-submit (1 producer thread) | 2 | 118.43 | 592.2 | 9783 | 218247 | 3.95% |
| external-submit (1 producer thread) | 16 | 83.50 | 417.5 | 1377 | 61189 | 1.01% |
| external-submit (1 producer thread) | 128 | 78.15 | 390.8 | 14 | 51448 | 0.97% |
| external-submit (1 producer thread) | 1024 | 75.39 | 377.0 | 0 | 78608 | 1.00% |
| fan-out (1 worker spawns all tasks) | 1 | 213.33 | 1066.7 | 7857 | 1384078 | 7.56% |
| fan-out (1 worker spawns all tasks) | 2 | 165.14 | 825.7 | 7858 | 1343132 | 8.83% |
| fan-out (1 worker spawns all tasks) | 16 | 165.63 | 828.2 | 4409 | 1388286 | 9.69% |
| fan-out (1 worker spawns all tasks) | 128 | 169.11 | 845.6 | 17 | 1399942 | 10.00% |
| fan-out (1 worker spawns all tasks) | 1024 | 176.81 | 884.1 | 6 | 1397704 | 9.29% |
