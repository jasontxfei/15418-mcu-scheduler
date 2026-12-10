// both cores run this code against the same shared batch state
#include "runtime.h"

#include <string.h>

#ifndef MCU_HOST_TEST
#include "cy_pdl.h"
#endif

#ifndef MCU_HOST_TEST
__attribute__((section(".runtime_shared"), aligned(8), used))
#endif
RtSharedState rt_shared;

_Static_assert(sizeof(RtSharedState) <= 0x4000U,
               "runtime exceeds 16 KiB shared SRAM");

#ifdef MCU_HOST_TEST
#include <stdatomic.h>

static atomic_flag host_lock = ATOMIC_FLAG_INIT;
static _Atomic uint32_t host_ticks = 0U;

void RtHostSetTicks(uint32_t ticks) {
  atomic_store(&host_ticks, ticks);
}

static inline void RtDmb(void) {
  atomic_thread_fence(memory_order_seq_cst);
}

static inline uint32_t RtNowTicks(void) {
  return atomic_load(&host_ticks);
}

static inline void RtNop(void) {}

static bool RtLockAcquire(uint32_t core) {
  (void)core;
  while (atomic_flag_test_and_set_explicit(&host_lock, memory_order_acquire)) {
  }
  return true;
}

static void RtLockRelease(uint32_t core) {
  (void)core;
  atomic_flag_clear_explicit(&host_lock, memory_order_release);
}
#else
_Static_assert(RT_NOTIFY_CHANNEL >= CY_IPC_CHAN_USER, "reserved notify chan");
_Static_assert(RT_CLAIM_CHANNEL >= CY_IPC_CHAN_USER, "reserved claim chan");

static inline void RtDmb(void) {
  __DMB();
}

static inline uint32_t RtNowTicks(void) {
  // finish pending memory accesses before reading the common timer
  __DSB();
  return Cy_TCPWM_Counter_GetCounter(TCPWM0, 0U);
}

static inline void RtNop(void) {
  __NOP();
}

static bool RtLockAcquire(uint32_t core) {
  IPC_STRUCT_Type* lock = Cy_IPC_Drv_GetIpcBaseAddress(RT_CLAIM_CHANNEL);
  uint32_t attempt = 0U;
  while (Cy_IPC_Drv_LockAcquire(lock) != CY_IPC_DRV_SUCCESS) {
    if (++attempt == 200000U) {
      rt_shared.error[core] = 1U;
      return false;
    }
  }
  __DMB();
  return true;
}

static void RtLockRelease(uint32_t core) {
  // publish shared-state changes before the other core can take the lock
  __DMB();
  IPC_STRUCT_Type* lock = Cy_IPC_Drv_GetIpcBaseAddress(RT_CLAIM_CHANNEL);
  if (Cy_IPC_Drv_LockRelease(lock, CY_IPC_NO_NOTIFICATION) !=
      CY_IPC_DRV_SUCCESS) {
    rt_shared.error[core] = 2U;
  }
}
#endif

static bool IsEligible(uint32_t job_id, uint32_t core) {
  return (rt_shared.jobs[job_id].eligible_mask & (1U << core)) != 0U;
}

static bool HasUnclaimedEligibleJob(uint32_t core) {
  for (uint32_t j = 0U; j < rt_shared.job_count; ++j) {
    if (rt_shared.jobs[j].state == kRtStateUnclaimed && IsEligible(j, core)) {
      return true;
    }
  }
  return false;
}

// Estimates the longest remaining dependency path from each job so schedulers
// prioritize work on critical chains. Assumes job IDs are topological.
static void ComputeUpwardRanks(void) {
  for (uint32_t idx = rt_shared.job_count; idx > 0U; --idx) {
    const uint32_t j = idx - 1U;
    const RtJob* job = &rt_shared.jobs[j];
    uint32_t self_cost = (job->est_ticks[0] + job->est_ticks[1]) >> 1U;
    if (self_cost == 0U) {
      self_cost = 1U;
    }
    uint32_t max_succ = 0U;
    for (uint32_t k = 0U; k < job->succ_count; ++k) {
      const uint32_t s = rt_shared.edges[job->succ_start + k];
      if (rt_shared.job_rank[s] > max_succ) {
        max_succ = rt_shared.job_rank[s];
      }
    }
    rt_shared.job_rank[j] = self_cost + max_succ;
  }
}

// Claims |job_id| for |core|. Caller must hold the claim lock.
static void MarkClaimed(uint32_t job_id, uint32_t core) {
  RtJob* job = &rt_shared.jobs[job_id];
  if (job->state != kRtStateUnclaimed || job->claims != 0U ||
      !IsEligible(job_id, core)) {
    rt_shared.error[core] = 3U;
  }
  job->owner = (uint8_t)core;
  ++job->claims;
  job->state = kRtStateRunning;
  ++rt_shared.claimed_count;
  rt_shared.ready_mask &= ~(1UL << job_id);
  // this estimate tracks unclaimed work, regardless of which core claims it
  if (rt_shared.remaining_m4_total >= job->est_ticks[0]) {
    rt_shared.remaining_m4_total -= job->est_ticks[0];
  } else {
    rt_shared.remaining_m4_total = 0U;
  }
}

