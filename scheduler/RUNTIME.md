# Heterogeneous Multi-Operation MCU Runtime & Policy Evaluation

This document describes the unified PSoC 6 dual-core task runtime (`APP_MODE=runtime`) and compares five execution policies across 14 single- and multi-operation workloads, capability constraints, prediction-error stress tests, and `FIR -> Threshold -> Reduce` DAG pipelines at both **150/75 MHz** and **100/100 MHz**.

## 1. Operations and Per-Core Cost Calibration

In addition to exact integer `FIR` (`shared/fir.{h,c}`), `shared/ops.{h,c}` adds two deterministic integer operations:
- **Threshold (`RT_OP_THRESHOLD`)**: `output[n] = (input[n] >= threshold) ? 1U : 0U` from `int32_t` to `uint8_t` (`threshold_scalar` and 4×-unrolled ARMv6-M-safe `threshold_fast`).
- **Reduce (`RT_OP_REDUCE`)**: `mask_reduce_count` counts non-zero mask bytes across either a contiguous `mask_buf` slice or all predecessor Threshold outputs (`pred_edges[]`) without breaking per-job 1-byte guard checks.

Before running the workload matrix, M4 runs on-board calibration (3 warmups + 31 verified trials per point, Arm GCC 14.2.1 `-O2`) to select the fastest verified kernel per core (`fir_kernels = [1, 1]`, `thresh_kernels = [1, 1]`), measure NOOP IPC wake (`RT_OP_NOOP` on M0+) and per-job claim/lock cost (16 M4-only `GREEDY` NOOPs), and fit linear per-core cost models:

| Operation / Metric | 150/75 M4 (µs) | 150/75 M0+ (µs) | 150/75 M0+/M4 | 100/100 M4 (µs) | 100/100 M0+ (µs) | 100/100 M0+/M4 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| NOOP IPC wake (`wake_us`) | — | 8.01 | — | — | 7.45 | — |
| Per-claim lock/bookkeeping (`claim_us`) | 3.57 | — | — | 4.69 | — | — |
| FIR (64 samples, 8 taps) | 13.77 | 78.61 | 5.71× | 20.65 | 59.17 | 2.87× |
| FIR (64 samples, 32 taps) | 49.41 | 241.25 | 4.88× | 74.11 | 180.14 | 2.43× |
| FIR (256 samples, 8 taps) | 50.57 | 294.29 | 5.82× | 75.85 | 220.69 | 2.91× |
| FIR (256 samples, 32 taps) | 166.85 | 966.37 | 5.79× | 250.27 | 724.70 | 2.90× |
| Threshold (64 samples) | 4.28 | 13.96 | 3.27× | 6.40 | 11.11 | 1.73× |
| Threshold (256 samples) | 15.56 | 39.84 | 2.56× | 23.32 | 30.79 | 1.32× |
| Reduce (64 bytes) | 2.92 | 10.70 | 3.66× | 4.37 | 8.50 | 1.95× |
| Reduce (512 bytes) | 20.18 | 54.35 | 2.69× | 30.24 | 41.23 | 1.36× |

**Key takeaway:** On DSP-accelerated `FIR`, M4 (`SMLADX`) is **2.4–2.9×** faster at equal 100 MHz clocks and **4.9–5.8×** faster at 150/75 MHz. On memory/comparison-bound `Threshold` and `Reduce`, the gap narrows to **1.32–1.36×** at 100/100 MHz (**2.56–2.69×** at 150/75 MHz), creating genuine heterogeneous affinity between operation types.

## 2. Policies and Bounded Runtime Architecture

