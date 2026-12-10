#include "runtime.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#define TEST_POISON_I32 0x13572468
#define TEST_POISON_U8 0xA5U

typedef struct {
  uint32_t core;
} WorkerArg;

static void* WorkerThread(void* arg) {
  const WorkerArg* w = (const WorkerArg*)arg;
  RtRunCore(w->core);
  return NULL;
}

static void InitSharedClean(void) {
  memset(&rt_shared, 0, sizeof(rt_shared));
  rt_shared.guard_begin = RT_GUARD;
  rt_shared.guard_end = RT_GUARD;
  rt_shared.ready = 1U;
  rt_shared.wake_cost_ticks = 450U;
  rt_shared.handoff_cost_ticks = 150U;
  rt_shared.claim_cost_ticks = 100U;
  RtHostSetTicks(1000U);
}

static void PoisonOutputs(void) {
  for (uint32_t i = 0U; i < RT_MID_POOL_SAMPLES; ++i) {
    rt_shared.mid_buf[i] = TEST_POISON_I32;
  }
  for (uint32_t i = 0U; i < RT_MASK_POOL_SAMPLES; ++i) {
    rt_shared.mask_buf[i] = TEST_POISON_U8;
  }
  for (uint32_t i = 0U; i < RT_MAX_REDUCE_OUT; ++i) {
    rt_shared.reduce_out[i] = 0xDEADBEEFU;
  }
}

static void RunTwoThreads(uint32_t policy, uint32_t epoch) {
  bool woke_m0 = false;
  assert(RtM4PrepareAndStart(epoch, &woke_m0));
  if (!woke_m0) {
    RtRunCore(0U);
    rt_shared.done_epoch[1] = epoch;
    return;
  }
  pthread_t t0;
  pthread_t t1;
  WorkerArg a0 = {0U};
  WorkerArg a1 = {1U};
  assert(pthread_create(&t0, NULL, WorkerThread, &a0) == 0);
  assert(pthread_create(&t1, NULL, WorkerThread, &a1) == 0);
  assert(pthread_join(t0, NULL) == 0);
  assert(pthread_join(t1, NULL) == 0);
  (void)policy;
  assert(rt_shared.done_epoch[0] == epoch);
  assert(rt_shared.done_epoch[1] == epoch);
}

static void VerifyCommonInvariants(void) {
  assert(rt_shared.guard_begin == RT_GUARD);
  assert(rt_shared.guard_end == RT_GUARD);
  assert(rt_shared.error[0] == 0U && rt_shared.error[1] == 0U);
  assert(rt_shared.completed[0] + rt_shared.completed[1] ==
         rt_shared.job_count);
  uint32_t counts[2] = {0U, 0U};
  for (uint32_t j = 0U; j < rt_shared.job_count; ++j) {
    const RtJob* job = &rt_shared.jobs[j];
    assert(job->state == kRtStateDone);
    assert(job->owner <= 1U);
    assert(job->claims == 1U);
    assert(job->remaining_deps == 0U);
    assert((job->eligible_mask & (1U << job->owner)) != 0U);
    assert(rt_shared.live_refs[j] == 0U);
    ++counts[job->owner];
  }
  assert(counts[0] == rt_shared.completed[0]);
  assert(counts[1] == rt_shared.completed[1]);
}

