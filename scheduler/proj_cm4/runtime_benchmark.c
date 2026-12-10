// Multi-operation heterogeneous runtime benchmark & calibration suite.
#if MCU_RUNTIME_BENCHMARK
#include <string.h>

#include "aot_schedules.h"
#include "cy_pdl.h"
#include "cybsp.h"
#include "runtime.h"

#define RB_WORKLOADS 18U
#define RB_POLICIES 6U
#define RB_TRACE_POLICIES 5U
#define RB_TRIALS 31U
#define RB_WARMUPS 3U
#define RB_CAL_RECORDS 38U

#define POISON_I32 0x13572468
#define POISON_U8 0xA5U

#define FIR_TIMER_HW TCPWM0
#define FIR_TIMER_COUNTER 0U
#define FIR_TIMER_CLOCK PCLK_TCPWM0_CLOCKS0
#define FIR_TIMER_DIV_TYPE CY_SYSCLK_DIV_16_BIT
#define FIR_TIMER_DIV_NUM 0U

typedef struct {
  uint32_t op;
  uint32_t core;
  uint32_t kernel;
  uint32_t jobs;
  uint32_t samples;
  uint32_t taps;
  uint32_t trials;
  uint32_t verified;
  uint32_t ticks[RB_TRIALS];
} RbenchCal;

typedef struct {
  uint32_t workload_id;
  uint32_t policy;
  uint32_t jobs;
  uint32_t fir_jobs;
  uint32_t thresh_jobs;
  uint32_t reduce_jobs;
  uint32_t fp32_jobs;
  uint32_t sort_jobs;
  uint32_t has_deps;
  uint32_t trials;
  uint32_t verified;
  uint32_t ticks[RB_TRIALS];
  uint32_t m4_jobs[RB_TRIALS];
  uint32_t m0_jobs[RB_TRIALS];
  uint32_t plan_ticks;
  uint32_t steals_m4;
  uint32_t steals_m0;
  uint32_t locks_m4;
  uint32_t locks_m0;
  uint32_t m0_skipped_trials;
} RbenchResult;

typedef struct {
  uint32_t workload_id;
  uint32_t policy;
  uint32_t jobs;
  uint32_t elapsed;
  uint32_t overlap;
  uint32_t m4_busy;
  uint32_t m0_busy;
  uint32_t m4_jobs;
  uint32_t m0_jobs;
  uint32_t plan_ticks;
  uint32_t m0_skipped;
  uint32_t steals_m4;
  uint32_t steals_m0;
  uint32_t locks_m4;
  uint32_t locks_m0;
  // op, samples, taps, owner, start_tick, end_tick, est_m4, est_m0.
  uint32_t timeline[RT_MAX_JOBS][8];
} RbenchTrace;

// cost = fixed + per-sample work + per-MAC work; slopes are scaled by 1024
// costs use the common timer, not each core's CPU cycle count
typedef struct {
  uint32_t fixed;
  uint32_t per_sample_x1024;
  uint32_t per_mac_x1024;
} CostModel;

volatile uint32_t rbench_status = 0U;  // 1=running, 2=passed, 3=failed.
volatile uint32_t rbench_error = 0U;
volatile uint32_t rbench_core_clock_hz = 0U;
volatile uint32_t rbench_timer_clock_hz = 0U;
volatile uint32_t rbench_timer_ready = 0U;
volatile uint32_t rbench_cal_words = sizeof(RbenchCal) / 4U;
volatile uint32_t rbench_record_words = sizeof(RbenchResult) / 4U;
volatile uint32_t rbench_trace_words = sizeof(RbenchTrace) / 4U;
volatile uint32_t rbench_cal_count = 0U;
volatile uint32_t rbench_records = 0U;
volatile uint32_t rbench_traces = 0U;
volatile uint32_t rbench_prechecks = 0U;
volatile uint32_t rbench_verified_batches = 0U;
volatile uint32_t rbench_verified_jobs = 0U;
volatile uint32_t rbench_overlap_cases = 0U;

volatile uint32_t rbench_fir_kernel[2] = {1U, 1U};
volatile uint32_t rbench_thresh_kernel[2] = {1U, 1U};
volatile uint32_t rbench_wake_ticks = 0U;
volatile uint32_t rbench_claim_ticks = 0U;
volatile uint32_t rbench_contend_fir_x1024 = 0U;
volatile uint32_t rbench_contend_thr_x1024 = 0U;

volatile RbenchCal rbench_cal[RB_CAL_RECORDS];
volatile RbenchResult rbench_results[RB_WORKLOADS][RB_POLICIES];
volatile RbenchTrace rbench_traces_buf[RB_WORKLOADS][RB_TRACE_POLICIES];

static int32_t expected_mid[RT_MID_POOL_SAMPLES];
static uint8_t expected_mask[RT_MASK_POOL_SAMPLES];
static uint32_t expected_reduce[RT_MAX_REDUCE_OUT];

static CostModel fir_model[2];
static CostModel thresh_model[2];
static CostModel reduce_model[2];
static CostModel fp32_model[2];
static CostModel sort_model[2];

static uint32_t epoch = 0U;
static uint32_t batch_start = 0U;
static uint32_t batch_elapsed = 0U;

