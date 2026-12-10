// Matched sequential/first-available-worker FIR comparison with traces.
#if MCU_GREEDY_BENCHMARK
#include "cy_pdl.h"
#include "cybsp.h"
#include "greedy_batch.h"

#define CASES 25U
#define MODES 5U
#define TRIALS 31U
#define POISON 0x13572468
#define FIR_TIMER_HW TCPWM0
#define FIR_TIMER_COUNTER 0U
#define FIR_TIMER_CLOCK PCLK_TCPWM0_CLOCKS0
#define FIR_TIMER_DIV_TYPE CY_SYSCLK_DIV_16_BIT
#define FIR_TIMER_DIV_NUM 0U

typedef struct {
  uint32_t case_id;
  uint32_t mode;
  uint32_t jobs;
  uint32_t total_samples;
  uint32_t samples;
  uint32_t taps;
  uint32_t m4_kernel;
  uint32_t m0_kernel;
  uint32_t trials;
  uint32_t verified;
  uint32_t ticks[TRIALS];
  uint32_t m4_jobs[TRIALS];
  uint32_t m0_jobs[TRIALS];
} GreedyResult;

typedef struct {
  uint32_t case_id;
  uint32_t jobs;
  uint32_t elapsed;
  uint32_t overlap;
  uint32_t m4_kernel;
  uint32_t m0_kernel;
  uint32_t m4_jobs;
  uint32_t m0_jobs;
  // samples, taps, owner, claims, start_tick, end_tick relative to batch_start.
  uint32_t timeline[BATCH_MAX_JOBS][6];
} GreedyTrace;

volatile uint32_t gbench_status = 0U;
volatile uint32_t gbench_error = 0U;
volatile uint32_t gbench_core_clock_hz = 0U;
volatile uint32_t gbench_timer_clock_hz = 0U;
volatile uint32_t gbench_timer_ready = 0U;
volatile uint32_t gbench_record_words = sizeof(GreedyResult) / 4U;
volatile uint32_t gbench_trace_words = sizeof(GreedyTrace) / 4U;
volatile uint32_t gbench_records = 0U;
volatile uint32_t gbench_traces = 0U;
volatile uint32_t gbench_verified_batches = 0U;
volatile uint32_t gbench_verified_jobs = 0U;
volatile uint32_t gbench_overlap_cases = 0U;
volatile uint32_t gbench_prechecks = 0U;
volatile GreedyResult gbench_results[CASES][MODES];
volatile GreedyTrace gbench_trace[CASES];

static int32_t expected[BATCH_OUTPUT_SAMPLES];
static uint32_t epoch = 0U;
static uint32_t batch_start = 0U;
static uint32_t batch_elapsed = 0U;