static bool ExecuteFirOp(const RtJob* job, uint32_t core) {
  // leave room after the output for the guard checked by the benchmark
  if (job->aux >= RT_MAX_FIR_PLANS || job->samples > 1024U || job->param < 0 ||
      job->input_offset > RT_FIR_POOL_SAMPLES ||
      job->samples > RT_FIR_POOL_SAMPLES - job->input_offset ||
      job->output_offset >= RT_MID_POOL_SAMPLES ||
      job->samples >= RT_MID_POOL_SAMPLES - job->output_offset ||
      rt_shared.plans[job->aux].tap_count == 0U ||
      rt_shared.plans[job->aux].tap_count > FIR_MAX_TAPS) {
    return false;
  }
  // halo samples should already exist before this job's input slice
  const uint32_t hist = (uint32_t)job->param;
  if (hist > job->input_offset ||
      (hist > 0U && hist >= rt_shared.plans[job->aux].tap_count)) {
    return false;
  }
  const FirPlan* plan = &rt_shared.plans[job->aux];
  const int16_t* in = rt_shared.fir_in + job->input_offset;
  int32_t* out = rt_shared.mid_buf + job->output_offset;
  const bool use_dsp = (rt_shared.fir_kernel[core] != 0U);
  if (hist == 0U) {
    if (use_dsp) {
      FirFilterDsp(plan, in, out, job->samples);
    } else {
      FirFilterScalar(plan, in, out, job->samples);
    }
  } else {
    if (use_dsp) {
      FirFilterHaloDsp(plan, in, hist, out, job->samples);
    } else {
      FirFilterHaloScalar(plan, in, hist, out, job->samples);
    }
  }
  return true;
}

static bool ExecuteReduceOp(uint32_t id, const RtJob* job) {
  if (job->aux >= RT_MAX_REDUCE_OUT) {
    return false;
  }
  // DAG reduction reads each predecessor slice separately to skip its guard
  if (rt_shared.pred_count[id] > 0U) {
    uint32_t total = 0U;
    const uint32_t pstart = rt_shared.pred_start[id];
    const uint32_t pcount = rt_shared.pred_count[id];
    for (uint32_t k = 0U; k < pcount; ++k) {
      const uint32_t pid = rt_shared.pred_edges[pstart + k];
      if (pid >= rt_shared.job_count) {
        return false;
      }
      const RtJob* pjob = &rt_shared.jobs[pid];
      if (pjob->output_offset >= RT_MASK_POOL_SAMPLES ||
          pjob->samples >= RT_MASK_POOL_SAMPLES - pjob->output_offset) {
        return false;
      }
      total +=
          MaskReduceCount(rt_shared.mask_buf + pjob->output_offset,
                          pjob->samples);
    }
    rt_shared.reduce_out[job->aux] = total;
    return true;
  }
  if (job->input_offset > RT_MASK_POOL_SAMPLES ||
      job->samples > RT_MASK_POOL_SAMPLES - job->input_offset) {
    return false;
  }
  rt_shared.reduce_out[job->aux] =
      MaskReduceCount(rt_shared.mask_buf + job->input_offset, job->samples);
  return true;
}

// either core can finish a producer, so dependency updates share one lock
static void PropagateDependencies(uint32_t id, RtJob* job, uint32_t core) {
  const bool use_lock =
      (rt_shared.policy != kRtPolicyM0Only &&
       rt_shared.policy != kRtPolicyM4Only && rt_shared.m0_skipped == 0U);
  if (use_lock && !RtLockAcquire(core)) {
    return;
  }
  ++rt_shared.lock_acquires[core];

  // mark this consumer finished, keep buffers allocated for the batch
  const uint32_t pstart = rt_shared.pred_start[id];
  const uint32_t pcount = rt_shared.pred_count[id];
  for (uint32_t k = 0U; k < pcount; ++k) {
    const uint32_t pid = rt_shared.pred_edges[pstart + k];
    if (rt_shared.live_refs[pid] == 0U) {
      rt_shared.error[core] = 5U;
    } else {
      --rt_shared.live_refs[pid];
    }
  }

  const uint32_t sstart = job->succ_start;
  const uint32_t scount = job->succ_count;
  for (uint32_t k = 0U; k < scount; ++k) {
    const uint32_t sid = rt_shared.edges[sstart + k];
    RtJob* sjob = &rt_shared.jobs[sid];
    if (sjob->remaining_deps == 0U) {
      rt_shared.error[core] = 6U;
      continue;
    }
    --sjob->remaining_deps;
    // a consumer becomes ready only after its last producer finishes
    if (sjob->remaining_deps == 0U) {
      if (rt_shared.pending_deps_jobs > 0U) {
        --rt_shared.pending_deps_jobs;
      }
      rt_shared.ready_mask |= (1UL << sid);
      if (rt_shared.policy == kRtPolicySteal) {
        // keep new work on the producing core when its capabilities allow it
        uint32_t target = IsEligible(sid, core) ? core : (1U - core);
        const uint32_t tail = rt_shared.q_tail[target];
        if (tail < RT_MAX_JOBS) {
          rt_shared.queue_items[target][tail] = (uint8_t)sid;
          RtDmb();
          rt_shared.q_tail[target] = tail + 1U;
        } else {
          rt_shared.error[core] = 7U;
        }
      }
    }
  }

  if (use_lock) {
    RtLockRelease(core);
  }
}

