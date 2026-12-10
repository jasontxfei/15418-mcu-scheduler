# Heterogeneous Multi-Operation MCU Runtime & Policy Evaluation

This document describes the unified PSoC 6 dual-core task runtime (`APP_MODE=runtime`) and compares six execution policies—including an XLA-inspired **Ahead-of-Time (AOT) contention-aware static schedule compiler (`static_aot`)**—across 18 single- and multi-operation workloads, capability constraints, prediction-error stress tests, hardware FP32 vs. soft-float, organic data-dependent sorting, continuous overlap-save halo FIR, and `FIR -> Threshold -> Reduce` DAG pipelines at both **150/75 MHz** and **100/100 MHz**.

## 1. Operations, Per-Core Cost Calibration, and Bus Contention

In addition to exact integer `FIR` + continuous overlap-save halo (`shared/fir.{h,c}`), `shared/ops.{h,c}` implements:
- **Threshold (`RT_OP_THRESHOLD`)**: `output[n] = (input[n] >= threshold) ? 1U : 0U` from `int32_t` to `uint8_t` (`threshold_scalar` and 4×-unrolled ARMv6-M-safe `threshold_fast`).
- **Reduce (`RT_OP_REDUCE`)**: `mask_reduce_count` counts non-zero mask bytes across a contiguous `mask_buf` slice or all predecessor Threshold outputs (`pred_edges[]`) without breaking per-job 1-byte guard checks.
- **FP32 Biquad (`RT_OP_FP32_BIQUAD`)**: 2nd-order Butterworth low-pass IIR filter compiled with `-ffp-contract=off` so Cortex-M4 hardware FPv4-SP-D16 and Cortex-M0+ libgcc soft-float produce identical IEEE-754 bit patterns.
- **Insertion Sort (`RT_OP_SORT`)**: `sort_i16_to_i32` exercises organic *O(N)*–*O(N²)* data-dependent control flow across nearly-sorted, random, and reverse-sorted chunks.

Before running the workload matrix, M4 runs on-board calibration (3 warmups + 31 verified trials per point, Arm GCC 14.2.1 `-O2 -ffp-contract=off`, 38 calibration records) plus direct shared-SRAM bus contention measurements:

| Operation / Metric | 150/75 M4 (µs) | 150/75 M0+ (µs) | 150/75 M0+/M4 | 100/100 M4 (µs) | 100/100 M0+ (µs) | 100/100 M0+/M4 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| NOOP IPC wake (`wake_us`) | — | 8.00 | — | — | 7.40 | — |
| Per-claim lock/bookkeeping (`claim_us`) | 3.41 | — | — | 4.55 | — | — |
| FIR (64 samples, 8 taps) | 13.87 | 78.87 | 5.69× | 20.79 | 59.43 | 2.86× |
| FIR (64 samples, 32 taps) | 49.51 | 241.49 | 4.88× | 74.25 | 180.50 | 2.43× |
| FIR (256 samples, 8 taps) | 50.67 | 294.55 | 5.81× | 75.99 | 220.83 | 2.91× |
| FIR (256 samples, 32 taps) | 166.95 | 966.61 | 5.79× | 250.41 | 725.06 | 2.90× |
| Threshold (64 samples) | 4.29 | 14.06 | 3.28× | 6.42 | 11.24 | 1.75× |
| Threshold (256 samples) | 15.57 | 39.95 | 2.57× | 23.34 | 30.92 | 1.32× |
| Reduce (64 bytes) | 2.93 | 10.70 | 3.65× | 4.39 | 8.48 | 1.93× |
| Reduce (512 bytes) | 20.19 | 54.65 | 2.71× | 30.25 | 41.18 | 1.36× |
| **FP32 Biquad (64 samples)** | **11.05** | **1226.33** | **111.0×** | **16.56** | **932.36** | **56.3×** |
| **FP32 Biquad (256 samples)** | **43.09** | **4905.40** | **113.8×** | **64.62** | **3728.31** | **57.7×** |
| **Insertion Sort (64 random)** | **82.11** | **184.28** | **2.24×** | **123.16** | **136.60** | **1.11×** |
| **Contended M4 FIR(64, 32t) while M0+ runs FIR** | **54.95** | — | **+10.9%** | **83.85** | — | **+12.9%** |
| **Contended M4 FIR(64, 32t) while M0+ runs Threshold** | **57.18** | — | **+15.4%** | **83.35** | — | **+12.2%** |

## 2. Memory Accounting (`rt_shared_t` & Firmware Binaries)

`rt_shared` (`15,856` B, unchanged across all extensions) sits at `0x08043800` inside `.runtime_shared` (16 KiB limit):
- Data pools & FIR plans: `14,080` B (`fir_in[2048]`, `mid_buf[2080]`, `mask_buf[1056]`, `reduce_out[16]`, `plans[8]`)
- Job descriptors (`jobs[32]`): `1,152` B (`36` B/job)
- Queues, DAG edges, `live_refs`, control & guards: `624` B
- Compiled code sizes (`-O2 -ffp-contract=off`): M0+ `.text = 23,108 B <= 32 KiB`, M4 `.text = 30,888 B`, `aot_schedules.h = 2,448 B`.

