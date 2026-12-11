# 15-418 Heterogeneous MCU Scheduler

Workload- and Memory-Aware Scheduler for Heterogeneous Embedded MCU Cores (Infineon PSoC 6: Cortex-M4 + Cortex-M0+).

Jason Tang (`jasont2`) and Catherine Li (`catheri5`) · Fall 2026

- Website: https://jasontxfei.github.io/15418-mcu-scheduler/
- Final Report: [HTML](https://jasontxfei.github.io/15418-mcu-scheduler/final.html) · [PDF](https://jasontxfei.github.io/15418-mcu-scheduler/final.pdf)
- Milestone Report: [HTML](https://jasontxfei.github.io/15418-mcu-scheduler/milestone.html) · [PDF](https://jasontxfei.github.io/15418-mcu-scheduler/milestone.pdf)
- Proposal: [HTML](https://jasontxfei.github.io/15418-mcu-scheduler/proposal.html) · [PDF](https://jasontxfei.github.io/15418-mcu-scheduler/proposal.pdf)

## Repository Layout

- `docs/` — Project website, figures, proposal, milestone, and final report (`LaTeX`, `PDF`, `HTML`).
- `scheduler/shared/` — Dual-core C runtime, kernels (`FIR`, `Threshold`, `Reduce`, `FP32 Biquad`, `Insertion Sort`), IPC transport, and generated AOT schedule tables.
- `scheduler/proj_cm0p/`, `scheduler/proj_cm4/` — PSoC 6 Cortex-M0+ and Cortex-M4 firmware targets and on-device benchmark drivers.
- `scheduler/tests/` — Host C unit tests (`test_fir.c`, `test_ops.c`, `test_runtime_logic.c`).
- `scheduler/tools/` — Host AOT schedule compiler (`aot_compile.py`) and hardware measurement runners (`measure_*.py`).
- `scheduler/benchmarks/` — Captured PSoC 6 JSON/CSV benchmark datasets ([RUNTIME.md](scheduler/RUNTIME.md), [GREEDY.md](scheduler/GREEDY.md)).

## Build and Test

```sh
# Host unit tests (from scheduler/)
cc -std=c11 -Wall -Wextra -Werror -DMCU_HOST_TEST -Ishared tests/test_fir.c shared/fir.c -o /tmp/test_fir && /tmp/test_fir
cc -std=c11 -Wall -Wextra -Werror -DMCU_HOST_TEST -Ishared tests/test_ops.c shared/ops.c -o /tmp/test_ops && /tmp/test_ops
cc -std=c11 -Wall -Wextra -Werror -DMCU_HOST_TEST -Ishared tests/test_runtime_logic.c shared/runtime.c shared/fir.c shared/ops.c -lpthread -o /tmp/test_rt && /tmp/test_rt

# PSoC 6 dual-core firmware (APP_MODE = sequential | dispatch | greedy | runtime)
make build -j4 APP_MODE=runtime BENCH_OPT=-O2
```