static void ExecuteJob(uint32_t id, uint32_t core) {
  RtJob* job = &rt_shared.jobs[id];
  bool valid = true;

  if (rt_shared.trace != 0U) {
    RtDmb();
    job->start_tick = RtNowTicks();
  }

  switch (job->op) {
    case kRtOpNoop:
      break;

    case kRtOpFir:
      valid = ExecuteFirOp(job, core);
      break;

    case kRtOpFp32Biquad:
      if (job->samples > 1024U || job->input_offset > RT_FIR_POOL_SAMPLES ||
          job->samples > RT_FIR_POOL_SAMPLES - job->input_offset ||
          job->output_offset >= RT_MID_POOL_SAMPLES ||
          job->samples >= RT_MID_POOL_SAMPLES - job->output_offset) {
        valid = false;
        break;
      }
      Fp32BiquadI16ToBits(rt_shared.fir_in + job->input_offset,
                           rt_shared.mid_buf + job->output_offset,
                           job->samples);
      break;

    case kRtOpSort:
      if (job->samples > 1024U || job->input_offset > RT_FIR_POOL_SAMPLES ||
          job->samples > RT_FIR_POOL_SAMPLES - job->input_offset ||
          job->output_offset >= RT_MID_POOL_SAMPLES ||
          job->samples >= RT_MID_POOL_SAMPLES - job->output_offset) {
        valid = false;
        break;
      }
      SortI16ToI32(rt_shared.fir_in + job->input_offset,
                    rt_shared.mid_buf + job->output_offset, job->samples);
      break;

    case kRtOpThreshold:
      if (job->input_offset > RT_MID_POOL_SAMPLES ||
          job->samples > RT_MID_POOL_SAMPLES - job->input_offset ||
          job->output_offset >= RT_MASK_POOL_SAMPLES ||
          job->samples >= RT_MASK_POOL_SAMPLES - job->output_offset) {
        valid = false;
        break;
      }
      if (rt_shared.thresh_kernel[core] == 0U) {
        ThresholdScalar(rt_shared.mid_buf + job->input_offset,
                        rt_shared.mask_buf + job->output_offset, job->samples,
                        job->param);
      } else {
        ThresholdFast(rt_shared.mid_buf + job->input_offset,
                      rt_shared.mask_buf + job->output_offset, job->samples,
                      job->param);
      }
      break;

    case kRtOpReduce:
      valid = ExecuteReduceOp(id, job);
      break;

    default:
      valid = false;
      break;
  }

  if (!valid) {
    rt_shared.error[core] = 4U;
    return;
  }

  // the trace ends before completion bookkeeping and dependency updates
  if (rt_shared.trace != 0U) {
    RtDmb();
    job->end_tick = RtNowTicks();
  }

  // make output writes visible before publishing completion to the other core
  RtDmb();
  job->state = kRtStateDone;
  ++rt_shared.completed[core];

  if (rt_shared.has_deps != 0U &&
      (job->succ_count > 0U || rt_shared.pred_count[id] > 0U)) {
    PropagateDependencies(id, job, core);
  }
}

void RtLoadAotPlan(const uint8_t* m4_jobs, uint32_t m4_count,
                   const uint8_t* m0_jobs, uint32_t m0_count) {
  if (m4_count > RT_MAX_JOBS) {
    m4_count = RT_MAX_JOBS;
  }
  if (m0_count > RT_MAX_JOBS) {
    m0_count = RT_MAX_JOBS;
  }
  for (uint32_t i = 0U; i < m4_count; ++i) {
    rt_shared.queue_items[0][i] = m4_jobs[i];
  }
  for (uint32_t i = 0U; i < m0_count; ++i) {
    rt_shared.queue_items[1][i] = m0_jobs[i];
  }
  rt_shared.q_head[0] = 0U;
  rt_shared.q_head[1] = 0U;
  rt_shared.q_tail[0] = m4_count;
  rt_shared.q_tail[1] = m0_count;
  rt_shared.m0_skipped = (m0_count == 0U) ? 1U : 0U;
}

// reset execution metadata while keeping the prepared inputs and job layout
void RtResetBatchState(uint32_t policy, uint32_t fir_k4, uint32_t fir_k0,
                       uint32_t thresh_k4, uint32_t thresh_k0, uint32_t trace) {
  rt_shared.policy = policy;
  rt_shared.fir_kernel[0] = fir_k4;
  rt_shared.fir_kernel[1] = fir_k0;
  rt_shared.thresh_kernel[0] = thresh_k4;
  rt_shared.thresh_kernel[1] = thresh_k0;
  rt_shared.trace = trace;

  rt_shared.ready_mask = 0U;
  rt_shared.claimed_count = 0U;
  rt_shared.m0_skipped =
      (policy == kRtPolicyStaticAot && rt_shared.q_tail[1] == 0U) ? 1U : 0U;
  rt_shared.m4_active_est_end = 0U;
  rt_shared.plan_ticks = 0U;
  rt_shared.remaining_m4_total = 0U;
  rt_shared.pending_deps_jobs = 0U;

  for (uint32_t c = 0U; c < 2U; ++c) {
    rt_shared.done_epoch[c] = 0U;
    rt_shared.completed[c] = 0U;
    rt_shared.error[c] = 0U;
    rt_shared.steals[c] = 0U;
    rt_shared.lock_acquires[c] = 0U;
    rt_shared.q_head[c] = 0U;
    // Preserve preloaded AOT lists; other policies populate queues dynamically.
    if (policy != kRtPolicyStaticAot) {
      rt_shared.q_tail[c] = 0U;
    }
  }

  for (uint32_t j = 0U; j < rt_shared.job_count; ++j) {
    RtJob* job = &rt_shared.jobs[j];
    job->state = kRtStateUnclaimed;
    job->owner = 0xFFU;
    job->claims = 0U;
    job->remaining_deps = rt_shared.initial_deps[j];
    rt_shared.live_refs[j] = rt_shared.initial_refs[j];
    rt_shared.job_rank[j] = 0U;
    if (trace != 0U) {
      job->start_tick = 0U;
      job->end_tick = 0U;
    }
    if (job->remaining_deps == 0U) {
      rt_shared.ready_mask |= (1UL << j);
    } else {
      ++rt_shared.pending_deps_jobs;
    }
    rt_shared.remaining_m4_total += job->est_ticks[0];
  }
}