static void TestStaticPriorityAndSkipGate(void) {
  InitSharedClean();
  rt_shared.job_count = 4U;
  rt_shared.has_deps = 0U;

  for (uint32_t j = 0U; j < 4U; ++j) {
    rt_shared.jobs[j].op = kRtOpNoop;
    rt_shared.jobs[j].eligible_mask = kRtCoreAny;
  }
  rt_shared.jobs[0].est_ticks[0] = 100U;
  rt_shared.jobs[0].est_ticks[1] = 300U;
  rt_shared.jobs[1].est_ticks[0] = 5000U;
  rt_shared.jobs[1].est_ticks[1] = 15000U;
  rt_shared.jobs[1].eligible_mask = kRtCoreM4Bit;
  rt_shared.jobs[2].est_ticks[0] = 1000U;
  rt_shared.jobs[2].est_ticks[1] = 2000U;
  rt_shared.jobs[3].est_ticks[0] = 200U;
  rt_shared.jobs[3].est_ticks[1] = 400U;

  RtResetBatchState(kRtPolicyStatic, 1U, 1U, 1U, 1U, 0U);
  bool woke_m0 = true;
  assert(RtM4PrepareAndStart(1U, &woke_m0));
  assert(woke_m0);
  assert(rt_shared.m0_skipped == 0U);
  assert(rt_shared.q_tail[0] == 1U && rt_shared.queue_items[0][0] == 1U);
  assert(rt_shared.q_tail[1] == 3U);
  assert(rt_shared.queue_items[1][0] == 2U);
  assert(rt_shared.queue_items[1][1] == 3U);
  assert(rt_shared.queue_items[1][2] == 0U);
  RtRunCore(0U);
  RtRunCore(1U);
  VerifyCommonInvariants();

  // Tiny batch: both Static and Cost-Aware must keep M0+ asleep.
  InitSharedClean();
  rt_shared.job_count = 4U;
  for (uint32_t j = 0U; j < 4U; ++j) {
    rt_shared.jobs[j].op = kRtOpNoop;
    rt_shared.jobs[j].eligible_mask = kRtCoreAny;
    rt_shared.jobs[j].est_ticks[0] = 50U;
    rt_shared.jobs[j].est_ticks[1] = 150U;
  }
  RtResetBatchState(kRtPolicyStatic, 1U, 1U, 1U, 1U, 0U);
  assert(RtM4PrepareAndStart(2U, &woke_m0));
  assert(!woke_m0 && rt_shared.m0_skipped == 1U);
  RtRunCore(0U);
  rt_shared.done_epoch[1] = 2U;
  VerifyCommonInvariants();
  assert(rt_shared.completed[0] == 4U && rt_shared.completed[1] == 0U);

  RtResetBatchState(kRtPolicyCostAware, 1U, 1U, 1U, 1U, 0U);
  assert(RtM4PrepareAndStart(3U, &woke_m0));
  assert(!woke_m0 && rt_shared.m0_skipped == 1U);
  RtRunCore(0U);
  rt_shared.done_epoch[1] = 3U;
  VerifyCommonInvariants();
  assert(rt_shared.completed[0] == 4U && rt_shared.completed[1] == 0U);
}

static void TestCostAwareAffinityAndStraggler(void) {
  InitSharedClean();
  rt_shared.job_count = 4U;
  rt_shared.has_deps = 0U;

  // Two heavy jobs (ratio 5x) and two lighter jobs (ratio 1.5x).
  rt_shared.jobs[0].op = kRtOpNoop;
  rt_shared.jobs[0].eligible_mask = kRtCoreAny;
  rt_shared.jobs[0].est_ticks[0] = 1000U;
  rt_shared.jobs[0].est_ticks[1] = 1500U;

  rt_shared.jobs[1].op = kRtOpNoop;
  rt_shared.jobs[1].eligible_mask = kRtCoreAny;
  rt_shared.jobs[1].est_ticks[0] = 4000U;
  rt_shared.jobs[1].est_ticks[1] = 20000U;

  rt_shared.jobs[2].op = kRtOpNoop;
  rt_shared.jobs[2].eligible_mask = kRtCoreAny;
  rt_shared.jobs[2].est_ticks[0] = 1000U;
  rt_shared.jobs[2].est_ticks[1] = 1500U;

  rt_shared.jobs[3].op = kRtOpNoop;
  rt_shared.jobs[3].eligible_mask = kRtCoreAny;
  rt_shared.jobs[3].est_ticks[0] = 4000U;
  rt_shared.jobs[3].est_ticks[1] = 20000U;

  RtResetBatchState(kRtPolicyCostAware, 1U, 1U, 1U, 1U, 0U);
  bool woke_m0 = false;
  assert(RtM4PrepareAndStart(4U, &woke_m0));
  assert(woke_m0);

  RunTwoThreads(kRtPolicyCostAware, 4U);
  VerifyCommonInvariants();
  assert(rt_shared.jobs[1].owner == 0U);
  assert(rt_shared.jobs[3].owner == 0U);
}