static bool TimerInit(void) {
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

  rbench_core_clock_hz = Cy_SysClk_ClkFastGetFrequency();
  if (Cy_SysClk_PeriphGetDividerEnabled(FIR_TIMER_DIV_TYPE,
                                        FIR_TIMER_DIV_NUM)) {
    return false;
  }
  // divider value 0 selects /1, so the timer follows the peripheral clock
  if ((Cy_SysClk_PeriphSetDivider(FIR_TIMER_DIV_TYPE, FIR_TIMER_DIV_NUM,
                                  0U) != CY_SYSCLK_SUCCESS) ||
      (Cy_SysClk_PeriphAssignDivider(FIR_TIMER_CLOCK, FIR_TIMER_DIV_TYPE,
                                     FIR_TIMER_DIV_NUM) != CY_SYSCLK_SUCCESS) ||
      (Cy_SysClk_PeriphEnableDivider(FIR_TIMER_DIV_TYPE,
                                     FIR_TIMER_DIV_NUM) != CY_SYSCLK_SUCCESS)) {
    return false;
  }

  rbench_timer_clock_hz =
      Cy_SysClk_PeriphGetFrequency(FIR_TIMER_DIV_TYPE, FIR_TIMER_DIV_NUM);
  if (rbench_timer_clock_hz == 0U ||
      Cy_TCPWM_Counter_Init(FIR_TIMER_HW, FIR_TIMER_COUNTER, &kTimerConfig) !=
          CY_TCPWM_SUCCESS) {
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
      rbench_timer_ready = 1U;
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

// fixed seeds make the prepared inputs repeatable across policies and runs
static uint32_t RngNext(uint32_t* seed) {
  uint32_t x = *seed;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  *seed = x;
  return x;
}

static uint32_t SortMedian31(const volatile uint32_t* vals) {
  uint32_t buf[RB_TRIALS];
  for (uint32_t i = 0U; i < RB_TRIALS; ++i) {
    uint32_t j = i;
    while (j > 0U && buf[j - 1U] > vals[i]) {
      buf[j] = buf[j - 1U];
      --j;
    }
    buf[j] = vals[i];
  }
  return buf[RB_TRIALS / 2U];
}

static uint32_t PredictTicks(const CostModel* m, uint32_t samples,
                             uint32_t taps) {
  const uint64_t total =
      (uint64_t)m->fixed +
      (((uint64_t)m->per_sample_x1024 * samples) >> 10U) +
      (((uint64_t)m->per_mac_x1024 * samples * taps) >> 10U);
  return (total == 0ULL) ? 1U : (uint32_t)total;
}

static void ClearDescriptorArea(void) {
  rt_shared.job_count = 0U;
  rt_shared.has_deps = 0U;
  memset(rt_shared.initial_deps, 0, sizeof(rt_shared.initial_deps));
  memset(rt_shared.initial_refs, 0, sizeof(rt_shared.initial_refs));
  memset((void*)rt_shared.live_refs, 0, sizeof(rt_shared.live_refs));
  memset(rt_shared.edges, 0, sizeof(rt_shared.edges));
  memset(rt_shared.pred_start, 0, sizeof(rt_shared.pred_start));
  memset(rt_shared.pred_count, 0, sizeof(rt_shared.pred_count));
  memset(rt_shared.pred_edges, 0, sizeof(rt_shared.pred_edges));
  memset(rt_shared.jobs, 0, sizeof(rt_shared.jobs));
}

// fill outputs and guards with a known pattern to catch missed writes/overruns
static void PoisonOutputsForJobs(void) {
  for (uint32_t i = 0U; i < RT_MAX_REDUCE_OUT; ++i) {
    rt_shared.reduce_out[i] = 0xDEADBEEFU;
  }
  for (uint32_t j = 0U; j < rt_shared.job_count; ++j) {
    const RtJob* job = &rt_shared.jobs[j];
    if (job->op == kRtOpFir || job->op == kRtOpFp32Biquad ||
        job->op == kRtOpSort) {
      for (uint32_t n = 0U; n <= job->samples; ++n) {
        rt_shared.mid_buf[job->output_offset + n] = POISON_I32;
      }
    } else if (job->op == kRtOpThreshold) {
      for (uint32_t n = 0U; n <= job->samples; ++n) {
        rt_shared.mask_buf[job->output_offset + n] = POISON_U8;
      }
    }
  }
}

static void RunM4Direct(void) {
  const uint32_t fk = rt_shared.fir_kernel[0];
  const uint32_t tk = rt_shared.thresh_kernel[0];
  const uint32_t count = rt_shared.job_count;
  for (uint32_t j = 0U; j < count; ++j) {
    const RtJob* job = &rt_shared.jobs[j];
    if (job->op == kRtOpFir) {
      const uint32_t hist = (job->param > 0) ? (uint32_t)job->param : 0U;
      const FirPlan* plan = &rt_shared.plans[job->aux];
      const int16_t* in = rt_shared.fir_in + job->input_offset;
      int32_t* out = rt_shared.mid_buf + job->output_offset;
      if (hist == 0U) {
        if (fk == 0U) {
          FirFilterScalar(plan, in, out, job->samples);
        } else {
          FirFilterDsp(plan, in, out, job->samples);
        }
      } else {
        if (fk == 0U) {
          FirFilterHaloScalar(plan, in, hist, out, job->samples);
        } else {
          FirFilterHaloDsp(plan, in, hist, out, job->samples);
        }
      }
    } else if (job->op == kRtOpFp32Biquad) {
      Fp32BiquadI16ToBits(rt_shared.fir_in + job->input_offset,
                           rt_shared.mid_buf + job->output_offset,
                           job->samples);
    } else if (job->op == kRtOpSort) {
      SortI16ToI32(rt_shared.fir_in + job->input_offset,
                    rt_shared.mid_buf + job->output_offset, job->samples);
    } else if (job->op == kRtOpThreshold) {
      const int32_t* in = rt_shared.mid_buf + job->input_offset;
      uint8_t* out = rt_shared.mask_buf + job->output_offset;
      if (tk == 0U) {
        ThresholdScalar(in, out, job->samples, job->param);
      } else {
        ThresholdFast(in, out, job->samples, job->param);
      }
    } else if (job->op == kRtOpReduce) {
      if (rt_shared.pred_count[j] > 0U) {
        uint32_t total = 0U;
        const uint32_t pstart = rt_shared.pred_start[j];
        const uint32_t pcount = rt_shared.pred_count[j];
        for (uint32_t k = 0U; k < pcount; ++k) {
          const RtJob* pj = &rt_shared.jobs[rt_shared.pred_edges[pstart + k]];
          total += MaskReduceCount(rt_shared.mask_buf + pj->output_offset,
                                   pj->samples);
        }
        rt_shared.reduce_out[job->aux] = total;
      } else {
        rt_shared.reduce_out[job->aux] = MaskReduceCount(
            rt_shared.mask_buf + job->input_offset, job->samples);
      }
    }
  }
}

// input generation, poisoning, and output verification stay outside timing
static bool ExecuteBatch(uint32_t policy, uint32_t fk4, uint32_t fk0,
                         uint32_t tk4, uint32_t tk0, uint32_t trace) {
  PoisonOutputsForJobs();
  if (policy == kRtPolicyM4Only) {
    RtResetBatchState(policy, fk4, fk0, tk4, tk0, trace);
    const uint32_t generation = ++epoch;
    __DMB();
    rt_shared.epoch = generation;
    __DMB();
    // the sequential reference pays for direct kernel calls and traversal only
    batch_start = NowTicks();
    RunM4Direct();
    batch_elapsed = NowTicks() - batch_start;
    // Sequential bookkeeping runs outside the timed window.
    rt_shared.completed[0] = rt_shared.job_count;
    rt_shared.done_epoch[0] = generation;
    rt_shared.done_epoch[1] = generation;
    for (uint32_t j = 0U; j < rt_shared.job_count; ++j) {
      rt_shared.jobs[j].owner = 0U;
      rt_shared.jobs[j].claims = 1U;
      rt_shared.jobs[j].state = kRtStateDone;
      rt_shared.jobs[j].remaining_deps = 0U;
      rt_shared.live_refs[j] = 0U;
    }
    return true;
  }

  const uint32_t generation = ++epoch;
  // parallel timing includes reset, on-board planning, wakeup, and completion
  batch_start = NowTicks();
  RtResetBatchState(policy, fk4, fk0, tk4, tk0, trace);
  bool woke_m0 = false;
  if (!RtM4PrepareAndStart(generation, &woke_m0)) {
    rbench_error = 20U;
    return false;
  }
  if (policy != kRtPolicyM0Only) {
    RtRunCore(0U);
  }
  // check if parallel batch finished
  if (woke_m0) {
    while (!RtWorkerFinished(generation)) {
      if ((uint32_t)(NowTicks() - batch_start) > rbench_timer_clock_hz * 2U) {
        rbench_error = 21U;
        return false;
      }
    }
  } else {
    rt_shared.done_epoch[1] = generation;
  }
  batch_elapsed = NowTicks() - batch_start;
  return true;
}

// check outputs as well as exactly-once execution and dependency bookkeeping
static bool VerifyBatch(void) {
  __DMB();
  if (rt_shared.guard_begin != RT_GUARD || rt_shared.guard_end != RT_GUARD ||
      rt_shared.error[0] != 0U || rt_shared.error[1] != 0U ||
      rt_shared.completed[0] + rt_shared.completed[1] != rt_shared.job_count) {
    rbench_error = 22U;
    return false;
  }
  uint32_t counts[2] = {0U, 0U};
  for (uint32_t j = 0U; j < rt_shared.job_count; ++j) {
    const RtJob* job = &rt_shared.jobs[j];
    if (job->state != kRtStateDone || job->owner > 1U || job->claims != 1U ||
        job->remaining_deps != 0U || rt_shared.live_refs[j] != 0U) {
      rbench_error = 23U;
      return false;
    }
    if (rt_shared.policy != kRtPolicyM4Only &&
        rt_shared.policy != kRtPolicyM0Only &&
        ((job->eligible_mask & (1U << job->owner)) == 0U)) {
      rbench_error = 24U;
      return false;
    }
    ++counts[job->owner];
    if (job->op == kRtOpFir || job->op == kRtOpFp32Biquad ||
        job->op == kRtOpSort) {
      for (uint32_t n = 0U; n < job->samples; ++n) {
        if (rt_shared.mid_buf[job->output_offset + n] !=
            expected_mid[job->output_offset + n]) {
          rbench_error = 25U;
          return false;
        }
      }
      if (rt_shared.mid_buf[job->output_offset + job->samples] != POISON_I32) {
        rbench_error = 26U;
        return false;
      }
    } else if (job->op == kRtOpThreshold) {
      for (uint32_t n = 0U; n < job->samples; ++n) {
        if (rt_shared.mask_buf[job->output_offset + n] !=
            expected_mask[job->output_offset + n]) {
          rbench_error = 27U;
          return false;
        }
      }
      if (rt_shared.mask_buf[job->output_offset + job->samples] != POISON_U8) {
        rbench_error = 28U;
        return false;
      }
    } else if (job->op == kRtOpReduce) {
      if (rt_shared.reduce_out[job->aux] != expected_reduce[job->aux]) {
        rbench_error = 29U;
        return false;
      }
    }
  }
  if (counts[0] != rt_shared.completed[0] ||
      counts[1] != rt_shared.completed[1]) {
    rbench_error = 30U;
    return false;
  }
  ++rbench_verified_batches;
  rbench_verified_jobs += rt_shared.job_count;
  return true;
}

static bool AddFirPlan(uint32_t slot, uint32_t taps, uint32_t* seed) {
  if (slot >= RT_MAX_FIR_PLANS) {
    return false;
  }
  int16_t coeffs[FIR_MAX_TAPS];
  for (uint32_t k = 0U; k < taps; ++k) {
    coeffs[k] = (int16_t)((int32_t)(RngNext(seed) % 2047U) - 1023);
  }
  return FirPlanInit(&rt_shared.plans[slot], coeffs, taps);
}

static void FillFirJob(uint32_t id, uint32_t plan_slot, uint32_t samples,
                       uint32_t in_off, uint32_t out_off, uint8_t elig,
                       uint32_t* seed) {
  RtJob* job = &rt_shared.jobs[id];
  job->op = kRtOpFir;
  job->samples = (uint16_t)samples;
  job->input_offset = (uint16_t)in_off;
  job->output_offset = (uint16_t)out_off;
  job->aux = (uint16_t)plan_slot;
  job->eligible_mask = elig;
  const FirPlan* plan = &rt_shared.plans[plan_slot];
  for (uint32_t n = 0U; n < samples; ++n) {
    rt_shared.fir_in[in_off + n] =
        (int16_t)((int32_t)(RngNext(seed) & 65535U) - 32768);
  }
  for (uint32_t n = 0U; n < samples; ++n) {
    int64_t acc = 0;
    for (uint32_t k = 0U; k < plan->tap_count && k <= n; ++k) {
      acc += (int64_t)rt_shared.fir_in[in_off + n - k] * plan->coefficients[k];
    }
    expected_mid[out_off + n] = (int32_t)acc;
  }
  job->est_ticks[0] = PredictTicks(&fir_model[0], samples, plan->tap_count);
  job->est_ticks[1] = PredictTicks(&fir_model[1], samples, plan->tap_count);
}

static void FillThreshJob(uint32_t id, uint32_t samples, uint32_t in_off,
                          uint32_t out_off, int32_t thresh, uint8_t elig,
                          bool preload_mid, uint32_t* seed) {
  RtJob* job = &rt_shared.jobs[id];
  job->op = kRtOpThreshold;
  job->samples = (uint16_t)samples;
  job->input_offset = (uint16_t)in_off;
  job->output_offset = (uint16_t)out_off;
  job->param = thresh;
  job->eligible_mask = elig;
  if (preload_mid) {
    for (uint32_t n = 0U; n < samples; ++n) {
      rt_shared.mid_buf[in_off + n] = (int32_t)RngNext(seed);
    }
    for (uint32_t n = 0U; n < samples; ++n) {
      expected_mask[out_off + n] =
          (rt_shared.mid_buf[in_off + n] >= thresh) ? 1U : 0U;
    }
  } else {
    for (uint32_t n = 0U; n < samples; ++n) {
      expected_mask[out_off + n] =
          (expected_mid[in_off + n] >= thresh) ? 1U : 0U;
    }
  }
  job->est_ticks[0] = PredictTicks(&thresh_model[0], samples, 1U);
  job->est_ticks[1] = PredictTicks(&thresh_model[1], samples, 1U);
}

static void FillFp32Job(uint32_t id, uint32_t samples, uint32_t in_off,
                        uint32_t out_off, uint8_t elig, uint32_t* seed) {
  RtJob* job = &rt_shared.jobs[id];
  job->op = kRtOpFp32Biquad;
  job->samples = (uint16_t)samples;
  job->input_offset = (uint16_t)in_off;
  job->output_offset = (uint16_t)out_off;
  job->eligible_mask = elig;
  for (uint32_t n = 0U; n < samples; ++n) {
    rt_shared.fir_in[in_off + n] =
        (int16_t)((int32_t)(RngNext(seed) & 65535U) - 32768);
  }
  Fp32BiquadI16ToBits(rt_shared.fir_in + in_off, expected_mid + out_off,
                       samples);
  job->est_ticks[0] = PredictTicks(&fp32_model[0], samples, 1U);
  job->est_ticks[1] = PredictTicks(&fp32_model[1], samples, 1U);
}

static void FillSortJob(uint32_t id, uint32_t samples, uint32_t in_off,
                        uint32_t out_off, uint32_t regime, uint8_t elig,
                        uint32_t* seed) {
  RtJob* job = &rt_shared.jobs[id];
  job->op = kRtOpSort;
  job->samples = (uint16_t)samples;
  job->input_offset = (uint16_t)in_off;
  job->output_offset = (uint16_t)out_off;
  job->eligible_mask = elig;
  for (uint32_t n = 0U; n < samples; ++n) {
    if (regime == 0U) {
      rt_shared.fir_in[in_off + n] = (int16_t)(-16000 + (int32_t)n * 500);
    } else if (regime == 2U) {
      rt_shared.fir_in[in_off + n] = (int16_t)(16000 - (int32_t)n * 500);
    } else {
      rt_shared.fir_in[in_off + n] =
          (int16_t)((int32_t)(RngNext(seed) & 65535U) - 32768);
    }
  }
  if (regime == 0U && samples >= 12U) {
    const int16_t t0 = rt_shared.fir_in[in_off];
    rt_shared.fir_in[in_off] = rt_shared.fir_in[in_off + 1U];
    rt_shared.fir_in[in_off + 1U] = t0;
    const int16_t t1 = rt_shared.fir_in[in_off + 10U];
    rt_shared.fir_in[in_off + 10U] = rt_shared.fir_in[in_off + 11U];
    rt_shared.fir_in[in_off + 11U] = t1;
  }
  SortI16ToI32(rt_shared.fir_in + in_off, expected_mid + out_off, samples);
  job->est_ticks[0] = PredictTicks(&sort_model[0], samples, samples);
  job->est_ticks[1] = PredictTicks(&sort_model[1], samples, samples);
}

static bool RunCalPoint(uint32_t cal_idx, uint32_t op, uint32_t core,
                        uint32_t kernel, uint32_t jobs, uint32_t samples,
                        uint32_t taps, uint32_t* median_out) {
  volatile RbenchCal* rec = &rbench_cal[cal_idx];
  rec->op = op;
  rec->core = core;
  rec->kernel = kernel;
  rec->jobs = jobs;
  rec->samples = samples;
  rec->taps = taps;
  rec->trials = RB_TRIALS;
  rec->verified = 0U;

  ClearDescriptorArea();
  rt_shared.job_count = jobs;
  uint32_t seed = 0xCAFE0001U + cal_idx * 997U;

  if (op == kRtOpFir) {
    if (!AddFirPlan(0U, taps, &seed)) {
      return false;
    }
    for (uint32_t j = 0U; j < jobs; ++j) {
      FillFirJob(j, 0U, samples, j * samples, j * (samples + 1U), kRtCoreAny,
                 &seed);
    }
  } else if (op == kRtOpThreshold) {
    for (uint32_t j = 0U; j < jobs; ++j) {
      FillThreshJob(j, samples, j * samples, j * (samples + 1U), 0, kRtCoreAny,
                    true, &seed);
    }
  } else if (op == kRtOpReduce) {
    for (uint32_t j = 0U; j < jobs; ++j) {
      const uint32_t off = j * samples;
      uint32_t sum = 0U;
      for (uint32_t n = 0U; n < samples; ++n) {
        const uint8_t bit = (uint8_t)(RngNext(&seed) & 1U);
        rt_shared.mask_buf[off + n] = bit;
        sum += bit;
      }
      expected_reduce[j] = sum;
      RtJob* job = &rt_shared.jobs[j];
      job->op = kRtOpReduce;
      job->samples = (uint16_t)samples;
      job->input_offset = (uint16_t)off;
      job->aux = (uint16_t)j;
      job->eligible_mask = kRtCoreAny;
    }
  } else if (op == kRtOpFp32Biquad) {
    for (uint32_t j = 0U; j < jobs; ++j) {
      FillFp32Job(j, samples, j * samples, j * (samples + 1U), kRtCoreAny,
                  &seed);
    }
  } else if (op == kRtOpSort) {
    for (uint32_t j = 0U; j < jobs; ++j) {
      FillSortJob(j, samples, j * samples, j * (samples + 1U), 1U, kRtCoreAny,
                  &seed);
    }
  } else {
    for (uint32_t j = 0U; j < jobs; ++j) {
      rt_shared.jobs[j].op = kRtOpNoop;
      rt_shared.jobs[j].eligible_mask = kRtCoreAny;
    }
  }

  // M0-only calibration still uses the worker path and includes its overhead
  const uint32_t policy = (core == 0U) ? kRtPolicyM4Only : kRtPolicyM0Only;
  const uint32_t fk = (op == kRtOpFir) ? kernel : 1U;
  const uint32_t tk = (op == kRtOpThreshold) ? kernel : 1U;

  for (uint32_t trial = 0U; trial < RB_TRIALS + RB_WARMUPS; ++trial) {
    if (!ExecuteBatch(policy, fk, fk, tk, tk, 0U) || !VerifyBatch()) {
      return false;
    }
    if (trial >= RB_WARMUPS) {
      rec->ticks[trial - RB_WARMUPS] = batch_elapsed;
      ++rec->verified;
    }
  }
  ++rbench_cal_count;
  *median_out = SortMedian31(rec->ticks);
  return true;
}

static void Fit2PtModel(CostModel* m, uint32_t t_lo, uint32_t s_lo,
                        uint32_t t_hi, uint32_t s_hi) {
  const uint32_t slope =
      (t_hi > t_lo)
          ? (uint32_t)(((uint64_t)(t_hi - t_lo) * 1024ULL) / (s_hi - s_lo))
          : 0U;
  const uint32_t var_lo = (uint32_t)(((uint64_t)slope * s_lo) >> 10U);
  m->per_sample_x1024 = slope;
  m->per_mac_x1024 = 0U;
  m->fixed = (t_lo > var_lo) ? (t_lo - var_lo) : 1U;
}

static void FitFirModel(CostModel* m, uint32_t t_64_8, uint32_t t_64_32,
                        uint32_t t_256_8, uint32_t t_256_32) {
  // use the two 256-sample cases to fit tap cost, then fit per-sample cost
  // the 64-sample/32-tap measurement is not used in this fit
  (void)t_64_32;
  const uint32_t c_mac =
      (t_256_32 > t_256_8)
          ? (uint32_t)(((uint64_t)(t_256_32 - t_256_8) * 1024ULL) /
                       (256ULL * 24ULL))
          : 0U;
  const uint32_t mac_256_8 =
      (uint32_t)(((uint64_t)c_mac * 256ULL * 8ULL) >> 10U);
  const uint32_t mac_64_8 = (uint32_t)(((uint64_t)c_mac * 64ULL * 8ULL) >> 10U);
  const uint32_t rem_256 = (t_256_8 > mac_256_8) ? (t_256_8 - mac_256_8) : 0U;
  const uint32_t rem_64 = (t_64_8 > mac_64_8) ? (t_64_8 - mac_64_8) : 0U;
  const uint32_t b_samp =
      (rem_256 > rem_64)
          ? (uint32_t)(((uint64_t)(rem_256 - rem_64) * 1024ULL) /
                       (256ULL - 64ULL))
          : 0U;
  const uint32_t samp_64 = (uint32_t)(((uint64_t)b_samp * 64ULL) >> 10U);
  m->per_mac_x1024 = c_mac;
  m->per_sample_x1024 = b_samp;
  m->fixed = (rem_64 > samp_64) ? (rem_64 - samp_64) : 1U;
}

static bool MeasureContendedM4Fir(uint32_t cal_idx, uint32_t tag_op,
                                  uint32_t m4_jobs, uint32_t m0_jobs,
                                  const uint8_t* m4_list,
                                  const uint8_t* m0_list, uint32_t wait_job_id,
                                  uint32_t solo_ref, uint32_t* factor_x1024) {
  volatile RbenchCal* rec = &rbench_cal[cal_idx];
  rec->op = tag_op;
  rec->core = 0U;
  rec->kernel = 2U;  // Contended calibration tag.
  rec->jobs = m4_jobs;
  rec->samples = 64U;
  rec->taps = 32U;
  rec->trials = RB_TRIALS;
  rec->verified = 0U;

  const uint32_t fk4 = rbench_fir_kernel[0];
  const uint32_t fk0 = rbench_fir_kernel[1];
  const uint32_t tk4 = rbench_thresh_kernel[0];
  const uint32_t tk0 = rbench_thresh_kernel[1];

  for (uint32_t trial = 0U; trial < RB_TRIALS + RB_WARMUPS; ++trial) {
    PoisonOutputsForJobs();
    RtLoadAotPlan(m4_list, m4_jobs, m0_list, m0_jobs);
    RtResetBatchState(kRtPolicyStaticAot, fk4, fk0, tk4, tk0, 0U);
    const uint32_t gen = ++epoch;
    bool woke_m0 = false;
    if (!RtM4PrepareAndStart(gen, &woke_m0) || !woke_m0) {
      return false;
    }
    uint32_t wait = 0U;
    while (rt_shared.jobs[wait_job_id].state != kRtStateRunning) {
      __DMB();
      if (++wait == 2000000U) {
        return false;
      }
    }
    const uint32_t t0 = NowTicks();
    RtRunCore(0U);
    const uint32_t dt = NowTicks() - t0;
    while (!RtWorkerFinished(gen)) {
    }
    if (!VerifyBatch()) {
      return false;
    }
    if (trial >= RB_WARMUPS) {
      rec->ticks[trial - RB_WARMUPS] = dt;
      ++rec->verified;
    }
  }
  ++rbench_cal_count;
  const uint32_t conc_med = SortMedian31(rec->ticks);
  *factor_x1024 =
      (conc_med > solo_ref)
          ? (uint32_t)(((uint64_t)(conc_med - solo_ref) * 1024ULL) / solo_ref)
          : 0U;
  return true;
}

static bool CalibrateCosts(void) {
  uint32_t idx = 0U;
  uint32_t noop_m0 = 0U;
  if (!RunCalPoint(idx++, kRtOpNoop, 1U, 0U, 1U, 0U, 0U, &noop_m0)) {
    return false;
  }

  // Measure per-job GREEDY lock+claim overhead across 16 M4-only NOOPs.
  volatile RbenchCal* claim_rec = &rbench_cal[idx++];
  claim_rec->op = kRtOpNoop;
  claim_rec->core = 0U;
  claim_rec->kernel = 1U;
  claim_rec->jobs = 16U;
  claim_rec->trials = RB_TRIALS;
  claim_rec->verified = 0U;
  ClearDescriptorArea();
  rt_shared.job_count = 16U;
  for (uint32_t j = 0U; j < 16U; ++j) {
    rt_shared.jobs[j].op = kRtOpNoop;
    rt_shared.jobs[j].eligible_mask = kRtCoreM4Bit;
  }
  for (uint32_t trial = 0U; trial < RB_TRIALS + RB_WARMUPS; ++trial) {
    if (!ExecuteBatch(kRtPolicyGreedy, 1U, 1U, 1U, 1U, 0U) || !VerifyBatch()) {
      return false;
    }
    if (trial >= RB_WARMUPS) {
      claim_rec->ticks[trial - RB_WARMUPS] = batch_elapsed;
      ++claim_rec->verified;
    }
  }
  ++rbench_cal_count;
  const uint32_t lock16_med = SortMedian31(claim_rec->ticks);

  rbench_wake_ticks = noop_m0;
  rbench_claim_ticks = (lock16_med / 16U > 0U) ? (lock16_med / 16U) : 1U;
  rt_shared.wake_cost_ticks = rbench_wake_ticks;
  rt_shared.handoff_cost_ticks = rbench_wake_ticks / 2U;
  rt_shared.claim_cost_ticks = rbench_claim_ticks;

  // Profile FIR (16 records): 2 cores x 2 kernels x 4 (samples, taps).
  static const uint32_t kFirSamples[4] = {64U, 64U, 256U, 256U};
  static const uint32_t kFirTaps[4] = {8U, 32U, 8U, 32U};
  uint32_t fir_med[2][2][4];
  for (uint32_t c = 0U; c < 2U; ++c) {
    for (uint32_t k = 0U; k < 2U; ++k) {
      for (uint32_t p = 0U; p < 4U; ++p) {
        if (!RunCalPoint(idx++, kRtOpFir, c, k, 8U, kFirSamples[p], kFirTaps[p],
                         &fir_med[c][k][p])) {
          return false;
        }
      }
    }
    const uint32_t sum_s = fir_med[c][0][0] + fir_med[c][0][1] +
                           fir_med[c][0][2] + fir_med[c][0][3];
    const uint32_t sum_f = fir_med[c][1][0] + fir_med[c][1][1] +
                           fir_med[c][1][2] + fir_med[c][1][3];
    const uint32_t best_k = (sum_s <= sum_f) ? 0U : 1U;
    rbench_fir_kernel[c] = best_k;
    FitFirModel(&fir_model[c], fir_med[c][best_k][0] / 8U,
                fir_med[c][best_k][1] / 8U, fir_med[c][best_k][2] / 8U,
                fir_med[c][best_k][3] / 8U);
  }

  // Profile Threshold (8 records): 2 cores x 2 kernels x 2 sizes.
  static const uint32_t kThrSamples[2] = {64U, 256U};
  uint32_t thr_med[2][2][2];
  for (uint32_t c = 0U; c < 2U; ++c) {
    for (uint32_t k = 0U; k < 2U; ++k) {
      for (uint32_t p = 0U; p < 2U; ++p) {
        if (!RunCalPoint(idx++, kRtOpThreshold, c, k, 4U, kThrSamples[p], 0U,
                         &thr_med[c][k][p])) {
          return false;
        }
      }
    }
    const uint32_t sum_s = thr_med[c][0][0] + thr_med[c][0][1];
    const uint32_t sum_f = thr_med[c][1][0] + thr_med[c][1][1];
    const uint32_t best_k = (sum_s <= sum_f) ? 0U : 1U;
    rbench_thresh_kernel[c] = best_k;
    Fit2PtModel(&thresh_model[c], thr_med[c][best_k][0] / 4U, 64U,
                thr_med[c][best_k][1] / 4U, 256U);
  }

  // Profile Reduce (4 records): 2 cores x 2 sizes.
  uint32_t red_med[2][2];
  for (uint32_t c = 0U; c < 2U; ++c) {
    if (!RunCalPoint(idx++, kRtOpReduce, c, 0U, 4U, 64U, 0U, &red_med[c][0]) ||
        !RunCalPoint(idx++, kRtOpReduce, c, 0U, 2U, 512U, 0U, &red_med[c][1])) {
      return false;
    }
    Fit2PtModel(&reduce_model[c], red_med[c][0] / 4U, 64U, red_med[c][1] / 2U,
                512U);
  }

  // Record 30: M4 FIR(8x64,32t) contended with concurrent M0+ FIR(4x64,32t).
  {
    ClearDescriptorArea();
    uint32_t seed = 0xC0470001U;
    if (!AddFirPlan(0U, 32U, &seed)) {
      return false;
    }
    for (uint32_t j = 0U; j < 12U; ++j) {
      FillFirJob(j, 0U, 64U, j * 64U, j * 65U, kRtCoreAny, &seed);
    }
    rt_shared.job_count = 12U;
    const uint8_t kM4List[8] = {0U, 1U, 2U, 3U, 4U, 5U, 6U, 7U};
    const uint8_t kM0List[4] = {8U, 9U, 10U, 11U};
    uint32_t factor = 0U;
    if (!MeasureContendedM4Fir(idx++, kRtOpFir, 8U, 4U, kM4List, kM0List, 8U,
                               fir_med[0][rbench_fir_kernel[0]][1], &factor)) {
      return false;
    }
    rbench_contend_fir_x1024 = factor;
  }

  // Record 31: M4 FIR(2x64,32t) contended with concurrent M0+ Threshold(8x128).
  {
    ClearDescriptorArea();
    uint32_t seed = 0xC0470002U;
    if (!AddFirPlan(0U, 32U, &seed)) {
      return false;
    }
    for (uint32_t j = 0U; j < 2U; ++j) {
      FillFirJob(j, 0U, 64U, j * 64U, j * 65U, kRtCoreAny, &seed);
    }
    for (uint32_t j = 0U; j < 8U; ++j) {
      FillThreshJob(2U + j, 128U, 130U + j * 128U, j * 129U, 0, kRtCoreAny,
                    true, &seed);
    }
    rt_shared.job_count = 10U;
    const uint8_t kM4List[2] = {0U, 1U};
    const uint8_t kM0List[8] = {2U, 3U, 4U, 5U, 6U, 7U, 8U, 9U};
    uint32_t factor = 0U;
    if (!MeasureContendedM4Fir(idx++, kRtOpThreshold, 2U, 8U, kM4List, kM0List,
                               2U, fir_med[0][rbench_fir_kernel[0]][1] / 4U,
                               &factor)) {
      return false;
    }
    rbench_contend_thr_x1024 = factor;
  }

  // Profile FP32 Biquad (Records 32-35): 2 cores x 2 sizes.
  static const uint32_t kFpJobs[2][2] = {{8U, 4U}, {4U, 2U}};
  static const uint32_t kFpSamples[2] = {64U, 256U};
  uint32_t fp_med[2][2];
  for (uint32_t c = 0U; c < 2U; ++c) {
    for (uint32_t p = 0U; p < 2U; ++p) {
      if (!RunCalPoint(idx++, kRtOpFp32Biquad, c, 0U, kFpJobs[c][p],
                       kFpSamples[p], 0U, &fp_med[c][p])) {
        return false;
      }
    }
    Fit2PtModel(&fp32_model[c], fp_med[c][0] / kFpJobs[c][0], kFpSamples[0],
                fp_med[c][1] / kFpJobs[c][1], kFpSamples[1]);
  }

  // Profile Insertion Sort (Records 36-37): 2 cores x 64 random samples.
  static const uint32_t kSortJobs[2] = {8U, 4U};
  uint32_t s_med[2];
  for (uint32_t c = 0U; c < 2U; ++c) {
    if (!RunCalPoint(idx++, kRtOpSort, c, 0U, kSortJobs[c], 64U, 0U,
                     &s_med[c])) {
      return false;
    }
    const uint32_t per_job = s_med[c] / kSortJobs[c];
    sort_model[c].fixed = 1U;
    sort_model[c].per_sample_x1024 = 0U;
    const uint32_t coeff =
        (uint32_t)(((uint64_t)per_job * 1024ULL) / (64ULL * 64ULL));
    sort_model[c].per_mac_x1024 = (coeff > 0U) ? coeff : 1U;
  }

  return idx == RB_CAL_RECORDS;
}

static bool PrepareWorkload(uint32_t wid) {
  ClearDescriptorArea();
  uint32_t seed = 0x41820260U + wid * 7919U;

  if (wid <= 4U) {
    static const uint32_t kJobs[5] = {32U, 32U, 4U, 2U, 32U};
    static const uint32_t kSamp[5] = {64U, 64U, 512U, 1024U, 1U};
    static const uint32_t kTaps[5] = {8U, 32U, 16U, 16U, 8U};
    const uint32_t n = kJobs[wid];
    const uint32_t s = kSamp[wid];
    const uint32_t t = kTaps[wid];
    if (!AddFirPlan(0U, t, &seed)) {
      return false;
    }
    for (uint32_t j = 0U; j < n; ++j) {
      FillFirJob(j, 0U, s, j * s, j * (s + 1U), kRtCoreAny, &seed);
    }
    rt_shared.job_count = n;
  } else if (wid == 5U || wid == 6U) {
    const uint32_t n = (wid == 5U) ? 16U : 4U;
    const uint32_t s = (wid == 5U) ? 64U : 256U;
    for (uint32_t j = 0U; j < n; ++j) {
      FillThreshJob(j, s, j * s, j * (s + 1U), 0, kRtCoreAny, true, &seed);
    }
    rt_shared.job_count = n;
  } else if (wid == 7U) {
    static const uint32_t kMixedSizes[4] = {16U, 32U, 64U, 128U};
    if (!AddFirPlan(0U, 32U, &seed)) {
      return false;
    }
    uint32_t in_off = 0U;
    for (uint32_t j = 0U; j < 32U; ++j) {
      const uint32_t s = kMixedSizes[j & 3U];
      FillFirJob(j, 0U, s, in_off, in_off + j, kRtCoreAny, &seed);
      in_off += s;
    }
    rt_shared.job_count = 32U;
  } else if (wid == 8U) {
    if (!AddFirPlan(0U, 32U, &seed)) {
      return false;
    }
    for (uint32_t j = 0U; j < 16U; ++j) {
      FillFirJob(j, 0U, 64U, j * 64U, j * 65U, kRtCoreAny, &seed);
    }
    for (uint32_t j = 0U; j < 16U; ++j) {
      FillThreshJob(16U + j, 64U, 1040U + j * 64U, j * 65U, 0, kRtCoreAny,
                    true, &seed);
    }
    rt_shared.job_count = 32U;
  } else if (wid == 9U) {
    if (!AddFirPlan(0U, 32U, &seed)) {
      return false;
    }
    for (uint32_t j = 0U; j < 4U; ++j) {
      FillFirJob(j, 0U, 256U, j * 256U, j * 257U, kRtCoreAny, &seed);
    }
    for (uint32_t j = 0U; j < 8U; ++j) {
      FillThreshJob(4U + j, 128U, 1028U + j * 128U, j * 129U, 0, kRtCoreAny,
                    true, &seed);
    }
    rt_shared.job_count = 12U;
  } else if (wid == 10U) {
    if (!AddFirPlan(0U, 32U, &seed)) {
      return false;
    }
    for (uint32_t j = 0U; j < 8U; ++j) {
      FillFirJob(j, 0U, 128U, j * 128U, j * 129U, kRtCoreM4Bit, &seed);
    }
    for (uint32_t j = 0U; j < 8U; ++j) {
      FillThreshJob(8U + j, 128U, 1032U + j * 128U, j * 129U, 0, kRtCoreAny,
                    true, &seed);
    }
    rt_shared.job_count = 16U;
  } else if (wid == 11U) {
    if (!AddFirPlan(0U, 32U, &seed) || !AddFirPlan(1U, 4U, &seed)) {
      return false;
    }
    for (uint32_t j = 0U; j < 8U; ++j) {
      FillFirJob(j, 0U, 64U, j * 64U, j * 65U, kRtCoreAny, &seed);
      if ((j & 1U) == 0U) {
        rt_shared.jobs[j].est_ticks[0] /= 4U;
        rt_shared.jobs[j].est_ticks[1] /= 4U;
      }
    }
    for (uint32_t j = 0U; j < 8U; ++j) {
      const uint32_t id = 8U + j;
      FillFirJob(id, 1U, 64U, id * 64U, id * 65U, kRtCoreAny, &seed);
      if ((j & 1U) == 0U) {
        rt_shared.jobs[id].est_ticks[0] *= 4U;
        rt_shared.jobs[id].est_ticks[1] *= 4U;
      }
    }
    for (uint32_t j = 0U; j < 8U; ++j) {
      const uint32_t id = 16U + j;
      FillThreshJob(id, 64U, 1040U + j * 64U, j * 65U, 0, kRtCoreAny, true,
                    &seed);
      if ((j & 1U) == 0U) {
        rt_shared.jobs[id].est_ticks[0] *= 4U;
        rt_shared.jobs[id].est_ticks[1] *= 4U;
      }
    }
    rt_shared.job_count = 24U;
  } else if (wid == 12U) {
    if (!AddFirPlan(0U, 16U, &seed)) {
      return false;
    }
    rt_shared.has_deps = 1U;
    uint32_t edge_idx = 0U;
    uint32_t pred_idx = 0U;
    for (uint32_t c = 0U; c < 12U; ++c) {
      const uint32_t fid = c;
      const uint32_t tid = 12U + c;
      FillFirJob(fid, 0U, 64U, c * 64U, c * 65U, kRtCoreAny, &seed);
      rt_shared.jobs[fid].succ_start = (uint8_t)edge_idx;
      rt_shared.jobs[fid].succ_count = 1U;
      rt_shared.edges[edge_idx++] = (uint8_t)tid;
      rt_shared.initial_deps[fid] = 0U;
      rt_shared.initial_refs[fid] = 1U;

      FillThreshJob(tid, 64U, c * 65U, c * 65U, 0, kRtCoreAny, false, &seed);
      rt_shared.initial_deps[tid] = 1U;
      rt_shared.initial_refs[tid] = 0U;
      rt_shared.pred_start[tid] = (uint8_t)pred_idx;
      rt_shared.pred_count[tid] = 1U;
      rt_shared.pred_edges[pred_idx++] = (uint8_t)fid;
    }
    rt_shared.job_count = 24U;
  } else if (wid == 13U) {
    if (!AddFirPlan(0U, 32U, &seed)) {
      return false;
    }
    rt_shared.has_deps = 1U;
    uint32_t edge_idx = 0U;
    uint32_t pred_idx = 0U;
    uint32_t total_ones = 0U;
    for (uint32_t c = 0U; c < 10U; ++c) {
      const uint32_t fid = c;
      const uint32_t tid = 10U + c;
      FillFirJob(fid, 0U, 64U, c * 64U, c * 65U, kRtCoreAny, &seed);
      rt_shared.jobs[fid].succ_start = (uint8_t)edge_idx;
      rt_shared.jobs[fid].succ_count = 1U;
      rt_shared.edges[edge_idx++] = (uint8_t)tid;
      rt_shared.initial_deps[fid] = 0U;
      rt_shared.initial_refs[fid] = 1U;

      FillThreshJob(tid, 64U, c * 65U, c * 65U, 0, kRtCoreAny, false, &seed);
      rt_shared.jobs[tid].succ_start = (uint8_t)edge_idx;
      rt_shared.jobs[tid].succ_count = 1U;
      rt_shared.edges[edge_idx++] = 20U;
      rt_shared.initial_deps[tid] = 1U;
      rt_shared.initial_refs[tid] = 1U;
      rt_shared.pred_start[tid] = (uint8_t)pred_idx;
      rt_shared.pred_count[tid] = 1U;
      rt_shared.pred_edges[pred_idx++] = (uint8_t)fid;

      for (uint32_t n = 0U; n < 64U; ++n) {
        total_ones += expected_mask[c * 65U + n];
      }
    }
    RtJob* rj = &rt_shared.jobs[20];
    rj->op = kRtOpReduce;
    rj->samples = 640U;
    rj->aux = 0U;
    rj->eligible_mask = kRtCoreAny;
    rj->est_ticks[0] = PredictTicks(&reduce_model[0], 640U, 1U);
    rj->est_ticks[1] = PredictTicks(&reduce_model[1], 640U, 1U);
    rt_shared.initial_deps[20] = 10U;
    rt_shared.initial_refs[20] = 0U;
    rt_shared.pred_start[20] = (uint8_t)pred_idx;
    rt_shared.pred_count[20] = 10U;
    for (uint32_t c = 0U; c < 10U; ++c) {
      rt_shared.pred_edges[pred_idx++] = (uint8_t)(10U + c);
    }
    expected_reduce[0] = total_ones;
    rt_shared.job_count = 21U;
  } else if (wid == 14U) {
    for (uint32_t j = 0U; j < 16U; ++j) {
      FillFp32Job(j, 64U, j * 64U, j * 65U, kRtCoreAny, &seed);
    }
    rt_shared.job_count = 16U;
  } else if (wid == 15U) {
    for (uint32_t j = 0U; j < 12U; ++j) {
      FillFp32Job(j, 64U, j * 64U, j * 65U, kRtCoreAny, &seed);
    }
    for (uint32_t j = 0U; j < 12U; ++j) {
      FillThreshJob(12U + j, 64U, 780U + j * 64U, j * 65U, 0, kRtCoreAny, true,
                    &seed);
    }
    rt_shared.job_count = 24U;
  } else if (wid == 16U) {
    static const uint8_t kRegimes[24] = {
        0U, 0U, 1U, 2U, 0U, 0U, 1U, 2U, 2U, 2U, 1U, 0U,
        0U, 0U, 1U, 0U, 0U, 2U, 2U, 1U, 0U, 0U, 1U, 0U};
    for (uint32_t j = 0U; j < 24U; ++j) {
      FillSortJob(j, 64U, j * 64U, j * 65U, kRegimes[j], kRtCoreAny, &seed);
    }
    rt_shared.job_count = 24U;
  } else if (wid == 17U) {
    if (!AddFirPlan(0U, 32U, &seed)) {
      return false;
    }
    const FirPlan* plan = &rt_shared.plans[0];
    for (uint32_t n = 0U; n < 2048U; ++n) {
      rt_shared.fir_in[n] =
          (int16_t)((int32_t)(RngNext(&seed) & 65535U) - 32768);
    }
    for (uint32_t c = 0U; c < 16U; ++c) {
      const uint32_t in_off = c * 128U;
      const uint32_t out_off = c * 129U;
      const uint32_t hist = (c == 0U) ? 0U : 31U;
      RtJob* job = &rt_shared.jobs[c];
      job->op = kRtOpFir;
      job->samples = 128U;
      job->input_offset = (uint16_t)in_off;
      job->output_offset = (uint16_t)out_off;
      job->aux = 0U;
      job->param = (int32_t)hist;
      job->eligible_mask = kRtCoreAny;
      job->est_ticks[0] = PredictTicks(&fir_model[0], 128U, 32U);
      job->est_ticks[1] = PredictTicks(&fir_model[1], 128U, 32U);
      for (uint32_t n = 0U; n < 128U; ++n) {
        const uint32_t g = in_off + n;
        int64_t acc = 0;
        for (uint32_t k = 0U; k < 32U && k <= g; ++k) {
          acc += (int64_t)rt_shared.fir_in[g - k] * plan->coefficients[k];
        }
        expected_mid[out_off + n] = (int32_t)acc;
      }
    }
    rt_shared.job_count = 16U;
  } else {
    return false;
  }
  return true;
}

static bool SaveTrace(uint32_t wid, uint32_t trace_idx, uint32_t policy) {
  if (!ExecuteBatch(policy, rbench_fir_kernel[0], rbench_fir_kernel[1],
                    rbench_thresh_kernel[0], rbench_thresh_kernel[1], 1U) ||
      !VerifyBatch()) {
    return false;
  }

  volatile RbenchTrace* tr = &rbench_traces_buf[wid][trace_idx];
  tr->workload_id = wid;
  tr->policy = policy;
  tr->jobs = rt_shared.job_count;
  tr->elapsed = batch_elapsed;
  tr->m4_jobs = rt_shared.completed[0];
  tr->m0_jobs = rt_shared.completed[1];
  tr->plan_ticks = rt_shared.plan_ticks;
  tr->m0_skipped = rt_shared.m0_skipped;
  tr->steals_m4 = rt_shared.steals[0];
  tr->steals_m0 = rt_shared.steals[1];
  tr->locks_m4 = rt_shared.lock_acquires[0];
  tr->locks_m0 = rt_shared.lock_acquires[1];

  uint32_t overlap = 0U;
  uint32_t busy4 = 0U;
  uint32_t busy0 = 0U;
  for (uint32_t j = 0U; j < rt_shared.job_count; ++j) {
    const RtJob* job = &rt_shared.jobs[j];
    const uint32_t s = job->start_tick - batch_start;
    const uint32_t e = job->end_tick - batch_start;
    if (e < s || e > batch_elapsed) {
      rbench_error = 31U;
      return false;
    }
    const uint32_t taps =
        (job->op == kRtOpFir) ? rt_shared.plans[job->aux].tap_count : 0U;
    tr->timeline[j][0] = job->op;
    tr->timeline[j][1] = job->samples;
    tr->timeline[j][2] = taps;
    tr->timeline[j][3] = job->owner;
    tr->timeline[j][4] = s;
    tr->timeline[j][5] = e;
    tr->timeline[j][6] = job->est_ticks[0];
    tr->timeline[j][7] = job->est_ticks[1];
    if (job->owner == 0U) {
      busy4 += (e - s);
    } else {
      busy0 += (e - s);
    }
    if (job->owner != 0U) {
      continue;
    }
    for (uint32_t k = 0U; k < rt_shared.job_count; ++k) {
      const RtJob* other = &rt_shared.jobs[k];
      if (other->owner != 1U) {
        continue;
      }
      const uint32_t s2 = other->start_tick - batch_start;
      const uint32_t e2 = other->end_tick - batch_start;
      const uint32_t lo = (s > s2) ? s : s2;
      const uint32_t hi = (e < e2) ? e : e2;
      if (hi > lo) {
        overlap += (hi - lo);
      }
    }
  }
  tr->overlap = overlap;
  tr->m4_busy = busy4;
  tr->m0_busy = busy0;
  if (overlap > 0U) {
    ++rbench_overlap_cases;
  }
  ++rbench_traces;
  return true;
}

static bool RunPrechecks(void) {
  uint32_t seed = 0x99887766U;
  static const uint32_t kParPol[5] = {kRtPolicyGreedy, kRtPolicyStatic,
                                      kRtPolicySteal, kRtPolicyCostAware,
                                      kRtPolicyStaticAot};

  // 0: Empty batch across all parallel policies.
  ClearDescriptorArea();
  for (uint32_t p = 0U; p < 5U; ++p) {
    if (kParPol[p] == kRtPolicyStaticAot) {
      RtLoadAotPlan(NULL, 0U, NULL, 0U);
    }
    if (!ExecuteBatch(kParPol[p], 1U, 1U, 1U, 1U, 0U) || !VerifyBatch()) {
      return false;
    }
  }
  ++rbench_prechecks;

  // 1: Zero-length FIR and Threshold jobs.
  ClearDescriptorArea();
  if (!AddFirPlan(0U, 8U, &seed)) {
    return false;
  }
  FillFirJob(0U, 0U, 0U, 0U, 0U, kRtCoreAny, &seed);
  FillThreshJob(1U, 0U, 0U, 0U, 0, kRtCoreAny, true, &seed);
  rt_shared.job_count = 2U;
  if (!ExecuteBatch(kRtPolicyGreedy, 1U, 1U, 1U, 1U, 0U) || !VerifyBatch()) {
    return false;
  }
  ++rbench_prechecks;

  // 2: Strict M4-only eligibility enforcement.
  ClearDescriptorArea();
  if (!AddFirPlan(0U, 8U, &seed)) {
    return false;
  }
  for (uint32_t j = 0U; j < 4U; ++j) {
    FillFirJob(j, 0U, 32U, j * 32U, j * 33U, kRtCoreM4Bit, &seed);
  }
  rt_shared.job_count = 4U;
  for (uint32_t p = 0U; p < 5U; ++p) {
    if (kParPol[p] == kRtPolicyStaticAot) {
      const uint8_t kM4Only[4] = {0U, 1U, 2U, 3U};
      RtLoadAotPlan(kM4Only, 4U, NULL, 0U);
    }
    if (!ExecuteBatch(kParPol[p], 1U, 1U, 1U, 1U, 0U) || !VerifyBatch() ||
        rt_shared.completed[1] != 0U) {
      return false;
    }
  }
  ++rbench_prechecks;

  // 3: Odd-tap FIR + non-multiple-of-4 Threshold size.
  ClearDescriptorArea();
  if (!AddFirPlan(0U, 31U, &seed)) {
    return false;
  }
  FillFirJob(0U, 0U, 127U, 0U, 0U, kRtCoreAny, &seed);
  FillThreshJob(1U, 127U, 128U, 0U, -100, kRtCoreAny, true, &seed);
  rt_shared.job_count = 2U;
  if (!ExecuteBatch(kRtPolicySteal, 1U, 1U, 1U, 1U, 0U) || !VerifyBatch()) {
    return false;
  }
  ++rbench_prechecks;

  // 4: Multi-stage DAG across all parallel policies.
  if (!PrepareWorkload(13U)) {
    return false;
  }
  for (uint32_t p = 0U; p < 5U; ++p) {
    if (kParPol[p] == kRtPolicyStaticAot) {
      const RtAotPlan* ap = &kAotPlans150[13];
      RtLoadAotPlan(ap->m4_jobs, ap->m4_count, ap->m0_jobs, ap->m0_count);
    }
    if (!ExecuteBatch(kParPol[p], 1U, 1U, 1U, 1U, 0U) || !VerifyBatch()) {
      return false;
    }
  }
  ++rbench_prechecks;

  // 5: Cross-core FP32 parity, Sort regimes, and Halo FIR continuity.
  ClearDescriptorArea();
  FillFp32Job(0U, 64U, 0U, 0U, kRtCoreAny, &seed);
  rt_shared.job_count = 1U;
  if (!ExecuteBatch(kRtPolicyM4Only, 1U, 1U, 1U, 1U, 0U) || !VerifyBatch() ||
      !ExecuteBatch(kRtPolicyM0Only, 1U, 1U, 1U, 1U, 0U) || !VerifyBatch()) {
    return false;
  }
  ClearDescriptorArea();
  for (uint32_t r = 0U; r < 3U; ++r) {
    FillSortJob(r, 64U, r * 64U, r * 65U, r, kRtCoreAny, &seed);
  }
  if (!AddFirPlan(0U, 32U, &seed)) {
    return false;
  }
  const FirPlan* p5 = &rt_shared.plans[0];
  for (uint32_t n = 0U; n < 128U; ++n) {
    rt_shared.fir_in[256U + n] =
        (int16_t)((int32_t)(RngNext(&seed) & 65535U) - 32768);
  }
  for (uint32_t c = 0U; c < 2U; ++c) {
    RtJob* j = &rt_shared.jobs[3U + c];
    j->op = kRtOpFir;
    j->samples = 64U;
    j->input_offset = (uint16_t)(256U + c * 64U);
    j->output_offset = (uint16_t)(195U + c * 65U);
    j->aux = 0U;
    j->param = (c == 0U) ? 0 : 31;
    j->eligible_mask = kRtCoreAny;
    for (uint32_t n = 0U; n < 64U; ++n) {
      const uint32_t g = c * 64U + n;
      int64_t acc = 0;
      for (uint32_t k = 0U; k < 32U && k <= g; ++k) {
        acc += (int64_t)rt_shared.fir_in[256U + g - k] * p5->coefficients[k];
      }
      expected_mid[j->output_offset + n] = (int32_t)acc;
    }
  }
  rt_shared.job_count = 5U;
  if (!ExecuteBatch(kRtPolicySteal, 1U, 1U, 1U, 1U, 0U) || !VerifyBatch()) {
    return false;
  }
  ++rbench_prechecks;
  return true;
}

static bool MeasureAll(void) {
  if (!RunPrechecks() || !CalibrateCosts()) {
    return false;
  }

  static const uint32_t kPolIds[RB_POLICIES] = {
      kRtPolicyM4Only, kRtPolicyGreedy,    kRtPolicyStatic,
      kRtPolicySteal,  kRtPolicyCostAware, kRtPolicyStaticAot};

  const RtAotPlan* aot_table =
      (rbench_core_clock_hz == 150000000U) ? kAotPlans150 : kAotPlans100;

  for (uint32_t wid = 0U; wid < RB_WORKLOADS; ++wid) {
    if (!PrepareWorkload(wid)) {
      rbench_error = 40U;
      return false;
    }
    uint32_t nf = 0U;
    uint32_t nt = 0U;
    uint32_t nr = 0U;
    uint32_t nfp = 0U;
    uint32_t ns = 0U;
    for (uint32_t j = 0U; j < rt_shared.job_count; ++j) {
      const uint8_t op = rt_shared.jobs[j].op;
      if (op == kRtOpFir) {
        ++nf;
      } else if (op == kRtOpThreshold) {
        ++nt;
      } else if (op == kRtOpReduce) {
        ++nr;
      } else if (op == kRtOpFp32Biquad) {
        ++nfp;
      } else if (op == kRtOpSort) {
        ++ns;
      }
    }

    for (uint32_t p_idx = 0U; p_idx < RB_POLICIES; ++p_idx) {
      const uint32_t policy = kPolIds[p_idx];
      // load the host-built lists before timing; this policy does no online plan
      if (policy == kRtPolicyStaticAot) {
        const RtAotPlan* ap = &aot_table[wid];
        RtLoadAotPlan(ap->m4_jobs, ap->m4_count, ap->m0_jobs, ap->m0_count);
      }
      volatile RbenchResult* res = &rbench_results[wid][p_idx];
      res->workload_id = wid;
      res->policy = policy;
      res->jobs = rt_shared.job_count;
      res->fir_jobs = nf;
      res->thresh_jobs = nt;
      res->reduce_jobs = nr;
      res->fp32_jobs = nfp;
      res->sort_jobs = ns;
      res->has_deps = rt_shared.has_deps;
      res->trials = RB_TRIALS;
      res->verified = 0U;

      uint32_t plan_acc = 0U;
      uint32_t sm4 = 0U;
      uint32_t sm0 = 0U;
      uint32_t lm4 = 0U;
      uint32_t lm0 = 0U;
      uint32_t skip = 0U;
      for (uint32_t trial = 0U; trial < RB_TRIALS + RB_WARMUPS; ++trial) {
        if (!ExecuteBatch(policy, rbench_fir_kernel[0], rbench_fir_kernel[1],
                          rbench_thresh_kernel[0], rbench_thresh_kernel[1],
                          0U) ||
            !VerifyBatch()) {
          return false;
        }
        if (trial >= RB_WARMUPS) {
          const uint32_t ti = trial - RB_WARMUPS;
          res->ticks[ti] = batch_elapsed;
          res->m4_jobs[ti] = rt_shared.completed[0];
          res->m0_jobs[ti] = rt_shared.completed[1];
          plan_acc += rt_shared.plan_ticks;
          sm4 += rt_shared.steals[0];
          sm0 += rt_shared.steals[1];
          lm4 += rt_shared.lock_acquires[0];
          lm0 += rt_shared.lock_acquires[1];
          skip += (rt_shared.m0_skipped != 0U) ? 1U : 0U;
          ++res->verified;
        }
      }
      res->plan_ticks = plan_acc / RB_TRIALS;
      res->steals_m4 = sm4;
      res->steals_m0 = sm0;
      res->locks_m4 = lm4;
      res->locks_m0 = lm0;
      res->m0_skipped_trials = skip;
      ++rbench_records;
    }

    // collect traces separately so timestamp writes do not affect batch medians
    for (uint32_t t_idx = 0U; t_idx < RB_TRACE_POLICIES; ++t_idx) {
      const uint32_t t_pol = kPolIds[t_idx + 1U];
      if (t_pol == kRtPolicyStaticAot) {
        const RtAotPlan* ap = &aot_table[wid];
        RtLoadAotPlan(ap->m4_jobs, ap->m4_count, ap->m0_jobs, ap->m0_count);
      }
      if (!SaveTrace(wid, t_idx, t_pol)) {
        return false;
      }
    }
  }

  return rbench_overlap_cases > 0U;
}

int RuntimeBenchmarkMain(void) {
  rbench_status = 1U;
  if (cybsp_init() != CY_RSLT_SUCCESS) {
    rbench_error = 1U;
    goto failed;
  }
  __enable_irq();
  Cy_SysLib_Delay(20U);
  if (rbench_cal_words != sizeof(RbenchCal) / 4U ||
      rbench_record_words != sizeof(RbenchResult) / 4U ||
      rbench_trace_words != sizeof(RbenchTrace) / 4U || !TimerInit() ||
      rt_shared.ready != 1U ||
      (rbench_core_clock_hz != 150000000U &&
       rbench_core_clock_hz != 100000000U)) {
    rbench_error = 2U;
    goto failed;
  }
  if (!MeasureAll()) {
    goto failed;
  }
  rbench_status = 2U;
  for (;;) {
    __WFI();
  }
failed:
  rbench_status = 3U;
  for (;;) {
    __WFI();
  }
}
#endif