static bool FirTimerInit(void) {
  static const cy_stc_tcpwm_counter_config_t kTimerConfig = {
      .period = UINT32_MAX,
      .clockPrescaler = CY_TCPWM_COUNTER_PRESCALER_DIVBY_1,
      .runMode = CY_TCPWM_COUNTER_CONTINUOUS,
      .countDirection = CY_TCPWM_COUNTER_COUNT_UP,
      .compareOrCapture = CY_TCPWM_COUNTER_MODE_COMPARE,
      .compare0 = 0U,
      .compare1 = 0U,
      .enableCompareSwap = false,
      .interruptSources = CY_TCPWM_INT_NONE,
      .captureInputMode = CY_TCPWM_INPUT_RISINGEDGE,
      .captureInput = CY_TCPWM_INPUT_0,
      .reloadInputMode = CY_TCPWM_INPUT_RISINGEDGE,
      .reloadInput = CY_TCPWM_INPUT_0,
      .startInputMode = CY_TCPWM_INPUT_RISINGEDGE,
      .startInput = CY_TCPWM_INPUT_0,
      .stopInputMode = CY_TCPWM_INPUT_RISINGEDGE,
      .stopInput = CY_TCPWM_INPUT_0,
      .countInputMode = CY_TCPWM_INPUT_LEVEL,
      .countInput = CY_TCPWM_INPUT_1};

  gbench_core_clock_hz = Cy_SysClk_ClkFastGetFrequency();
  if (Cy_SysClk_PeriphGetDividerEnabled(FIR_TIMER_DIV_TYPE,
                                        FIR_TIMER_DIV_NUM)) {
    return false;
  }
  if ((Cy_SysClk_PeriphSetDivider(FIR_TIMER_DIV_TYPE, FIR_TIMER_DIV_NUM,
                                  0U) != CY_SYSCLK_SUCCESS) ||
      (Cy_SysClk_PeriphAssignDivider(FIR_TIMER_CLOCK, FIR_TIMER_DIV_TYPE,
                                     FIR_TIMER_DIV_NUM) != CY_SYSCLK_SUCCESS) ||
      (Cy_SysClk_PeriphEnableDivider(FIR_TIMER_DIV_TYPE,
                                     FIR_TIMER_DIV_NUM) != CY_SYSCLK_SUCCESS)) {
    return false;
  }

  gbench_timer_clock_hz =
      Cy_SysClk_PeriphGetFrequency(FIR_TIMER_DIV_TYPE, FIR_TIMER_DIV_NUM);
  if ((gbench_timer_clock_hz == 0U) ||
      (Cy_TCPWM_Counter_Init(FIR_TIMER_HW, FIR_TIMER_COUNTER,
                             &kTimerConfig) != CY_TCPWM_SUCCESS)) {
    return false;
  }

  Cy_TCPWM_Counter_Enable(FIR_TIMER_HW, FIR_TIMER_COUNTER);
  Cy_TCPWM_TriggerStart_Single(FIR_TIMER_HW, FIR_TIMER_COUNTER);
  __DSB();

  const uint32_t before =
      Cy_TCPWM_Counter_GetCounter(FIR_TIMER_HW, FIR_TIMER_COUNTER);
  for (uint32_t attempt = 0U; attempt < 1024U; ++attempt) {
    if (Cy_TCPWM_Counter_GetCounter(FIR_TIMER_HW, FIR_TIMER_COUNTER) !=
        before) {
      gbench_timer_ready = 1U;
      return true;
    }
  }
  return false;
}

static uint32_t NowTicks(void) {
  __DSB();
  __ISB();
  return Cy_TCPWM_Counter_GetCounter(TCPWM0, 0U);
}

static uint32_t RandomWord(uint32_t* seed) {
  uint32_t x = *seed;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  *seed = x;
  return x;
}

static bool SetJob(uint32_t id, uint32_t samples, uint32_t taps,
                   uint32_t* offset, uint32_t seed) {
  if (*offset + samples > BATCH_POOL_SAMPLES || samples > 1024U) {
    return false;
  }
  BatchJob* job = &greedy_shared.jobs[id];
  job->samples = samples;
  job->input_offset = *offset;
  job->output_offset = *offset + id;
  int16_t coefficients[FIR_MAX_TAPS];
  for (uint32_t k = 0U; k < taps; ++k) {
    coefficients[k] = (int16_t)((int32_t)(RandomWord(&seed) % 2047U) - 1023);
  }
  if (!FirPlanInit(&job->plan, coefficients, taps)) {
    return false;
  }
  for (uint32_t n = 0U; n < samples; ++n) {
    greedy_shared.input[*offset + n] =
        (int16_t)((int32_t)(RandomWord(&seed) & 65535U) - 32768);
  }
  for (uint32_t n = 0U; n < samples; ++n) {
    int64_t value = 0;
    for (uint32_t k = 0U; k < taps && k <= n; ++k) {
      value += (int64_t)greedy_shared.input[*offset + n - k] * coefficients[k];
    }
    if (value < INT32_MIN || value > INT32_MAX) {
      return false;
    }
    expected[job->output_offset + n] = (int32_t)value;
  }
  *offset += samples;
  return true;
}