static void TestDagFirThresholdReduceAllPolicies(void) {
  const uint32_t kChannels = 6U;
  const uint32_t kSamples = 32U;
  const uint32_t kTaps = 4U;
  const int16_t kCoeffs[4] = {2, -1, 3, 1};
  const int32_t kThresh = 500;

  int32_t exp_mid[RT_MAX_JOBS][32];
  uint8_t exp_mask[RT_MAX_JOBS][32];
  uint32_t exp_reduce = 0U;

  const uint32_t kPolicies[] = {
      kRtPolicyM4Only,    kRtPolicyM0Only, kRtPolicyGreedy,   kRtPolicyStatic,
      kRtPolicySteal,     kRtPolicyCostAware, kRtPolicyStaticAot};

  for (size_t p_idx = 0U; p_idx < sizeof(kPolicies) / sizeof(kPolicies[0]);
       ++p_idx) {
    const uint32_t policy = kPolicies[p_idx];
    InitSharedClean();
    PoisonOutputs();

    assert(FirPlanInit(&rt_shared.plans[0], kCoeffs, kTaps));
    rt_shared.job_count = kChannels * 2U + 1U;
    rt_shared.has_deps = 1U;
    exp_reduce = 0U;

    uint32_t edge_cursor = 0U;
    uint32_t pred_cursor = 0U;
    for (uint32_t c = 0U; c < kChannels; ++c) {
      const uint16_t fir_in_off = (uint16_t)(c * kSamples);
      const uint16_t mid_off = (uint16_t)(c * (kSamples + 1U));
      const uint16_t mask_off = (uint16_t)(c * (kSamples + 1U));
      const uint32_t fir_id = c;
      const uint32_t thr_id = kChannels + c;

      for (uint32_t n = 0U; n < kSamples; ++n) {
        rt_shared.fir_in[fir_in_off + n] =
            (int16_t)(((int32_t)((c * 37U + n * 13U) % 500U)) - 200);
      }
      for (uint32_t n = 0U; n < kSamples; ++n) {
        int64_t acc = 0;
        for (uint32_t k = 0U; k < kTaps && k <= n; ++k) {
          acc += (int64_t)rt_shared.fir_in[fir_in_off + n - k] * kCoeffs[k];
        }
        exp_mid[c][n] = (int32_t)acc;
        exp_mask[c][n] = (exp_mid[c][n] >= kThresh) ? 1U : 0U;
        exp_reduce += exp_mask[c][n];
      }

      RtJob* fj = &rt_shared.jobs[fir_id];
      fj->op = kRtOpFir;
      fj->samples = (uint16_t)kSamples;
      fj->input_offset = fir_in_off;
      fj->output_offset = mid_off;
      fj->aux = 0U;
      fj->eligible_mask = kRtCoreAny;
      fj->est_ticks[0] = 2000U;
      fj->est_ticks[1] = 6000U;
      fj->succ_start = (uint8_t)edge_cursor;
      fj->succ_count = 1U;
      rt_shared.edges[edge_cursor++] = (uint8_t)thr_id;
      rt_shared.initial_deps[fir_id] = 0U;
      rt_shared.initial_refs[fir_id] = 1U;
      rt_shared.pred_start[fir_id] = 0U;
      rt_shared.pred_count[fir_id] = 0U;

      RtJob* tj = &rt_shared.jobs[thr_id];
      tj->op = kRtOpThreshold;
      tj->samples = (uint16_t)kSamples;
      tj->input_offset = mid_off;
      tj->output_offset = mask_off;
      tj->param = kThresh;
      tj->eligible_mask = kRtCoreAny;
      tj->est_ticks[0] = 300U;
      tj->est_ticks[1] = 600U;
      tj->succ_start = (uint8_t)edge_cursor;
      tj->succ_count = 1U;
      rt_shared.edges[edge_cursor++] = (uint8_t)(kChannels * 2U);
      rt_shared.initial_deps[thr_id] = 1U;
      rt_shared.initial_refs[thr_id] = 1U;
      rt_shared.pred_start[thr_id] = (uint8_t)pred_cursor;
      rt_shared.pred_count[thr_id] = 1U;
      rt_shared.pred_edges[pred_cursor++] = (uint8_t)fir_id;
    }

    const uint32_t red_id = kChannels * 2U;
    RtJob* rj = &rt_shared.jobs[red_id];
    rj->op = kRtOpReduce;
    rj->samples = (uint16_t)(kChannels * kSamples);
    rj->aux = 0U;
    rj->eligible_mask = kRtCoreAny;
    rj->est_ticks[0] = 500U;
    rj->est_ticks[1] = 1000U;
    rj->succ_start = (uint8_t)edge_cursor;
    rj->succ_count = 0U;
    rt_shared.initial_deps[red_id] = (uint8_t)kChannels;
    rt_shared.initial_refs[red_id] = 0U;
    rt_shared.pred_start[red_id] = (uint8_t)pred_cursor;
    rt_shared.pred_count[red_id] = (uint8_t)kChannels;
    for (uint32_t c = 0U; c < kChannels; ++c) {
      rt_shared.pred_edges[pred_cursor++] = (uint8_t)(kChannels + c);
    }

    if (policy == kRtPolicyStaticAot) {
      const uint8_t kAotM4[] = {0U, 1U, 2U, 3U, 4U, 5U, 12U};
      const uint8_t kAotM0[] = {6U, 7U, 8U, 9U, 10U, 11U};
      RtLoadAotPlan(kAotM4, 7U, kAotM0, 6U);
    }
    RtResetBatchState(policy, 1U, 1U, 1U, 1U, 1U);
    if (policy == kRtPolicyM4Only) {
      rt_shared.epoch = 10U + (uint32_t)p_idx;
      RtRunCore(0U);
      rt_shared.done_epoch[1] = rt_shared.epoch;
    } else if (policy == kRtPolicyM0Only) {
      rt_shared.epoch = 10U + (uint32_t)p_idx;
      RtRunCore(1U);
      rt_shared.done_epoch[0] = rt_shared.epoch;
    } else {
      RunTwoThreads(policy, 10U + (uint32_t)p_idx);
    }

    VerifyCommonInvariants();
    for (uint32_t c = 0U; c < kChannels; ++c) {
      const uint32_t mid_off = rt_shared.jobs[c].output_offset;
      const uint32_t mask_off = rt_shared.jobs[kChannels + c].output_offset;
      for (uint32_t n = 0U; n < kSamples; ++n) {
        assert(rt_shared.mid_buf[mid_off + n] == exp_mid[c][n]);
        assert(rt_shared.mask_buf[mask_off + n] == exp_mask[c][n]);
      }
      assert(rt_shared.mid_buf[mid_off + kSamples] == TEST_POISON_I32);
      assert(rt_shared.mask_buf[mask_off + kSamples] == TEST_POISON_U8);
    }
    assert(rt_shared.reduce_out[0] == exp_reduce);
  }
}

