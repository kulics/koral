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

| case | what it measures | guards |
|---|---|---|
| spawn_join | 10k virtual-thread spawns + batch join (LatchGate / WaitGroup) | issue 10 (per-group stack cache) |
| park_unpark | 20k rendezvous handoffs across two OS-thread groups | issues 5/7 (per-group locks, per-carrier wakeup) |
| mutex_contended | 8 threads x 200k lock/increment/unlock | issue 8 (spin/steal/handoff mutex) |
| tcp_echo 1k x50 | 1000 concurrent loopback echo conns x 50 msgs | issue 9 (IO wakeup fairness) |
| tcp_echo 10k x50 | 10000 conns — the scale half | issues 6/9 (reactor scale) |
| taskpool w=1..cores | 20k LCG-burn items on a W-station TaskPool | scaling claim of the whole batch |

`tcp_echo` and `taskpool_scale` take argv (`conns msgs` / `workers`); the
runner emits one row per setting.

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
