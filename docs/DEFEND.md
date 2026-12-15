# NumaRT: "defend it" notes

One section per item in the quality bar of the spec (§9). Each section has four parts:

- the claim
- why it holds
- which tests cover it, by test name
- what would falsify it

The design reasoning lives in `DESIGN.md`. Measured numbers are in `RESULTS.md`, and **no NUMA performance claim is made anywhere**
(no tier T2 data exists; see `RESULTS.md`).

## 1. Linux CPU affinity

**Claim.** The set of usable CPUs is exactly what `sched_getaffinity` says. Pinning is verified, never assumed.

- **Why it holds.** sysfs only annotates the permitted set with core, node and SMT information. It never adds CPUs. Offline CPUs in the mask are dropped.
  Each worker calls `sched_setaffinity` for one CPU. A failure throws (strict mode) or is reported in diagnostics (lenient mode). Workers read
  back their CPU with `getcpu`. The cgroup `cpu.max` limit only caps the *default* worker count.
- **Tests.**
  - `real_system_respects_narrowed_affinity`
  - `affinity_mask_narrower_than_sysfs`
  - `offline_cpu_in_mask_is_dropped`
  - `bad_explicit_affinity_throws`
  - `pinning_is_verified_and_tasks_run_on_their_assigned_cpu`
  - `pinned_workers_never_migrate_and_os_counters_survive_shutdown`
  - `strict_affinity_failure_throws_and_cleans_up`
  - `lenient_affinity_failure_is_reported_in_diagnostics_and_work_still_runs`
  - `plan_cgroup_limit_caps_only_the_default`
- **Falsifier.** A task observed running on a CPU outside its worker's planned CPU. A container whose mask changes after startup (the topology is a startup snapshot, a documented limit).

## 2. NUMA topology discovery

**Claim.** The topology is correct on well-formed systems and degrades to a smaller correct model on malformed ones. It never crashes and never invents NUMA structure.

- **Why it holds.** The parser is pure over an injectable sysfs root, so every failure mode is a unit test with a synthetic tree. Any contradiction
  (a CPU claimed by two nodes, a malformed node cpulist) collapses to one synthetic node, with a warning. A malformed distance row is dropped.
  A missing `/sys/devices/system/node` gives one synthetic node.
- **Tests.** The 38 `test_topology` cases, including:
  - `two_node_basic`
  - `sparse_cpu_and_node_ids`
  - `memory_only_node_is_kept_but_has_no_cpus`
  - `cpu_claimed_by_two_nodes_collapses`
  - `entirely_missing_sysfs_still_works_from_affinity`
  - `distance_rows_remapped_when_node_dropped`

  The same suites also pass inside the QEMU 2-node guest (`phase5_T1_qemu_2node_guest.log`), where discovery reads a real kernel's two-node sysfs.
- **Falsifier.** A real machine whose sysfs layout the parser mis-reads. Run `topo_dump` and compare it with `numactl -H` there. This is the first thing to do on a T2 machine.

## 3. First-touch memory placement

**Claim.** A page is placed on the node of the CPU that first *writes* it, unless a policy was applied before that touch. `NumaBuffer` applies
`mbind` before touching and reports the *measured* placement via `move_pages` (query mode), not the requested one.

- **Why it holds.** `mmap` gives untouched anonymous memory with no placement. A read maps the shared zero page, so only writes place pages. The
  buffer is never touched in its constructor. Failures of `mbind` fall back with a recorded reason, or throw in strict mode.
  Huge pages are off by default, because they would coarsen placement to 2 MiB.
- **Tests.**
  - `first_touch_places_on_the_toucher_node`
  - `bind_wins_over_first_touch_for_every_cpu_node_and_memory_node_pair`
  - `interleave_spreads_pages_evenly`
  - `policy_is_visible_through_get_mempolicy`
  - `injected_kernel_errors_fall_back_or_throw_without_leaking`
  - `huge_pages_are_disabled_by_default`

  The multi-node cases (`multinode_placement_actually_differs_by_node`) skip on one node and run for real in the T1 guest. T1 is emulated but the kernel's
  page-placement logic is real. The benchmark `firsttouch` command repeats the check, with a negative control, on the target machine.
- **Falsifier.** `placement_summary` disagreeing with `numastat -p`, or NUMA balancing migrating pages during a run. `meta.txt` records `numa_balancing`.

## 4. Per-worker task queues

**Claim.** Each worker owns a mutex-protected deque. The owner pops LIFO from the back, and thieves pop FIFO from the front. A thread holds at most one queue lock at a time and never runs a task while holding one.