// Plans a static Earliest-Finish-Time assignment on M4 before batch launch.
static void PlanStaticAssignment(void) {
  uint8_t order[RT_MAX_JOBS];
  const uint32_t n = rt_shared.job_count;
  for (uint32_t i = 0U; i < n; ++i) {
    order[i] = (uint8_t)i;
  }

  if (rt_shared.has_deps != 0U) {
    // schedule long dependency chains first so later stages can start sooner
    ComputeUpwardRanks();
    for (uint32_t i = 1U; i < n; ++i) {
      const uint8_t key = order[i];
      const uint32_t key_rank = rt_shared.job_rank[key];
      uint32_t pos = i;
      while (pos > 0U) {
        const uint8_t prev = order[pos - 1U];
        const uint32_t prev_rank = rt_shared.job_rank[prev];
        if (prev_rank > key_rank || (prev_rank == key_rank && prev < key)) {
          break;
        }
        order[pos] = prev;
        --pos;
      }
      order[pos] = key;
    }
  } else {
    // for independent jobs, place the longest estimated jobs first
    for (uint32_t i = 1U; i < n; ++i) {
      const uint8_t key = order[i];
      const RtJob* kj = &rt_shared.jobs[key];
      const uint32_t kmax =
          (kj->est_ticks[0] > kj->est_ticks[1]) ? kj->est_ticks[0]
                                                : kj->est_ticks[1];
      uint32_t pos = i;
      while (pos > 0U) {
        const uint8_t prev = order[pos - 1U];
        const RtJob* pj = &rt_shared.jobs[prev];
        const uint32_t pmax =
            (pj->est_ticks[0] > pj->est_ticks[1]) ? pj->est_ticks[0]
                                                  : pj->est_ticks[1];
        if (pmax > kmax || (pmax == kmax && prev < key)) {
          break;
        }
        order[pos] = prev;
        --pos;
      }
      order[pos] = key;
    }
  }

  uint32_t core_avail[2] = {0U, 0U};
  uint32_t pred_finish[RT_MAX_JOBS];
  uint8_t pred_core[RT_MAX_JOBS];
  memset(pred_finish, 0, sizeof(pred_finish));
  memset(pred_core, 0, sizeof(pred_core));

  for (uint32_t idx = 0U; idx < n; ++idx) {
    const uint32_t j = order[idx];
    const RtJob* job = &rt_shared.jobs[j];
    uint32_t finish[2] = {UINT32_MAX, UINT32_MAX};

    for (uint32_t c = 0U; c < 2U; ++c) {
      if (!IsEligible(j, c)) {
        continue;
      }
      // start after both this core and all of the job's inputs are ready
      uint32_t pred_ready = 0U;
      if (rt_shared.has_deps != 0U) {
        const uint32_t pstart = rt_shared.pred_start[j];
        const uint32_t pcount = rt_shared.pred_count[j];
        for (uint32_t k = 0U; k < pcount; ++k) {
          const uint32_t pid = rt_shared.pred_edges[pstart + k];
          uint32_t ready_t = pred_finish[pid];
          // charge the handoff estimate when producer and consumer differ
          if (pred_core[pid] != c) {
            ready_t += rt_shared.handoff_cost_ticks;
          }
          if (ready_t > pred_ready) {
            pred_ready = ready_t;
          }
        }
      }
      // waking M0+ is a once-per-batch cost, charged to its first job
      const uint32_t coord = (c == 1U && rt_shared.q_tail[1] == 0U)
                                 ? rt_shared.wake_cost_ticks
                                 : 0U;
      const uint32_t start =
          (core_avail[c] > pred_ready) ? core_avail[c] : pred_ready;
      finish[c] = start + job->est_ticks[c] + coord;
    }

    // keep ties on M4 so an equal estimate does not trigger extra offloading
    const uint32_t best_c = (finish[0] <= finish[1]) ? 0U : 1U;
    const uint32_t tail = rt_shared.q_tail[best_c];
    rt_shared.queue_items[best_c][tail] = (uint8_t)j;
    rt_shared.q_tail[best_c] = tail + 1U;
    core_avail[best_c] = finish[best_c];
    pred_finish[j] = finish[best_c];
    pred_core[j] = (uint8_t)best_c;
  }

  // no M0+ jobs planned, leave that core asleep
  if (rt_shared.q_tail[1] == 0U) {
    rt_shared.m0_skipped = 1U;
  }
}

// Seeds work-stealing deques by splitting M0+-eligible ready jobs evenly.
static void InitStealDeques(void) {
  uint8_t m0_capable[RT_MAX_JOBS];
  uint32_t m0_cap_count = 0U;

  for (uint32_t j = 0U; j < rt_shared.job_count; ++j) {
    if (rt_shared.jobs[j].remaining_deps != 0U) {
      continue;
    }
    if (!IsEligible(j, 1U)) {
      rt_shared.queue_items[0][rt_shared.q_tail[0]++] = (uint8_t)j;
    } else {
      m0_capable[m0_cap_count++] = (uint8_t)j;
    }
  }

  // only ready jobs enter the initial queues; producers unlock the rest
  // split by job count here, without using execution-cost estimates
  const uint32_t m4_share = (m0_cap_count + 1U) / 2U;
  for (uint32_t i = 0U; i < m0_cap_count; ++i) {
    const uint32_t target = (i < m4_share) ? 0U : 1U;
    rt_shared.queue_items[target][rt_shared.q_tail[target]++] = m0_capable[i];
  }
}