static bool PrepareCase(uint32_t id) {
  static const uint32_t kSizes[] = {64U, 128U, 256U, 512U, 1024U};
  static const uint32_t kTaps[] = {4U, 8U, 16U, 32U};
  static const uint32_t kMixed[] = {16U, 32U, 64U, 128U};
  static const uint32_t kMixedTaps[] = {32U, 4U, 16U, 8U};
  uint32_t jobs = 32U;
  uint32_t n = 0U;
  uint32_t k = 8U;
  uint32_t offset = 0U;
  if (id < 20U) {
    n = kSizes[id / 4U];
    k = kTaps[id % 4U];
    jobs = BATCH_POOL_SAMPLES / n;
    if (jobs > 32U) {
      jobs = 32U;
    }
  } else if (id == 20U) {
    n = 1U;
  } else if (id == 21U) {
    n = 16U;
  } else if (id == 23U) {
    k = 32U;
  }
  for (uint32_t j = 0U; j < jobs; ++j) {
    const uint32_t s = (n == 0U) ? kMixed[j % 4U] : n;
    const uint32_t t = (id == 24U) ? kMixedTaps[j % 4U] : k;
    if (!SetJob(j, s, t, &offset, 0x15418001U + id * 104729U + j * 7919U)) {
      return false;
    }
  }
  greedy_shared.job_count = jobs;
  greedy_shared.total_samples = offset;
  return true;
}

static void ResetBatch(uint32_t mode, uint32_t kernel4, uint32_t kernel0,
                       uint32_t trace) {
  greedy_shared.mode = (mode < 2U)   ? kBatchM4Only
                       : (mode < 4U) ? kBatchM0Only
                                     : kBatchGreedy;
  greedy_shared.kernel[0] = kernel4;
  greedy_shared.kernel[1] = kernel0;
  greedy_shared.trace = trace;
  greedy_shared.next_job = 0U;
  for (uint32_t c = 0U; c < 2U; ++c) {
    greedy_shared.done_epoch[c] = 0U;
    greedy_shared.completed[c] = 0U;
    greedy_shared.error[c] = 0U;
  }
  for (uint32_t j = 0U; j < greedy_shared.job_count; ++j) {
    BatchJob* job = &greedy_shared.jobs[j];
    job->state = kBatchUnclaimed;
    job->owner = UINT32_MAX;
    job->claims = 0U;
    if (trace != 0U) {
      job->start_tick = 0U;
      job->end_tick = 0U;
    }
  }
}

static bool RunBatch(uint32_t mode, uint32_t kernel4, uint32_t kernel0,
                     uint32_t trace) {
  for (uint32_t n = 0U; n < BATCH_OUTPUT_SAMPLES; ++n) {
    greedy_shared.output[n] = POISON;
  }
  if (mode < 2U) {
    ResetBatch(mode, kernel4, kernel0, trace);
  }
  const uint32_t generation = ++epoch;
  batch_start = NowTicks();
  if (mode >= 2U) {
    ResetBatch(mode, kernel4, kernel0, trace);
  }
  __DMB();
  greedy_shared.epoch = generation;
  __DMB();
  if (mode < 2U) {
    for (uint32_t j = 0U; j < greedy_shared.job_count; ++j) {
      const BatchJob* job = &greedy_shared.jobs[j];
      const int16_t* in = greedy_shared.input + job->input_offset;
      int32_t* out = greedy_shared.output + job->output_offset;
      if (kernel4 == 0U) {
        FirFilterScalar(&job->plan, in, out, job->samples);
      } else {
        FirFilterDsp(&job->plan, in, out, job->samples);
      }
    }
  } else {
    if (!BatchNotifyWorker(generation)) {
      gbench_error = 3U;
      return false;
    }
    if (mode == 4U) {
      BatchRunCore(0U);
    }
    while (!BatchWorkerFinished(generation)) {
      if ((uint32_t)(NowTicks() - batch_start) > gbench_timer_clock_hz) {
        gbench_error = 4U;
        return false;
      }
    }
  }
  batch_elapsed = NowTicks() - batch_start;
  if (mode < 2U) {
    greedy_shared.completed[0] = greedy_shared.job_count;
    for (uint32_t j = 0U; j < greedy_shared.job_count; ++j) {
      greedy_shared.jobs[j].owner = 0U;
      greedy_shared.jobs[j].claims = 1U;
      greedy_shared.jobs[j].state = kBatchDone;
    }
  }
  return true;
}

