# Concurrency regression line

Same-workload **Koral vs Go** pairs for the concurrency runtime. This is the
regression line for the scheduler/lock/IO work (the 2026-12 concurrency
batches): run it before and after a runtime change and read the `koral
speedup` column — a ratio move is the claim, an absolute time is not (wall
times are session-bound).

Go is the only comparison language on purpose: its goroutine model is the
closest mainstream peer to Koral's virtual threads (shared memory, cheap
spawn, channel/condvar sync). Swift's structured concurrency and Rust's
runtime choice (tokio etc.) answer different questions; `../cases/` keeps
those rows for sequential work.

## Cases

| case | core budget | what it measures | guards |
|---|---|---|---|
| spawn_join 1core | 1 | 10k lightweight bodies create+run+destroy (serial) | issue 10 (per-group stack slabs + slot reuse) |
| fanout 10k | cores | idiomatic fan-out: TaskPool items vs goroutines | the M:N claim |
| park_unpark | 2 | 20k rendezvous handoffs across two OS-thread groups | issues 5/7 (per-group locks, per-carrier wakeup) |
| mutex_contended | 8 | 8 threads x 200k lock/increment/unlock | issue 8 (spin/steal/handoff mutex) |
| tcp_echo 1k x50 | cores | 1000 concurrent loopback echo conns x 50 msgs | issue 9 (IO wakeup fairness) |
| tcp_echo 10k x50 | cores | 10000 conns — the scale half | issues 6/9 (reactor scale) |
| taskpool w=1..cores | w | 20k LCG-burn items on a W-station TaskPool | scaling claim of the whole batch |

`tcp_echo` and `taskpool_scale` take argv (`conns msgs` / `workers`); the
runner emits one row per setting.

## Parity contract (2026-12-05)

Every row states its **core budget** and both sides honor it. Koral's
`run_concurrent_task` bodies never migrate and run cooperatively inside one
group -- pitting them against Go's migratable, preemptible goroutines across
all cores measured nothing (the first draft of spawn_join was exactly that
mistake). The rules:

- **spawn_join 1core** is machinery cost: one core on both sides (Go pins
  `GOMAXPROCS(1)`; a Koral group is inherently one core). Fan-out parallelism
  is a different claim and lives in `fanout`.
- **fanout / tcp_echo** compare each language's *idiomatic* M:N shape at the
  same core budget: Koral work items on a TaskPool of `available_parallelism()`
  stations (parked items release their station), Go goroutine-per-unit over
  the same GOMAXPROCS.
- **park_unpark / mutex_contended / taskpool_scale** were already same-shape
  (a 2-party rendezvous is serial in any model; 8 real threads on both sides;
  worker pool vs worker pool).
- `tcp_echo` ramps connections through a 64-wide connect window with dial
  retry on both sides: a full-blast connect storm overflows the listener
  backlog and Windows refuses connections outright, which measures the
  backlog, not the echo path.

## What the line currently says (2026-12-05, loaded arm64 macOS, ratios only)

The slab/body-list A/B still holds: 10k serial `spawn_join` moved from
176.94ms to 24.27ms (**7.29x**), about 2.4µs/body. The later TaskPool A/B
used the committed tree before this optimization as its control: `fanout`
moved from 73.34ms to 35.53ms (**2.06x**). `taskpool_scale` moved
102.98→83.41ms at w=1 (**1.23x**), 67.33→48.70ms at w=2 (**1.38x**),
49.19→24.43ms at w=4 (**2.01x**), and 127.38→14.56ms at w=12 (**8.75x**).
The w12 collapse was the shared queue/tracker hot path, not slab reuse.

For the detached TaskPool item-path regression, `fanout` was rerun in the same
Linux session as a best-of-3 A/B. The commit-state control that built public
`Task` + `Thread` state and immediately detached took **288.12 ms**; the
low-level detached `spawn_concurrent` path took **233.32 ms** (about **19%**
lower). Both emitted checksum `100000000`. This is the expected wall-time
direction only, not a portable gate. The structural claim is exact: a submitted
item retains its one public `PoolThreadStorage`, but no longer allocates a
second execution-side Task builder, ThreadCompletion, CancellationState,
Thread handle, or AtomicInt.
After the independent Block transient field moved the element offset to 24B,
the same best-of-3 `fanout` run still emitted checksum `100000000` and measured
**214.62 ms**, so the +8B Block footprint did not regress the TaskPool path.

In the final same-window Koral-vs-Go run, `spawn_join` is 22.06ms vs
5.23ms (`0.24x`), while `fanout` is 34.62ms vs 1.83ms (`0.05x`; the
ultra-light body still pays one true-stack body per item). The heavier
`taskpool_scale` now clears Go at every station row: w=1 89.21ms vs
116.25ms (`1.30x`), w=2 45.58ms vs 59.17ms (`1.30x`), w=4 24.63ms vs
30.52ms (`1.24x`), and w=12 13.06ms vs 14.62ms (`1.12x`).
`mutex_contended` remains faster than Go (`4.98x`); `park_unpark` is
101.98ms vs 4.10ms (`0.04x`) and is a separate scheduler concern.

The local Go `tcp_echo 1k x50` process reset a loopback peer at scale, so that
row is not a valid claim from this window; its prior application-shape result
is intentionally not replaced with the failed run.

## Workload parity

Same contract as `../README.md`: identical inputs and work per language,
checksum on the RESULT line (`RESULT <checksum> <elapsed-ns>`) and the runner
flags a row when the two checksums disagree. Specifically:

- Every workload size is a named constant shared by both sources.
- The `taskpool_scale` burn is one LCG (multiplier 1103515245, mod 2^31) with
  per-item seeds — arithmetic fits signed 64-bit in both languages, and the
  checksum is an order-independent atomic sum so parallel scheduling cannot
  change it.
- Framing is identical where streams are involved (`ReadFull` semantics on
  both sides of the echo).
- Koral uses its idiomatic join (LatchGate / `Thread.wait` / `TaskPool.wait`)
  and Go its own (WaitGroup / channel close) — the join style is part of what
  is being compared.

## Running

    benchmarks/concurrency/run.sh              # build both languages, best-of-3
    RUNS=5 benchmarks/concurrency/run.sh       # more repetitions
    KORALC=path/to/koralc benchmarks/concurrency/run.sh

Requirements: `go` and a `koralc` (default `bin/compiler/koralc`, built by
`scripts/verify.sh` step 2, or any koralc via `KORALC=`).

These rows are **not** verify-chain gates — wall times are session-bound
(same policy as `../ab/`). The deterministic claims they quantify are pinned
in `tests/` and `tests/runtime-cases/`; this suite tells you how much a
change that passed those pins moved the numbers.