// Builds opposite affinity preference lists for M4 and M0+ and gates out M0+
// offloading when simulation shows zero-lock solo M4 finishes sooner.
static void PrepareCostAware(void) {
  if (rt_shared.has_deps != 0U) {
    ComputeUpwardRanks();
  }

  const uint32_t n = rt_shared.job_count;
  if (n == 0U) {
    rt_shared.m0_skipped = 1U;
    return;
  }

  // compute affinities once on M4 instead of doing this under the claim lock
  // a larger ratio means the job is relatively more expensive on M0+
  uint32_t ratio[RT_MAX_JOBS];
  uint32_t total_m4 = 0U;
  uint32_t min_m0_plus_wake = UINT32_MAX;
  for (uint32_t j = 0U; j < n; ++j) {
    const uint32_t e4 = rt_shared.jobs[j].est_ticks[0];
    const uint32_t e0 = rt_shared.jobs[j].est_ticks[1];
    const uint32_t denom = (e4 > 0U) ? e4 : 1U;
    // avoid overflow
    if (e0 < (1U << 22U)) {
      ratio[j] = (e0 << 10U) / denom;
    } else {
      ratio[j] = e0 / ((denom >> 10U) + 1U);
    }
    total_m4 += e4;
    if (IsEligible(j, 1U)) {
      const uint32_t m0_cost = e0 + rt_shared.wake_cost_ticks;
      if (m0_cost < min_m0_plus_wake) {
        min_m0_plus_wake = m0_cost;
      }
    }
    rt_shared.queue_items[0][j] = (uint8_t)j;
  }

  // skip offloading if even the cheapest M0+ job or coordination costs lose
  if (min_m0_plus_wake >= total_m4 ||
      total_m4 <=
          rt_shared.wake_cost_ticks + (n * rt_shared.claim_cost_ticks) / 2U) {
    rt_shared.m0_skipped = 1U;
    return;
  }

  // M4 prefers critical chains, then jobs with the largest M0+ slowdown
  for (uint32_t i = 1U; i < n; ++i) {
    const uint8_t k4 = rt_shared.queue_items[0][i];
    const uint32_t kr4 = ratio[k4];
    const uint32_t drank = rt_shared.job_rank[k4];
    const uint32_t ke4 = rt_shared.jobs[k4].est_ticks[0];
    uint32_t p4 = i;
    while (p4 > 0U) {
      const uint8_t prev = rt_shared.queue_items[0][p4 - 1U];
      bool move = false;
      if (rt_shared.has_deps != 0U && drank != rt_shared.job_rank[prev]) {
        move = (drank > rt_shared.job_rank[prev]);
      } else if (kr4 != ratio[prev]) {
        move = (kr4 > ratio[prev]);
      } else if (ke4 != rt_shared.jobs[prev].est_ticks[0]) {
        move = (ke4 > rt_shared.jobs[prev].est_ticks[0]);
      } else {
        move = (k4 < prev);
      }
      if (!move) {
        break;
      }
      rt_shared.queue_items[0][p4] = prev;
      --p4;
    }
    rt_shared.queue_items[0][p4] = k4;
  }

  // these are preference lists, not ownership
  if (rt_shared.has_deps == 0U) {
    for (uint32_t i = 0U; i < n; ++i) {
      rt_shared.queue_items[1][i] = rt_shared.queue_items[0][n - 1U - i];
    }
  } else {
    for (uint32_t i = 0U; i < n; ++i) {
      rt_shared.queue_items[1][i] = (uint8_t)i;
    }
    // M0+ prefers low slowdown ratios, then shorter M0+ execution times
    for (uint32_t i = 1U; i < n; ++i) {
      const uint8_t k0 = rt_shared.queue_items[1][i];
      const uint32_t kr0 = ratio[k0];
      const uint32_t ke0 = rt_shared.jobs[k0].est_ticks[1];
      uint32_t p0 = i;
      while (p0 > 0U) {
        const uint8_t prev = rt_shared.queue_items[1][p0 - 1U];
        bool move = false;
        if (kr0 != ratio[prev]) {
          move = (kr0 < ratio[prev]);
        } else if (ke0 != rt_shared.jobs[prev].est_ticks[1]) {
          move = (ke0 < rt_shared.jobs[prev].est_ticks[1]);
        } else {
          move = (k0 < prev);
        }
        if (!move) {
          break;
        }
        rt_shared.queue_items[1][p0] = prev;
        --p0;
      }
      rt_shared.queue_items[1][p0] = k0;
    }
  }
  rt_shared.q_head[0] = 0U;
  rt_shared.q_head[1] = 0U;
  rt_shared.q_tail[0] = n;
  rt_shared.q_tail[1] = n;

  // quickly preview whether offloading can beat M4-only execution
  // this preview omits dependency release times and concurrent SRAM contention
  uint8_t sim_done[RT_MAX_JOBS];
  memset(sim_done, 0, n);
  uint32_t avail4 = 0U;
  uint32_t avail0 = rt_shared.wake_cost_ticks;
  uint32_t i4 = 0U;
  uint32_t i0 = 0U;
  uint32_t taken0 = 0U;
  const uint32_t claim = rt_shared.claim_cost_ticks;

  for (uint32_t step = 0U; step < n; ++step) {
    while (i4 < n && (sim_done[rt_shared.queue_items[0][i4]] ||
                      !IsEligible(rt_shared.queue_items[0][i4], 0U))) {
      ++i4;
    }
    while (i0 < n && (sim_done[rt_shared.queue_items[1][i0]] ||
                      !IsEligible(rt_shared.queue_items[1][i0], 1U))) {
      ++i0;
    }
    const bool can4 = (i4 < n);
    const bool can0 = (i0 < n);
    if (!can4 && !can0) {
      break;
    }
    if (can0 && (!can4 || avail0 <= avail4)) {
      const uint32_t j0 = rt_shared.queue_items[1][i0];
      const uint32_t finish0 = avail0 + claim + rt_shared.jobs[j0].est_ticks[1];
      if (finish0 < total_m4) {
        sim_done[j0] = 1U;
        avail0 = finish0;
        ++taken0;
        continue;
      }
    }
    if (can4) {
      const uint32_t j4 = rt_shared.queue_items[0][i4];
      sim_done[j4] = 1U;
      avail4 += claim + rt_shared.jobs[j4].est_ticks[0];
    } else {
      const uint32_t j0 = rt_shared.queue_items[1][i0];
      sim_done[j0] = 1U;
      avail0 += claim + rt_shared.jobs[j0].est_ticks[1];
      ++taken0;
    }
  }

  // use the preview only as a gate; ready-job claims still happen at runtime
  const uint32_t est_par = (taken0 > 0U && avail0 > avail4) ? avail0 : avail4;
  if (taken0 == 0U || est_par >= total_m4) {
    rt_shared.m0_skipped = 1U;
  }
}