static bool VerifyOutputs(void) {
  __DMB();
  if (greedy_shared.guard_begin != BATCH_GUARD ||
      greedy_shared.guard_end != BATCH_GUARD || greedy_shared.error[0] != 0U ||
      greedy_shared.error[1] != 0U ||
      greedy_shared.completed[0] + greedy_shared.completed[1] !=
          greedy_shared.job_count) {
    gbench_error = 5U;
    return false;
  }
  uint32_t counts[2] = {0U, 0U};
  for (uint32_t j = 0U; j < greedy_shared.job_count; ++j) {
    const BatchJob* job = &greedy_shared.jobs[j];
    if (job->state != kBatchDone || job->owner > 1U || job->claims != 1U) {
      gbench_error = 6U;
      return false;
    }
    ++counts[job->owner];
    for (uint32_t n = 0U; n < job->samples; ++n) {
      if (greedy_shared.output[job->output_offset + n] !=
          expected[job->output_offset + n]) {
        gbench_error = 7U;
        return false;
      }
    }
    if (greedy_shared.output[job->output_offset + job->samples] != POISON) {
      gbench_error = 8U;
      return false;
    }
  }
  if (counts[0] != greedy_shared.completed[0] ||
      counts[1] != greedy_shared.completed[1]) {
    gbench_error = 9U;
    return false;
  }
  ++gbench_verified_batches;
  gbench_verified_jobs += greedy_shared.job_count;
  return true;
}

static uint32_t ComputeMedian(volatile GreedyResult* result) {
  uint32_t values[TRIALS];
  for (uint32_t i = 0U; i < TRIALS; ++i) {
    uint32_t j = i;
    while (j > 0U && values[j - 1U] > result->ticks[i]) {
      values[j] = values[j - 1U];
      --j;
    }
    values[j] = result->ticks[i];
  }
  return values[TRIALS / 2U];
}

static bool SaveTrace(uint32_t id, uint32_t kernel4, uint32_t kernel0) {
  if (!RunBatch(4U, kernel4, kernel0, 1U) || !VerifyOutputs()) {
    return false;
  }
  volatile GreedyTrace* trace = &gbench_trace[id];
  trace->case_id = id;
  trace->jobs = greedy_shared.job_count;
  trace->elapsed = batch_elapsed;
  trace->m4_kernel = kernel4;
  trace->m0_kernel = kernel0;
  trace->m4_jobs = greedy_shared.completed[0];
  trace->m0_jobs = greedy_shared.completed[1];
  uint32_t overlap = 0U;
  for (uint32_t j = 0U; j < greedy_shared.job_count; ++j) {
    const BatchJob* job = &greedy_shared.jobs[j];
    const uint32_t start = job->start_tick - batch_start;
    const uint32_t end = job->end_tick - batch_start;
    if (end < start || end > batch_elapsed) {
      gbench_error = 10U;
      return false;
    }
    trace->timeline[j][0] = job->samples;
    trace->timeline[j][1] = job->plan.tap_count;
    trace->timeline[j][2] = job->owner;
    trace->timeline[j][3] = job->claims;
    trace->timeline[j][4] = start;
    trace->timeline[j][5] = end;
    if (job->owner != 0U) {
      continue;
    }
    for (uint32_t k = 0U; k < greedy_shared.job_count; ++k) {
      const BatchJob* other = &greedy_shared.jobs[k];
      if (other->owner != 1U) {
        continue;
      }
      const uint32_t s2 = other->start_tick - batch_start;
      const uint32_t e2 = other->end_tick - batch_start;
      const uint32_t lo = (start > s2) ? start : s2;
      const uint32_t hi = (end < e2) ? end : e2;
      if (hi > lo) {
        overlap += hi - lo;
      }
    }
  }
  trace->overlap = overlap;
  if (overlap > 0U) {
    ++gbench_overlap_cases;
  }
  ++gbench_traces;
  return true;
}