All five policies share the bounded `rt_shared_t` structure in `shared/runtime.{h,c}`:
- **`m4_only` (`RT_POLICY_M4_ONLY`)**: Direct topological M4 loop with zero locks, zero IPC wake, and zero per-job state updates inside the timer (strongest sequential reference).
- **`greedy` (`RT_POLICY_GREEDY`)**: First-available worker claims lowest-index eligible bit in `ready_mask` under IPC lock channel 9.
- **`static` (`RT_POLICY_STATIC`)**: Profiled weighted static assignment computed on M4 inside batch timing. Independent jobs are ordered by descending `max(est_M4, est_M0)` (ties by ID); DAG jobs are ordered by descending upward critical-path rank. Assigns each job to the eligible core minimizing `max(core_avail, pred_ready) + est_core + coord` (ties to M4), skips waking M0+ if M0+ receives no jobs, and executes per-core lists with **zero claim locks** (`0/0` locks on independent batches).
- **`steal` (`RT_POLICY_STEAL`)**: Bounded per-core deques (`queue_items[2][32]`), seeded 50/50 across M0+-eligible ready jobs (M4-only jobs placed on M4) without a cost model. Workers pop from the front of their own deque and steal eligible jobs from the back of the peer deque under IPC lock channel 9.
- **`cost_aware` (`RT_POLICY_COST_AWARE`)**: Precomputes 32-bit M0+/M4 speed ratios on M4, runs an O(n) skip-offload gate + two-cursor simulation (accounting for `wake_cost_ticks` and `claim_cost_ticks`) to drop into a zero-lock M4 fast-path when offloading cannot beat solo M4, and otherwise routes high-ratio (FIR / critical-path) jobs to M4 and low-ratio (Threshold) jobs to M0+ with a live M4-remaining straggler guard.

DAG edges track `remaining_deps` for readiness and `live_refs` per producer buffer; every completed batch asserts `live_refs[j] == 0` and `remaining_deps == 0`.

## 3. Memory Accounting (`rt_shared_t` and ELF Sections)

`rt_shared` is placed at `0x08043800` in `.runtime_shared` (16 KiB limit, unmodified linker scripts):

| Component | Bytes | Notes |
| --- | ---: | --- |
| `fir_in[2048]`, `mid_buf[2080]`, `mask_buf[1056]`, `reduce_out[16]`, `plans[8]` | 14,080 | Application sample/output pools, poison guards, and reusable FIR plans |
| `jobs[32]` (`36` bytes/job) | 1,152 | Bounded job descriptors, estimates, states, and trace ticks |
| Control, `edges[64]`, `pred_edges[64]`, `live_refs`, `queue_items[2][32]`, ranks | 624 | Pure scheduler/queue/DAG state (`1,776` B combined with descriptors) |
| **Total `rt_shared_t`** | **15,856** | **Fits inside 16,384 B (`0x4000`) `.runtime_shared`** |

From the `APP_MODE=runtime` (`-O2`) build (`arm-none-eabi-size` / linker summary):
- `proj_cm0p.elf`: `.text = 18,416 B` (32 KiB flash cap), `.data = 912 B`, `.bss = 704 B`.
- `proj_cm4.elf`: `.text = 23,540 B`, `.data = 1,028 B`, `.bss = 105,892 B` (all benchmark verification references, trial records, and trace buffers live in M4 private `.bss`, separate from runtime overhead).

## 4. Hardware Results (31 Timed Trials + Traces)

Every run executes 5 prechecks, 30 calibration records, `14 × 5 × 31` timed batches, and `14 × 4` traced batches — **3,470 verified batches and 55,772 verified jobs** per clock sweep, with zero errors (`rbench_error == 0`, `rworker_error == 0`) and verified causal ordering (`pred.end_tick <= succ.start_tick`) on all DAG traces.

### 4.1 Strongest Sequential Reference: 150 MHz M4-only vs 150/75 MHz Policies (µs, median of 31 trials)