## 3. Hardware Results (31 Timed Trials + Traces)

Every run executes 6 prechecks, 38 calibration records, `18 × 6 × 31` timed batches, and `18 × 5` traced batches — **5,074 verified batches and 84,197 verified jobs** per clock sweep, with zero errors (`rbench_error == 0`, `rworker_error == 0`) and verified causal ordering (`pred.end_tick <= succ.start_tick`) on all DAG traces.

### 3.1 Strongest Sequential Reference: 150 MHz M4-only vs 150/75 MHz Policies (µs, median of 31 trials)

| Workload | Jobs | M4-only (µs) | Greedy (µs / ×) | Static (µs / ×) | Steal (µs / ×) | Cost-Aware (µs / ×) | AOT Static (µs / ×) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `fir_32x64_t8` | 32 | **442.77** | 538.99 (0.82×) | 490.24 (0.90×) | 538.65 (0.82×) | 519.52 (0.85×) | 445.39 (0.99×) |
| `fir_32x64_t32` | 32 | 1583.25 | 1570.61 (1.01×) | 1543.35 (1.03×) | 1568.53 (1.01×) | 1585.72 (1.00×) | **1476.51 (1.07×)** |
| `fir_4x512_t16` | 4 | **692.80** | 1077.23 (0.64×) | 712.64 (0.97×) | 1078.96 (0.64×) | 701.31 (0.99×) | 700.39 (0.99×) |
| `fir_2x1024_t16` | 2 | **686.19** | 2093.57 (0.33×) | 701.92 (0.98×) | 2094.87 (0.33×) | 692.07 (0.99×) | 691.45 (0.99×) |
| `fir_32x1_t8` | 32 | **24.85** | 141.93 (0.18×) | 96.73 (0.26×) | 118.51 (0.21×) | 69.80 (0.36×) | 59.43 (0.42×) |
| `thresh_16x64` | 16 | **67.71** | 98.33 (0.69×) | 98.84 (0.69×) | 98.09 (0.69×) | 105.55 (0.64×) | 76.00 (0.89×) |
| `thresh_4x256` | 4 | 62.29 | 60.95 (1.02×) | 68.56 (0.91×) | 62.84 (0.99×) | 68.32 (0.91×) | **57.20 (1.09×)** |
| `fir_mixed_32_t32` | 32 | 1412.16 | 1326.76 (1.06×) | 1397.53 (1.01×) | 1393.67 (1.01×) | 1405.87 (1.00×) | **1280.44 (1.10×)** |
| `mixed_fir16_thresh16` | 32 | 859.17 | 870.20 (0.99×) | 845.51 (1.02×) | 811.65 (1.06×) | 891.28 (0.96×) | **800.63 (1.07×)** |
| `mixed_fir4_thresh8_coarse` | 12 | 731.72 | 1014.13 (0.72×) | 719.80 (1.02×) | 1213.08 (0.60×) | 730.15 (1.00×) | **700.59 (1.04×)** |
| `mixed_m4only_cap` | 16 | 773.00 | 759.57 (1.02×) | 767.43 (1.01×) | 761.93 (1.01×) | 784.56 (0.99×) | **745.60 (1.04×)** |
| `mixed_mispredicted` | 24 | 501.05 | 529.60 (0.95×) | 523.32 (0.96×) | 495.88 (1.01×) | 546.83 (0.92×) | **468.63 (1.07×)** |
| `dag_12ch_fir_thresh` | 24 | **345.27** | 422.32 (0.82×) | 396.13 (0.87×) | 467.32 (0.74×) | 458.97 (0.75×) | 349.07 (0.99×) |
| `dag_10ch_fir_thresh_reduce` | 21 | 564.36 | 646.01 (0.87×) | 595.32 (0.95×) | 594.28 (0.95×) | 667.49 (0.85×) | **554.45 (1.02×)** |
| `fp32_biquad_16x64` | 16 | **176.43** | 1245.47 (0.14×) | 219.03 (0.81×) | 1247.32 (0.14×) | 198.79 (0.89×) | 195.87 (0.90×) |
| `mixed_fp32_12_thresh_12` | 24 | 182.95 | 1243.60 (0.15×) | 200.92 (0.91×) | 211.03 (0.87×) | 238.77 (0.77×) | **165.51 (1.11×)** |
| `sort_data_dep_24x64` | 24 | 1383.32 | **1063.41 (1.30×)** | 1078.13 (1.28×) | 1179.19 (1.17×) | 1211.96 (1.14×) | 1128.23 (1.23×) |
| `fir_halo_stream_16x128` | 16 | 1327.33 | 1558.03 (0.85×) | 1298.01 (1.02×) | 1559.89 (0.85×) | 1326.04 (1.00×) | **1266.72 (1.05×)** |

### 3.2 Fixed-Clock Comparison: 100 MHz M4-only vs 100/100 MHz Policies (µs, median of 31 trials)