static void TestStaticAotIndependent(void) {
  InitSharedClean();
  rt_shared.job_count = 4U;
  for (uint32_t j = 0U; j < 4U; ++j) {
    rt_shared.jobs[j].op = kRtOpNoop;
    rt_shared.jobs[j].eligible_mask = kRtCoreAny;
  }

  const uint8_t kM4OnlyList[4] = {3U, 2U, 1U, 0U};
  RtLoadAotPlan(kM4OnlyList, 4U, NULL, 0U);
  RtResetBatchState(kRtPolicyStaticAot, 1U, 1U, 1U, 1U, 0U);
  bool woke_m0 = true;
  assert(RtM4PrepareAndStart(20U, &woke_m0));
  assert(!woke_m0 && rt_shared.m0_skipped == 1U && rt_shared.plan_ticks == 0U);
  RtRunCore(0U);
  rt_shared.done_epoch[1] = 20U;
  VerifyCommonInvariants();
  assert(rt_shared.completed[0] == 4U && rt_shared.completed[1] == 0U);
  assert(rt_shared.lock_acquires[0] == 0U && rt_shared.lock_acquires[1] == 0U);

  const uint8_t kM4Split[2] = {0U, 2U};
  const uint8_t kM0Split[2] = {1U, 3U};
  RtLoadAotPlan(kM4Split, 2U, kM0Split, 2U);
  RtResetBatchState(kRtPolicyStaticAot, 1U, 1U, 1U, 1U, 0U);
  RunTwoThreads(kRtPolicyStaticAot, 21U);
  VerifyCommonInvariants();
  assert(rt_shared.plan_ticks == 0U && rt_shared.m0_skipped == 0U);
  assert(rt_shared.completed[0] == 2U && rt_shared.completed[1] == 2U);
  assert(rt_shared.jobs[0].owner == 0U && rt_shared.jobs[2].owner == 0U);
  assert(rt_shared.jobs[1].owner == 1U && rt_shared.jobs[3].owner == 1U);
  assert(rt_shared.lock_acquires[0] == 0U && rt_shared.lock_acquires[1] == 0U);
}