| Workload | Jobs | M4-only (µs) | Greedy (µs / ×) | Static (µs / ×) | Steal (µs / ×) | Cost-Aware (µs / ×) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `fir_32x64_t8` | 32 | 440.08 | 538.96 (0.82×) | 489.07 (0.90×) | 537.91 (0.82×) | 516.95 (0.85×) |
| `fir_32x64_t32` | 32 | 1580.56 | 1569.51 (1.01×) | **1541.67 (1.03×)** | 1568.79 (1.01×) | 1582.69 (1.00×) |
| `fir_4x512_t16` | 4 | **692.91** | 1077.27 (0.64×) | 711.49 (0.97×) | 1079.11 (0.64×) | 700.65 (0.99×) |
| `fir_2x1024_t16` | 2 | **686.49** | 2093.51 (0.33×) | 700.88 (0.98×) | 2095.03 (0.33×) | 691.56 (0.99×) |
| `fir_32x1_t8` | 32 | **21.83** | 142.13 (0.15×) | 95.39 (0.23×) | 115.17 (0.19×) | 67.15 (0.33×) |
| `thresh_16x64` | 16 | **67.41** | 99.15 (0.68×) | 99.51 (0.68×) | 98.48 (0.68×) | 106.12 (0.64×) |
| `thresh_4x256` | 4 | 62.23 | 62.53 (1.00×) | 68.97 (0.90×) | 64.49 (0.96×) | 69.92 (0.89×) |
| `fir_mixed_32_t32` | 32 | 1409.53 | **1327.88 (1.06×)** | 1396.12 (1.01×) | 1392.32 (1.01×) | 1401.44 (1.01×) |
| `mixed_fir16_thresh16` | 32 | 857.76 | 871.16 (0.98×) | 844.64 (1.02×) | **812.60 (1.06×)** | 891.13 (0.96×) |
| `mixed_fir4_thresh8_coarse` | 12 | 731.67 | 1014.89 (0.72×) | **720.08 (1.02×)** | 1212.39 (0.60×) | 730.37 (1.00×) |
| `mixed_m4only_cap` | 16 | 772.55 | **760.43 (1.02×)** | 767.00 (1.01×) | 762.76 (1.01×) | 785.59 (0.98×) |
| `mixed_mispredicted` | 24 | 499.80 | 529.57 (0.94×) | 522.39 (0.96×) | **495.99 (1.01×)** | 547.77 (0.91×) |
| `dag_12ch_fir_thresh` | 24 | **344.32** | 421.00 (0.82×) | 397.83 (0.87×) | 467.03 (0.74×) | 457.48 (0.75×) |
| `dag_10ch_fir_thresh_reduce` | 21 | **563.59** | 654.92 (0.86×) | 593.55 (0.95×) | 591.72 (0.95×) | 667.29 (0.84×) |

### 4.2 Fixed-Clock Comparison: 100 MHz M4-only vs 100/100 MHz Policies (µs, median of 31 trials)

Speedups in parentheses below are **fixed-clock** (`M4_only_100 / parallel_100`); note that none of the 100/100 MHz parallel runs beat the **strongest sequential reference** (`M4_only_150`, e.g., `1541.67 µs` vs `1936.31 µs` on `fir_32x64_t32`). Both columns are preserved in [benchmarks/runtime-summary.csv](benchmarks/runtime-summary.csv).

| Workload | M4-only 100 (µs) | Greedy 100/100 | Static 100/100 | Steal 100/100 | Cost-Aware 100/100 |
| --- | ---: | ---: | ---: | ---: | ---: |
| `fir_32x64_t8` | 659.93 | 672.29 (0.98×) | **652.32 (1.01×)** | 667.98 (0.99×) | 721.43 (0.91×) |
| `fir_32x64_t32` | 2370.65 | 1937.04 (1.22×) | 2032.27 (1.17×) | **1936.31 (1.22×)** | 2001.49 (1.18×) |
| `fir_4x512_t16` | 1039.17 | **883.25 (1.18×)** | 893.79 (1.16×) | 885.39 (1.17×) | 893.86 (1.16×) |
| `fir_2x1024_t16` | **1029.55** | 1586.47 (0.65×) | 1050.84 (0.98×) | 1588.15 (0.65×) | 1036.91 (0.99×) |
| `fir_32x1_t8` | **32.65** | 147.22 (0.22×) | 134.86 (0.24×) | 132.75 (0.25×) | 100.38 (0.33×) |
| `thresh_16x64` | **101.06** | 116.76 (0.87×) | 133.50 (0.76×) | 118.85 (0.85×) | 158.42 (0.64×) |
| `thresh_4x256` | 93.29 | **73.80 (1.26×)** | 84.79 (1.10×) | 76.20 (1.22×) | 84.33 (1.11×) |
| `fir_mixed_32_t32` | 2114.09 | 1754.81 (1.20×) | 1873.18 (1.13×) | **1740.65 (1.21×)** | 1787.85 (1.18×) |
| `mixed_fir16_thresh16` | 1286.45 | 1088.43 (1.18×) | 1129.48 (1.14×) | **1056.55 (1.22×)** | 1123.37 (1.15×) |
| `mixed_fir4_thresh8_coarse` | 1097.31 | **896.45 (1.22×)** | 934.41 (1.17×) | 930.94 (1.18×) | 957.38 (1.15×) |
| `mixed_m4only_cap` | 1158.63 | **1123.65 (1.03×)** | 1134.65 (1.02×) | 1131.00 (1.02×) | 1159.46 (1.00×) |
| `mixed_mispredicted` | 749.51 | 647.86 (1.16×) | 693.10 (1.08×) | **647.64 (1.16×)** | 768.18 (0.98×) |
| `dag_12ch_fir_thresh` | **516.30** | 516.32 (1.00×) | 547.19 (0.94×) | 585.06 (0.88×) | 614.73 (0.84×) |
| `dag_10ch_fir_thresh_reduce` | 845.20 | **766.17 (1.10×)** | 812.87 (1.04×) | 868.57 (0.97×) | 890.20 (0.95×) |