| Workload | M4-only 100 (µs) | Greedy 100/100 | Static 100/100 | Steal 100/100 | Cost-Aware 100/100 | AOT Static 100/100 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `fir_32x64_t8` | 664.11 | 670.99 (0.99×) | 654.55 (1.01×) | 669.17 (0.99×) | 722.29 (0.92×) | **598.83 (1.11×)** |
| `fir_32x64_t32` | 2374.83 | **1936.03 (1.23×)** | 2034.42 (1.17×) | 1938.35 (1.23×) | 2003.33 (1.19×) | 1979.01 (1.20×) |
| `fir_4x512_t16` | 1039.15 | 882.46 (1.18×) | 893.74 (1.16×) | 884.45 (1.17×) | 892.82 (1.16×) | **875.78 (1.19×)** |
| `fir_2x1024_t16` | **1029.23** | 1585.89 (0.65×) | 1052.10 (0.98×) | 1587.31 (0.65×) | 1037.55 (0.99×) | 1036.75 (0.99×) |
| `fir_32x1_t8` | **37.23** | 146.74 (0.25×) | 136.68 (0.27×) | 136.23 (0.27×) | 151.83 (0.25×) | 79.24 (0.47×) |
| `thresh_16x64` | 101.51 | 115.93 (0.88×) | 132.76 (0.76×) | 116.57 (0.87×) | 157.72 (0.64×) | **98.56 (1.03×)** |
| `thresh_4x256` | 93.38 | 72.57 (1.29×) | 84.71 (1.10×) | 74.54 (1.25×) | 81.90 (1.14×) | **66.66 (1.40×)** |
| `fir_mixed_32_t32` | 2118.19 | 1729.08 (1.23×) | 1863.86 (1.14×) | 1740.30 (1.22×) | 1788.73 (1.18×) | **1690.22 (1.25×)** |
| `mixed_fir16_thresh16` | 1288.71 | 1088.58 (1.18×) | 1130.17 (1.14×) | 1055.89 (1.22×) | 1119.69 (1.15×) | **1048.85 (1.23×)** |
| `mixed_fir4_thresh8_coarse` | 1097.53 | 894.93 (1.23×) | 934.53 (1.17×) | 930.32 (1.18×) | 956.82 (1.15×) | **882.56 (1.24×)** |
| `mixed_m4only_cap` | 1159.45 | 1122.26 (1.03×) | 1135.10 (1.02×) | 1130.21 (1.03×) | 1158.47 (1.00×) | **1103.09 (1.05×)** |
| `mixed_mispredicted` | 751.53 | **647.27 (1.16×)** | 693.87 (1.08×) | 649.61 (1.16×) | 767.81 (0.98×) | 805.19 (0.93×) |
| `dag_12ch_fir_thresh` | 517.84 | 515.33 (1.00×) | 547.36 (0.95×) | 585.01 (0.89×) | 617.62 (0.84×) | **470.41 (1.10×)** |
| `dag_10ch_fir_thresh_reduce` | 846.49 | 765.86 (1.11×) | 814.30 (1.04×) | 869.25 (0.97×) | 890.10 (0.95×) | **753.19 (1.12×)** |
| `fp32_biquad_16x64` | **264.59** | 951.64 (0.28×) | 327.97 (0.81×) | 956.70 (0.28×) | 297.88 (0.89×) | 293.64 (0.90×) |
| `mixed_fp32_12_thresh_12` | 274.36 | 952.72 (0.29×) | 276.27 (0.99×) | 1112.87 (0.25×) | 317.80 (0.86×) | **231.26 (1.19×)** |
| `sort_data_dep_24x64` | 2074.93 | 1279.68 (1.62×) | 1286.07 (1.61×) | **1234.53 (1.68×)** | 1359.83 (1.53×) | 1453.67 (1.43×) |
| `fir_halo_stream_16x128` | 1990.95 | 1942.46 (1.02×) | 1720.54 (1.16×) | 1946.63 (1.02×) | 1752.21 (1.14×) | **1676.39 (1.19×)** |

## 4. Offline Exact Check & Reproduction

`exact_additive_optimum()` matched On-MCU Static **1.0000×** on 14/16 independent workloads (`1.0073×` on `fir_mixed_32_t32`, `1.0584×` on `mixed_mispredicted`).

From `scheduler/`:
```sh
cc -std=c11 -O2 -ffp-contract=off -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -Ishared shared/fir.c tests/test_fir.c -o /tmp/test-fir && /tmp/test-fir
cc -std=c11 -O2 -ffp-contract=off -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -Ishared shared/ops.c tests/test_ops.c -o /tmp/test-ops && /tmp/test-ops
cc -std=c11 -O2 -ffp-contract=off -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -DMCU_HOST_TEST -Ishared shared/fir.c shared/ops.c shared/runtime.c tests/test_runtime_logic.c -lpthread -o /tmp/test-rt && /tmp/test-rt

python3 tools/aot_compile.py
python3 tools/measure_runtime.py --clock-mhz 150 --output /tmp/runtime-150
python3 tools/measure_runtime.py --clock-mhz 100 --output /tmp/runtime-100
```