- **Why it holds.** LIFO for the owner favours cache reuse. FIFO for thieves takes the oldest, typically largest, work. Locking one queue at a time rules out
  lock-order deadlock by construction. A mutex rather than a Chase–Lev deque is the scope decision, to be revisited only with profiling evidence
  (`PROFILE_PHASE3.md`).
- **Tests.**
  - `deque_push_pop_semantics`
  - `deque_owner_and_thieves_see_each_item_exactly_once`
  - `queue_lock_statistics_count_acquisitions`
  - `large_task_volume`
- **Falsifier.** A profile showing queue-lock contention dominating at the grains that matter. The T0 `empty` cell with grain 1 shows per-task cost, and it is the number to watch (see `RESULTS.md`).

## 5. Work-stealing correctness

**Claim.** Every submitted task runs exactly once, whatever the interleaving. Nothing is lost, duplicated or left behind at shutdown.

- **Why it holds.**
  - A task moves between queues only under the owning queue's lock.
  - `pending` is incremented before the push and decremented after the task state is destroyed, so `wait()` returning means the work is done and destroyed.
  - Shutdown is drain-only.
  - The submit-versus-shutdown handshake is Dekker-style: either the submit sees the shutdown and throws, or shutdown sees the pending task.
- **Tests.**
  - `heavy_stealing_all_work_from_one_queue_runs_every_task_exactly_once`
  - `executed_counters_conserve_for_every_policy`
  - `task_state_is_destroyed_before_wait_returns`
  - `submit_racing_shutdown_loses_no_accepted_task`
  - `steal_heavy_all_work_on_one_queue_exactly_once_under_perturbation`
  - `parallel_for_covers_every_index_exactly_once_for_many_shapes`
  - `parallel_for_racing_shutdown_never_returns_with_work_still_running`

  The stress tests use scheduling-point hooks that inject random yields and sleeps at the points that matter. Seeds come from `NUMART_STRESS_SEED_BASE`, so a failure is
  reproducible. All suites run under ASan, TSan and UBSan with both GCC and clang. Phase 2–5 mutation testing flipped ordering, counter and
  lock decisions, and every mutant was killed by a test (except one documented equivalent mutant in the benchmark code).
  The soak log (`phase6_soak.log`) records the randomized long run.
- **Falsifier.** Any failing seed. The soak prints a one-line reproduction command.

## 6. Local versus remote stealing

**Claim.** `TopologyAware` visits victims in groups, same node first, then remote nodes in increasing distance order. Within a group the start is uniformly random. A group is exhausted before the next is touched. Steals are classified (local, same-node, remote) by the *real* topology under every policy, so policies are compared on one metric.

- **Why it holds.** The victim order is a pure function of the topology (`detail/steal.hpp`), tested on random topologies. Balance wins over locality: an idle
  worker whose own node has nothing eventually crosses nodes, because the sweep continues to the next group.
- **Tests.**
  - `victim_order_topology_aware_same_node_first`
  - `victim_order_remote_nodes_ranked_by_distance_equal_distances_share_a_group`
  - `victim_order_properties_hold_on_random_topologies`
  - `steal_sweep_exhausts_same_node_victims_before_touching_remote_ones_and_takes_fifo`
  - `steal_sweep_start_is_uniform_within_a_group`
  - `steal_classification_follows_the_topology_not_the_policy`
  - `balance_wins_over_locality_when_the_only_idle_worker_is_remote`
  - `policy_none_keeps_idle_workers_asleep_even_if_foreign_queues_are_full`
- **What is *not* shown.** That this ordering is *beneficial*. That is hypothesis H3/H4 in `BENCHMARK_PLAN.md` and needs T2.
- **Falsifier.** On T2, no reduction in `remote_frac` or time for D versus C. That would be a valid, reportable result, not a bug.

## 7. Synchronization and wakeup correctness

**Claim.** No lost wakeup, no hang, no busy-wait while idle.

- **Why it holds.** The per-worker parker uses the Dekker pairing (the producer does push, then reads `sleeping`. The worker sets `sleeping`, then re-reads the queue size.
  All accesses are seq_cst, so at least one side sees the other). The notifier takes the parker mutex, which closes the window between the worker's recheck and its
  `wait`. There are no fences, only seq_cst operations and mutexes, which TSan understands. The full argument is in `DESIGN.md` §3.