### 4.3 Offline Exact Additive-Model Check for Static (150/75 MHz)

For the 12 independent workloads, offline exact enumeration on the Mac (`exact_additive_optimum` in `tools/measure_runtime.py`) matched Static's additive-model makespan **1.0000×** on 10 of 12 cases, **1.0068×** on `fir_mixed_32_t32` (`1104.56 µs` vs `1097.08 µs`), and **1.0588×** on `mixed_mispredicted` (`401.23 µs` vs `378.96 µs` on the perturbed inputs).

## 5. Interpretation: When Scheduling Helps and When It Loses

1. **Coarse straggler avoidance (`fir_4x512_t16`, `fir_2x1024_t16`, `mixed_fir4_thresh8_coarse`):** Blind work-first policies (`greedy` and `steal`) let M0+ claim a 1024-sample FIR job (~1,900 µs at 75 MHz) and slow down to **0.33×** (`2093 µs` vs `686 µs`). `static` and `cost_aware` keep those coarse FIRs on M4 (`700.88 µs` and `691.56 µs`), and on `mixed_fir4_thresh8_coarse` `static` offloads the 8 Threshold jobs to M0+ (`m4/m0 = 4/8`, `168.9 µs` overlap) to beat M4-only at **1.02×** while `greedy` (`0.72×`) and `steal` (`0.60×`) lose badly.
2. **Mixed-operation affinity & prediction error (`mixed_fir16_thresh16`, `mixed_mispredicted`):** At 150/75 MHz, `steal` hits **1.06×** on `mixed_fir16_thresh16` (`812.60 µs`) and **1.01×** on `mixed_mispredicted` (`495.99 µs`, beating `static`'s `522.39 µs` under 4× estimation errors) because it seeds M0+ with the back half (the Threshold jobs) for only `~9 µs` setup cost, whereas `static` spends `~37 µs` planning and `cost_aware` pays both `~42 µs` setup/sorting and `16/18` dynamic lock acquisitions.
3. **Skip-offload gating on tiny jobs (`fir_32x1_t8`):** All parallel policies lose to `21.83 µs` direct M4 on 32 1-sample jobs, but `cost_aware`'s O(n) skip gate exits early (`skip=True`, `0/0` locks, `0` M0+ jobs) and finishes in `67.15 µs` — over **2× faster** than `greedy` (`142.13 µs`).
4. **Small-work DAGs (`dag_12ch_fir_thresh`, `dag_10ch_fir_thresh_reduce`):** At 150/75 MHz, total M4 sequential work is `344 µs` and `564 µs`, so `40–62 µs` planning plus dependency-unlock locking exceeds the overlap savings of a 5.8× slower M0+ (`0.87×` and `0.95×` best parallel). At equal 100/100 MHz clocks (`2.9×` FIR ratio, `1.7×` Threshold ratio), `greedy` (`1.10×`) and `static` (`1.04×`) beat 100 MHz M4-only on `dag_10ch_fir_thresh_reduce`.

## 6. Reproduction

From `scheduler/`:
```sh
# Host unit tests (FIR, Threshold/Reduce, and dual-thread runtime logic)
cc -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -Ishared shared/fir.c tests/test_fir.c -o /tmp/test-fir && /tmp/test-fir
cc -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -Ishared shared/ops.c tests/test_ops.c -o /tmp/test-ops && /tmp/test-ops
cc -DMCU_HOST_TEST -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -Ishared shared/fir.c shared/ops.c shared/runtime.c tests/test_runtime_logic.c -lpthread -o /tmp/test-rt && /tmp/test-rt

# Live PSoC 6 hardware sweeps via KitProg3
python3 tools/measure_runtime.py --clock-mhz 150 --output /tmp/runtime-150
python3 tools/measure_runtime.py --clock-mhz 100 --output /tmp/runtime-100
```