bool RtM4PrepareAndStart(uint32_t generation, bool* woke_m0_out) {
  bool wake_m0 = false;
  rt_shared.plan_ticks = 0U;

  if (rt_shared.policy == kRtPolicyM0Only) {
    wake_m0 = true;
  } else if (rt_shared.policy == kRtPolicyGreedy) {
    wake_m0 = (rt_shared.job_count > 0U);
  } else if (rt_shared.policy == kRtPolicyStatic) {
    const uint32_t p0 = RtNowTicks();
    PlanStaticAssignment();
    rt_shared.plan_ticks = RtNowTicks() - p0;
    wake_m0 = (rt_shared.m0_skipped == 0U);
  } else if (rt_shared.policy == kRtPolicySteal) {
    const uint32_t p0 = RtNowTicks();
    InitStealDeques();
    rt_shared.plan_ticks = RtNowTicks() - p0;
    wake_m0 = (rt_shared.q_tail[1] > 0U || rt_shared.has_deps != 0U ||
               rt_shared.q_tail[0] > 1U);
  } else if (rt_shared.policy == kRtPolicyCostAware) {
    const uint32_t p0 = RtNowTicks();
    PrepareCostAware();
    rt_shared.plan_ticks = RtNowTicks() - p0;
    wake_m0 = (rt_shared.m0_skipped == 0U);
  } else if (rt_shared.policy == kRtPolicyStaticAot) {
    rt_shared.plan_ticks = 0U;
    wake_m0 = (rt_shared.q_tail[1] > 0U);
  }

  // finish preparing shared state before publishing the new batch number
  RtDmb();
  rt_shared.epoch = generation;
  RtDmb();

  if (woke_m0_out != NULL) {
    *woke_m0_out = wake_m0;
  }
#ifndef MCU_HOST_TEST
  if (wake_m0) {
    return RtNotifyWorker(generation);
  }
#endif
  return true;
}

// claim the first ready compatible job, then compute outside the lock
static void RunGreedyLoop(uint32_t core) {
  for (;;) {
    if (!RtLockAcquire(core)) {
      return;
    }
    ++rt_shared.lock_acquires[core];

    uint32_t picked = RT_NO_JOB;
    const uint32_t mask = rt_shared.ready_mask;
    for (uint32_t j = 0U; j < rt_shared.job_count; ++j) {
      if (((mask >> j) & 1U) != 0U && IsEligible(j, core)) {
        picked = j;
        break;
      }
    }
    if (picked != RT_NO_JOB) {
      MarkClaimed(picked, core);
    }
    const bool all_claimed = (rt_shared.claimed_count >= rt_shared.job_count);
    const bool more_for_me =
        (picked != RT_NO_JOB) ||
        (!all_claimed && HasUnclaimedEligibleJob(core));
    RtLockRelease(core);

    if (picked != RT_NO_JOB) {
      ExecuteJob(picked, core);
      if (rt_shared.error[core] != 0U) {
        return;
      }
    } else if (all_claimed || !more_for_me) {
      return;
    } else {
      RtNop();
    }
  }
}

// disjoint lists avoid claim locks, DAG completion still updates shared state
static void RunStaticLoop(uint32_t core) {
  if (rt_shared.m0_skipped != 0U && core == 1U) {
    return;
  }
  const uint32_t count = rt_shared.q_tail[core];
  for (uint32_t i = 0U; i < count; ++i) {
    const uint32_t id = rt_shared.queue_items[core][i];
    RtJob* job = &rt_shared.jobs[id];
    if (rt_shared.has_deps != 0U) {
      uint32_t spins = 0U;
      // another core may still be producing this fixed-list job's input
      while (job->remaining_deps > 0U) {
        RtDmb();
        RtNop();
        if (rt_shared.error[0] != 0U || rt_shared.error[1] != 0U ||
            ++spins == 50000000U) {
          rt_shared.error[core] = 8U;
          return;
        }
      }
    }
    if (job->state != kRtStateUnclaimed || job->claims != 0U ||
        !IsEligible(id, core)) {
      rt_shared.error[core] = 3U;
      return;
    }
    job->owner = (uint8_t)core;
    job->claims = 1U;
    job->state = kRtStateRunning;
    ExecuteJob(id, core);
    if (rt_shared.error[core] != 0U) {
      return;
    }
  }
  if (core == 0U && rt_shared.m0_skipped != 0U) {
    rt_shared.claimed_count = rt_shared.job_count;
  }
}