static void TestFp32SortHaloMixedPolicies(void) {
  const uint32_t kPolicies[] = {kRtPolicyGreedy, kRtPolicyStatic,
                                kRtPolicySteal, kRtPolicyCostAware,
                                kRtPolicyStaticAot};
  const int16_t kCoeffs[8] = {120, -45, 300, 15, -90, 64, -12, 8};

  int32_t exp_fp32[64];
  int32_t exp_sort[64];
  int32_t exp_halo[128];
  int16_t local_fp_in[64];
  int16_t local_sort_in[64];
  int16_t local_halo_in[128];

  for (uint32_t n = 0U; n < 64U; ++n) {
    local_fp_in[n] = (int16_t)(-4000 + (int32_t)n * 131);
    local_sort_in[n] = (int16_t)(16000 - (int32_t)n * 400);
  }
  for (uint32_t n = 0U; n < 128U; ++n) {
    local_halo_in[n] = (int16_t)(((n * 73U) % 1000U) - 500);
  }
  Fp32BiquadI16ToBits(local_fp_in, exp_fp32, 64U);
  SortI16ToI32(local_sort_in, exp_sort, 64U);
  for (uint32_t n = 0U; n < 128U; ++n) {
    int64_t acc = 0;
    for (uint32_t k = 0U; k < 8U && k <= n; ++k) {
      acc += (int64_t)local_halo_in[n - k] * kCoeffs[k];
    }
    exp_halo[n] = (int32_t)acc;
  }

  for (size_t p_idx = 0U; p_idx < sizeof(kPolicies) / sizeof(kPolicies[0]);
       ++p_idx) {
    const uint32_t policy = kPolicies[p_idx];
    InitSharedClean();
    PoisonOutputs();
    assert(FirPlanInit(&rt_shared.plans[0], kCoeffs, 8U));

    memcpy(&rt_shared.fir_in[0], local_fp_in, sizeof(local_fp_in));
    memcpy(&rt_shared.fir_in[64], local_sort_in, sizeof(local_sort_in));
    memcpy(&rt_shared.fir_in[128], local_halo_in, sizeof(local_halo_in));

    rt_shared.job_count = 4U;
    rt_shared.jobs[0].op = kRtOpFp32Biquad;
    rt_shared.jobs[0].samples = 64U;
    rt_shared.jobs[0].input_offset = 0U;
    rt_shared.jobs[0].output_offset = 0U;
    rt_shared.jobs[0].eligible_mask = kRtCoreAny;
    rt_shared.jobs[0].est_ticks[0] = 600U;
    rt_shared.jobs[0].est_ticks[1] = 12000U;

    rt_shared.jobs[1].op = kRtOpSort;
    rt_shared.jobs[1].samples = 64U;
    rt_shared.jobs[1].input_offset = 64U;
    rt_shared.jobs[1].output_offset = 65U;
    rt_shared.jobs[1].eligible_mask = kRtCoreAny;
    rt_shared.jobs[1].est_ticks[0] = 800U;
    rt_shared.jobs[1].est_ticks[1] = 2000U;

    rt_shared.jobs[2].op = kRtOpFir;
    rt_shared.jobs[2].samples = 64U;
    rt_shared.jobs[2].input_offset = 128U;
    rt_shared.jobs[2].output_offset = 130U;
    rt_shared.jobs[2].aux = 0U;
    rt_shared.jobs[2].param = 0;
    rt_shared.jobs[2].eligible_mask = kRtCoreAny;
    rt_shared.jobs[2].est_ticks[0] = 1000U;
    rt_shared.jobs[2].est_ticks[1] = 5000U;

    rt_shared.jobs[3].op = kRtOpFir;
    rt_shared.jobs[3].samples = 64U;
    rt_shared.jobs[3].input_offset = 192U;
    rt_shared.jobs[3].output_offset = 195U;
    rt_shared.jobs[3].aux = 0U;
    rt_shared.jobs[3].param = 7;
    rt_shared.jobs[3].eligible_mask = kRtCoreAny;
    rt_shared.jobs[3].est_ticks[0] = 1000U;
    rt_shared.jobs[3].est_ticks[1] = 5000U;

    if (policy == kRtPolicyStaticAot) {
      const uint8_t kM4List[2] = {0U, 2U};
      const uint8_t kM0List[2] = {1U, 3U};
      RtLoadAotPlan(kM4List, 2U, kM0List, 2U);
    }
    RtResetBatchState(policy, 1U, 0U, 1U, 1U, 0U);
    RunTwoThreads(policy, 30U + (uint32_t)p_idx);
    VerifyCommonInvariants();

    for (uint32_t n = 0U; n < 64U; ++n) {
      assert(rt_shared.mid_buf[0U + n] == exp_fp32[n]);
      assert(rt_shared.mid_buf[65U + n] == exp_sort[n]);
      assert(rt_shared.mid_buf[130U + n] == exp_halo[n]);
      assert(rt_shared.mid_buf[195U + n] == exp_halo[64U + n]);
    }
    assert(rt_shared.mid_buf[64U] == TEST_POISON_I32);
    assert(rt_shared.mid_buf[129U] == TEST_POISON_I32);
    assert(rt_shared.mid_buf[194U] == TEST_POISON_I32);
    assert(rt_shared.mid_buf[259U] == TEST_POISON_I32);
  }
}

int main(void) {
  TestStaticPriorityAndSkipGate();
  TestCostAwareAffinityAndStraggler();
  TestDagFirThresholdReduceAllPolicies();
  TestStaticAotIndependent();
  TestFp32SortHaloMixedPolicies();
  printf("PASS: runtime host logic tests (sizeof(RtSharedState)=%zu bytes)\n",
         sizeof(RtSharedState));
  return 0;
}