- **Tests.**
  - `wakeup_one_task_at_a_time_never_hangs`
  - `parked_thieves_are_always_woken_for_work_stuck_behind_a_busy_worker`
  - `parked_workers_are_woken_to_steal_work_from_a_busy_worker`, with a negative control, `negative_control_without_stealing_the_same_scenario_cannot_finish_early`
  - `idle_workers_sleep_instead_of_spinning`
  - `shutdown_drains_pending_tasks`
  - `children_submitted_during_drain_still_run`
  - `wait_from_a_worker_throws_instead_of_deadlocking`

  A watchdog fails the test, with a diagnostic, instead of hanging the suite. Mutation testing removed the recheck and the notify, and both were caught.
- **Falsifier.** A hang under any seed or sanitizer.

## 8. Scheduling overhead

**Claim (limited).** The runtime's per-task cost is bounded and measured. Its structure (one global `pending` atomic, mutex deques) is known and stated.

- **Evidence.**
  - `PROFILE_PHASE3.md` and the two T0 probe runs under `results/`.
  - The `empty` workload (empty tasks at grain 1) and the compute grain sweep in `RESULTS.md`.
  - The harness measures A (sequential), B (shared-queue pool), B′, C, D and S on identical work, with checksums verified against A.
- **Honest limits.** All current numbers are from a shared 2-vCPU VM and are illustration only. The T0 numbers cannot support any claim about scaling at higher worker counts, where the global `pending`
  atomic is expected to matter (`DESIGN.md` §3 "Cost accepted in v1").
- **Falsifier.** On a many-core T2 machine, the scheduler's throughput curve flattening before the baseline pool's. The planned fix is sharding `pending`.

## 9. Memory bandwidth and locality

**Claim.** The benchmark *can* measure locality effects, and refuses to claim them when it cannot.

- **Why it holds.** The mechanism is as follows.
  - The `stream` and `random_*` workloads place data by an explicit policy (owner, single, interleave, first touch).
  - Placement is *measured* with `move_pages` per run (`placement_ok`, `page_drift`).
  - The locality metric `remote_frac` is computed from where each chunk ran versus where its pages are, so it needs no hardware counters.
  - `calibrate` measures local versus remote bandwidth and latency. It certifies asymmetry only if the ratios agree and the repetitions are stable.
    A noisy result is `INCONCLUSIVE`, not "measured". An emulator (T1) once printed "ASYMMETRY MEASURED" with a 1.88x run-to-run spread, which is why the noise veto exists.
  - Single node: C→D comparisons print `not measured (single node)` and the placement table is not produced.
  - Multi-node: `--tier` is mandatory and a calibration verdict is required, or rows are labelled `UNCALIBRATED`.
- **Tests.**
  - `single_node_never_yields_a_topology_comparison`
  - `verdict_follows_the_claim_rule`
  - `asymmetry_needs_agreement_or_a_large_effect`
  - `calibration_detects_corrupted_data_and_broken_chase_inputs`
  - `firsttouch_check_places_on_the_initialising_nodes_with_a_control`
  - `tally_counts_remote_only_when_home_differs_from_the_executing_node`
  - `segarray_covers_every_element_and_reports_measured_placement`
  - `poisoned_output_catches_a_scheduler_that_skips_stream_chunks`
- **Falsifier.** A T2 run in which calibration finds no asymmetry (then the machine, not the scheduler, is the problem), or in which `remote_frac` and time disagree.

## 10. Performance trade-offs

**Claim.** The central trade-off (locality versus balance) is stated as testable hypotheses (H1–H4 in `BENCHMARK_PLAN.md`), written before any measurement, with a claim rule fixed in advance.

- **The rule.**
  - A difference is claimed only if the 95% bootstrap CIs of the medians are disjoint **and** the time reduction is at least 5%.
  - Every other outcome is reported as "no measurable difference".
  - Interleaved randomized rounds spread host drift across configurations.
  - Extra rounds are added while the spread exceeds 3% MAD.
- **Known trade-offs of this implementation.**
  - Mutex deques cap scalability at tiny grains (accepted by the scope).
  - Strict same-node-first delays balancing across nodes (H4: D can lose to C. Whether it does, and where the crossover is, is exactly what T2 must answer).
  - One global `pending` counter.
  - One parking lot.
  - The topology is a startup snapshot.
- **Status.** H1 and H2 are measurable on any machine, but only illustrative T0 data exists. H3 and H4 are **untested**. The central question is **unanswered** until a T2 result set is committed.
- **Falsifier.** Any of H1–H4 failing is a valid result. A single-node run that appears to show a NUMA effect is a harness bug (the guards above exist to catch that).