static bool RunPrechecks(void) {
  static const uint32_t kJobs[] = {0U, 1U, 32U, 1U, 32U};
  static const uint32_t kSizes[] = {0U, 0U, 0U, 1024U, 1U};
  static const uint32_t kTaps[] = {1U, 1U, 32U, 31U, 3U};
  for (uint32_t i = 0U; i < 5U; ++i) {
    uint32_t offset = 0U;
    for (uint32_t j = 0U; j < kJobs[i]; ++j) {
      if (!SetJob(j, kSizes[i], kTaps[i], &offset, 15418U + j)) {
        return false;
      }
    }
    greedy_shared.job_count = kJobs[i];
    greedy_shared.total_samples = offset;
    if (!RunBatch(4U, 1U, 0U, 0U) || !VerifyOutputs()) {
      return false;
    }
    ++gbench_prechecks;
  }
  return true;
}

static bool Measure(void) {
  if (!RunPrechecks()) {
    return false;
  }
  for (uint32_t id = 0U; id < CASES; ++id) {
    if (!PrepareCase(id)) {
      gbench_error = 11U;
      return false;
    }
    uint32_t kernel4 = 1U;
    uint32_t kernel0 = 0U;
    for (uint32_t mode = 0U; mode < MODES; ++mode) {
      if (mode == 4U) {
        kernel4 = (ComputeMedian(&gbench_results[id][0]) <=
                   ComputeMedian(&gbench_results[id][1]))
                      ? 0U
                      : 1U;
        kernel0 = (ComputeMedian(&gbench_results[id][2]) <=
                   ComputeMedian(&gbench_results[id][3]))
                      ? 0U
                      : 1U;
      }
      const uint32_t k4 = (mode < 2U) ? mode : kernel4;
      const uint32_t k0 = (mode == 2U || mode == 3U) ? mode - 2U : kernel0;
      volatile GreedyResult* result = &gbench_results[id][mode];
      result->case_id = id;
      result->mode = mode;
      result->jobs = greedy_shared.job_count;
      result->total_samples = greedy_shared.total_samples;
      result->samples = (id < 20U)   ? greedy_shared.jobs[0].samples
                        : (id < 22U) ? ((id == 20U) ? 1U : 16U)
                                     : 0U;
      result->taps =
          (id == 24U) ? 0U : greedy_shared.jobs[0].plan.tap_count;
      result->m4_kernel = k4;
      result->m0_kernel = k0;
      result->trials = TRIALS;
      for (uint32_t trial = 0U; trial < TRIALS + 3U; ++trial) {
        if (!RunBatch(mode, k4, k0, 0U) || !VerifyOutputs()) {
          return false;
        }
        if (trial >= 3U) {
          const uint32_t index = trial - 3U;
          result->ticks[index] = batch_elapsed;
          result->m4_jobs[index] = greedy_shared.completed[0];
          result->m0_jobs[index] = greedy_shared.completed[1];
          ++result->verified;
        }
      }
      ++gbench_records;
    }
    if (!SaveTrace(id, kernel4, kernel0)) {
      return false;
    }
  }
  return gbench_overlap_cases > 0U;
}

int GreedyBenchmarkMain(void) {
  gbench_status = 1U;
  if (cybsp_init() != CY_RSLT_SUCCESS) {
    gbench_error = 1U;
    goto failed;
  }
  __enable_irq();
  Cy_SysLib_Delay(20U);
  if (gbench_record_words != sizeof(GreedyResult) / 4U ||
      gbench_trace_words != sizeof(GreedyTrace) / 4U || !FirTimerInit() ||
      greedy_shared.ready != 1U ||
      (gbench_core_clock_hz != 150000000U &&
       gbench_core_clock_hz != 100000000U)) {
    gbench_error = 2U;
    goto failed;
  }
  if (!Measure()) {
    goto failed;
  }
  gbench_status = 2U;
  for (;;) {
    __WFI();
  }
failed:
  gbench_status = 3U;
  for (;;) {
    __WFI();
  }
}
#endif