// take from the front locally, or steal compatible work from the peer's back
// both paths use the same lock because queue positions can change on either core
static void RunStealLoop(uint32_t core) {
  const uint32_t other = 1U - core;
  for (;;) {
    if (!RtLockAcquire(core)) {
      return;
    }
    ++rt_shared.lock_acquires[core];

    uint32_t picked = RT_NO_JOB;
    const uint32_t head = rt_shared.q_head[core];
    const uint32_t tail = rt_shared.q_tail[core];
    if (head < tail) {
      for (uint32_t idx = head; idx < tail; ++idx) {
        const uint32_t cand = rt_shared.queue_items[core][idx];
        if (IsEligible(cand, core)) {
          picked = cand;
          for (uint32_t s = idx; s > head; --s) {
            rt_shared.queue_items[core][s] =
                rt_shared.queue_items[core][s - 1U];
          }
          rt_shared.q_head[core] = head + 1U;
          break;
        }
      }
    }
    if (picked == RT_NO_JOB) {
      const uint32_t ohead = rt_shared.q_head[other];
      const uint32_t otail = rt_shared.q_tail[other];
      if (ohead < otail) {
        for (uint32_t idx = otail; idx > ohead; --idx) {
          const uint32_t pos = idx - 1U;
          const uint32_t cand = rt_shared.queue_items[other][pos];
          if (IsEligible(cand, core)) {
            picked = cand;
            for (uint32_t s = pos; s + 1U < otail; ++s) {
              rt_shared.queue_items[other][s] =
                  rt_shared.queue_items[other][s + 1U];
            }
            rt_shared.q_tail[other] = otail - 1U;
            ++rt_shared.steals[core];
            break;
          }
        }
      }
    }
    if (picked != RT_NO_JOB) {
      MarkClaimed(picked, core);
    }
    const bool all_claimed = (rt_shared.claimed_count >= rt_shared.job_count);
    const bool more_for_me =
        (picked != RT_NO_JOB) ||
        (!all_claimed && HasUnclaimedEligibleJob(core));
    RtLockRelease(core);

    if (picked != RT_NO_JOB) {
      ExecuteJob(picked, core);
      if (rt_shared.error[core] != 0U) {
        return;
      }
    } else if (all_claimed || !more_for_me) {
      return;
    } else {
      RtNop();
    }
  }
}

static void RunCostAwareLoop(uint32_t core) {
  if (rt_shared.m0_skipped != 0U) {
    // a rejected offload plan runs directly on M4 without per-job claim locks
    if (core == 1U) {
      return;
    }
    for (uint32_t j = 0U; j < rt_shared.job_count; ++j) {
      RtJob* job = &rt_shared.jobs[j];
      job->owner = 0U;
      job->claims = 1U;
      job->state = kRtStateRunning;
      ExecuteJob(j, 0U);
      if (rt_shared.error[0] != 0U) {
        return;
      }
    }
    rt_shared.claimed_count = rt_shared.job_count;
    return;
  }

  const uint32_t n = rt_shared.job_count;
  for (;;) {
    if (!RtLockAcquire(core)) {
      return;
    }
    ++rt_shared.lock_acquires[core];

    uint32_t picked = RT_NO_JOB;
    bool m0_declined_tail = false;
    const uint32_t mask = rt_shared.ready_mask;

    for (uint32_t i = 0U; i < n; ++i) {
      const uint32_t j = rt_shared.queue_items[core][i];
      if (((mask >> j) & 1U) != 0U && IsEligible(j, core)) {
        picked = j;
        break;
      }
    }

    // Prevent M0+ from claiming a late job that would outlast M4.
    if (picked != RT_NO_JOB && core == 1U) {
      const uint32_t t_now = RtNowTicks();
      const int32_t m4_active = (int32_t)(rt_shared.m4_active_est_end - t_now);
      // compare against M4's active job plus all still-unclaimed work
      const uint32_t rem_m4 = (m4_active > 0 ? (uint32_t)m4_active : 0U) +
                              rt_shared.remaining_m4_total;
      const uint32_t m0_finish =
          rt_shared.jobs[picked].est_ticks[1] + rt_shared.handoff_cost_ticks;
      if (m0_finish > rem_m4) {
        picked = RT_NO_JOB;
        m0_declined_tail = true;
      }
    }

    if (picked != RT_NO_JOB) {
      if (core == 0U) {
        rt_shared.m4_active_est_end =
            RtNowTicks() + rt_shared.jobs[picked].est_ticks[0];
      }
      MarkClaimed(picked, core);
    }

    const bool all_claimed = (rt_shared.claimed_count >= rt_shared.job_count);
    // pending dependencies can still unlock lighter work for M0+
    const bool pending_deps = (rt_shared.pending_deps_jobs > 0U);
    const bool more_for_me =
        (picked != RT_NO_JOB) ||
        (!all_claimed && !m0_declined_tail && HasUnclaimedEligibleJob(core));
    RtLockRelease(core);

    if (picked != RT_NO_JOB) {
      ExecuteJob(picked, core);
      if (rt_shared.error[core] != 0U) {
        return;
      }
      if (core == 0U) {
        rt_shared.m4_active_est_end = RtNowTicks();
      }
    } else if (all_claimed || (m0_declined_tail && !pending_deps) ||
               (!more_for_me && !pending_deps)) {
      return;
    } else {
      RtNop();
    }
  }
}

void RtRunCore(uint32_t core) {
  if (rt_shared.policy == kRtPolicyM0Only ||
      rt_shared.policy == kRtPolicyM4Only) {
    for (uint32_t j = 0U; j < rt_shared.job_count; ++j) {
      RtJob* job = &rt_shared.jobs[j];
      job->owner = (uint8_t)core;
      job->claims = 1U;
      job->state = kRtStateRunning;
      ExecuteJob(j, core);
      if (rt_shared.error[core] != 0U) {
        break;
      }
    }
    rt_shared.claimed_count = rt_shared.job_count;
  } else if (rt_shared.policy == kRtPolicyGreedy) {
    RunGreedyLoop(core);
  } else if (rt_shared.policy == kRtPolicyStatic ||
             rt_shared.policy == kRtPolicyStaticAot) {
    RunStaticLoop(core);
  } else if (rt_shared.policy == kRtPolicySteal) {
    RunStealLoop(core);
  } else if (rt_shared.policy == kRtPolicyCostAware) {
    RunCostAwareLoop(core);
  } else {
    rt_shared.error[core] = 9U;
  }

  RtDmb();
  rt_shared.done_epoch[core] = rt_shared.epoch;
  RtDmb();
}

#ifndef MCU_HOST_TEST
#if defined(CORE_NAME_CM4_0)
bool RtNotifyWorker(uint32_t epoch) {
  __DMB();
  return Cy_IPC_Drv_SendMsgWord(
             Cy_IPC_Drv_GetIpcBaseAddress(RT_NOTIFY_CHANNEL),
             1UL << RT_INTERRUPT, epoch) == CY_IPC_DRV_SUCCESS;
}

bool RtWorkerFinished(uint32_t epoch) {
  // wait for both the worker's completion marker and release of its IPC channel
  if (Cy_IPC_Drv_IsLockAcquired(
          Cy_IPC_Drv_GetIpcBaseAddress(RT_NOTIFY_CHANNEL))) {
    return false;
  }
  __DMB();
  return rt_shared.done_epoch[1] == epoch;
}
#else
volatile uint32_t rworker_interrupts = 0U;
volatile uint32_t rworker_clock_hz = 0U;
volatile uint32_t rworker_error = 0U;
static volatile uint32_t pending = 0U;
static uint32_t last_epoch = 0U;

static void WorkerInterrupt(void) {
  // the interrupt records pending work, foreground loop runs the jobs
  Cy_IPC_Drv_ClearInterrupt(Cy_IPC_Drv_GetIntrBaseAddr(RT_INTERRUPT), 0U,
                            1UL << RT_NOTIFY_CHANNEL);
  ++rworker_interrupts;
  pending = 1U;
  __DSB();
}

bool RtWorkerInit(void) {
  memset(&rt_shared, 0, sizeof(rt_shared));
  rt_shared.guard_begin = RT_GUARD;
  rt_shared.guard_end = RT_GUARD;
  rworker_clock_hz = Cy_SysClk_ClkSlowGetFrequency();
  static const cy_stc_sysint_t kIrqConfig = {
      .intrSrc = NvicMux2_IRQn,
      .cm0pSrc = cpuss_interrupts_ipc_8_IRQn,
      .intrPriority = 2U};
  if (Cy_IPC_Drv_IsLockAcquired(
          Cy_IPC_Drv_GetIpcBaseAddress(RT_NOTIFY_CHANNEL)) ||
      Cy_IPC_Drv_IsLockAcquired(
          Cy_IPC_Drv_GetIpcBaseAddress(RT_CLAIM_CHANNEL)) ||
      Cy_SysInt_Init(&kIrqConfig, WorkerInterrupt) != CY_SYSINT_SUCCESS) {
    rworker_error = 1U;
    return false;
  }
  IPC_INTR_STRUCT_Type* irq = Cy_IPC_Drv_GetIntrBaseAddr(RT_INTERRUPT);
  Cy_IPC_Drv_ClearInterrupt(irq, 0U, 1UL << RT_NOTIFY_CHANNEL);
  Cy_IPC_Drv_SetInterruptMask(irq, 0U, 1UL << RT_NOTIFY_CHANNEL);
  NVIC_ClearPendingIRQ(NvicMux2_IRQn);
  NVIC_EnableIRQ(NvicMux2_IRQn);
  __DMB();
  rt_shared.ready = 1U;
  return true;
}

static void RunMessage(void) {
  uint32_t epoch = 0U;
  IPC_STRUCT_Type* notify = Cy_IPC_Drv_GetIpcBaseAddress(RT_NOTIFY_CHANNEL);
  if (Cy_IPC_Drv_ReadMsgWord(notify, &epoch) != CY_IPC_DRV_SUCCESS) {
    rworker_error = 2U;
    return;
  }
  __DMB();
  // reject old or mismatched notifications before reusing the shared buffers
  if (epoch <= last_epoch || epoch != rt_shared.epoch ||
      rt_shared.job_count > RT_MAX_JOBS ||
      rt_shared.policy == kRtPolicyM4Only ||
      rt_shared.policy > kRtPolicyStaticAot || rt_shared.fir_kernel[1] > 1U ||
      rt_shared.thresh_kernel[1] > 1U) {
    rworker_error = 3U;
    rt_shared.error[1] = 10U;
    __DMB();
    rt_shared.done_epoch[1] = epoch;
  } else {
    last_epoch = epoch;
    RtRunCore(1U);
  }
  // publish completion before releasing the notification channel back to M4
  __DMB();
  if (Cy_IPC_Drv_LockRelease(notify, CY_IPC_NO_NOTIFICATION) !=
      CY_IPC_DRV_SUCCESS) {
    rworker_error = 4U;
  }
}

void RtWorkerLoop(void) {
  for (;;) {
    // keep the pending check and sleep together so a wakeup is not missed
    __disable_irq();
    if (pending == 0U) {
      __DSB();
      __WFI();
    }
    __enable_irq();
    if (pending != 0U) {
      pending = 0U;
      RunMessage();
    }
  }
}
#endif
#endif
