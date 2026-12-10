#include "runtime.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#define TEST_POISON_I32 0x13572468
#define TEST_POISON_U8 0xA5U

typedef struct
{
    uint32_t core;
} worker_arg_t;

static void *worker_thread(void *arg)
{
    const worker_arg_t *w = (const worker_arg_t *)arg;
    rt_run_core(w->core);
    return NULL;
}

static void init_shared_clean(void)
{
    memset(&rt_shared, 0, sizeof(rt_shared));
    rt_shared.guard_begin = RT_GUARD;
    rt_shared.guard_end = RT_GUARD;
    rt_shared.ready = 1U;
    rt_shared.wake_cost_ticks = 450U;
    rt_shared.handoff_cost_ticks = 150U;
    rt_shared.claim_cost_ticks = 100U;
    rt_host_set_ticks(1000U);
}

static void poison_outputs(void)
{
    for (uint32_t i = 0U; i < RT_MID_POOL_SAMPLES; ++i)
    {
        rt_shared.mid_buf[i] = TEST_POISON_I32;
    }
    for (uint32_t i = 0U; i < RT_MASK_POOL_SAMPLES; ++i)
    {
        rt_shared.mask_buf[i] = TEST_POISON_U8;
    }
    for (uint32_t i = 0U; i < RT_MAX_REDUCE_OUT; ++i)
    {
        rt_shared.reduce_out[i] = 0xDEADBEEFU;
    }
}

static void run_two_threads(uint32_t policy, uint32_t epoch)
{
    bool woke_m0 = false;
    assert(rt_m4_prepare_and_start(epoch, &woke_m0));
    if (!woke_m0)
    {
        rt_run_core(0U);
        rt_shared.done_epoch[1] = epoch;
        return;
    }
    pthread_t t0, t1;
    worker_arg_t a0 = {0U};
    worker_arg_t a1 = {1U};
    assert(pthread_create(&t0, NULL, worker_thread, &a0) == 0);
    assert(pthread_create(&t1, NULL, worker_thread, &a1) == 0);
    assert(pthread_join(t0, NULL) == 0);
    assert(pthread_join(t1, NULL) == 0);
    (void)policy;
    assert(rt_shared.done_epoch[0] == epoch);
    assert(rt_shared.done_epoch[1] == epoch);
}

static void verify_common_invariants(void)
{
    assert(rt_shared.guard_begin == RT_GUARD);
    assert(rt_shared.guard_end == RT_GUARD);
    assert(rt_shared.error[0] == 0U && rt_shared.error[1] == 0U);
    assert(rt_shared.completed[0] + rt_shared.completed[1] == rt_shared.job_count);
    uint32_t counts[2] = {0U, 0U};
    for (uint32_t j = 0U; j < rt_shared.job_count; ++j)
    {
        const rt_job_t *job = &rt_shared.jobs[j];
        assert(job->state == RT_STATE_DONE);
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

static void test_static_priority_and_skip_gate(void)
{
    init_shared_clean();
    rt_shared.job_count = 4U;
    rt_shared.has_deps = 0U;

    /* Job 0: tiny, Job 1: large M4-only, Job 2: medium, Job 3: tiny */
    for (uint32_t j = 0U; j < 4U; ++j)
    {
        rt_shared.jobs[j].op = RT_OP_NOOP;
        rt_shared.jobs[j].eligible_mask = RT_CORE_ANY;
    }
    rt_shared.jobs[0].est_ticks[0] = 100U;
    rt_shared.jobs[0].est_ticks[1] = 300U;
    rt_shared.jobs[1].est_ticks[0] = 5000U;
    rt_shared.jobs[1].est_ticks[1] = 15000U;
    rt_shared.jobs[1].eligible_mask = RT_CORE_M4_BIT;
    rt_shared.jobs[2].est_ticks[0] = 1000U;
    rt_shared.jobs[2].est_ticks[1] = 2000U;
    rt_shared.jobs[3].est_ticks[0] = 200U;
    rt_shared.jobs[3].est_ticks[1] = 400U;

    rt_reset_batch_state(RT_POLICY_STATIC, 1U, 1U, 1U, 1U, 0U);
    bool woke_m0 = true;
    assert(rt_m4_prepare_and_start(1U, &woke_m0));
    /* Descending max(est0, est1): job 1 (15000, M4-only), job 2 (2000 -> M0+ avail 0+2000+450=2450 < M4 5000+1000=6000),
     * job 3 (400 -> M0+ 2450+400=2850 < M4 5200), job 0 (300 -> M0+ 2850+300=3150 < M4 5100). */
    assert(woke_m0);
    assert(rt_shared.m0_skipped == 0U);
    assert(rt_shared.q_tail[0] == 1U && rt_shared.queue_items[0][0] == 1U);
    assert(rt_shared.q_tail[1] == 3U);
    assert(rt_shared.queue_items[1][0] == 2U);
    assert(rt_shared.queue_items[1][1] == 3U);
    assert(rt_shared.queue_items[1][2] == 0U);
    rt_run_core(0U);
    rt_run_core(1U);
    verify_common_invariants();

    /* Tiny batch: M0+ offload should be skipped by Static AND Cost-Aware. */
    init_shared_clean();
    rt_shared.job_count = 4U;
    for (uint32_t j = 0U; j < 4U; ++j)
    {
        rt_shared.jobs[j].op = RT_OP_NOOP;
        rt_shared.jobs[j].eligible_mask = RT_CORE_ANY;
        rt_shared.jobs[j].est_ticks[0] = 50U;
        rt_shared.jobs[j].est_ticks[1] = 150U;
    }
    rt_reset_batch_state(RT_POLICY_STATIC, 1U, 1U, 1U, 1U, 0U);
    assert(rt_m4_prepare_and_start(2U, &woke_m0));
    assert(!woke_m0 && rt_shared.m0_skipped == 1U);
    rt_run_core(0U);
    rt_shared.done_epoch[1] = 2U;
    verify_common_invariants();
    assert(rt_shared.completed[0] == 4U && rt_shared.completed[1] == 0U);

    rt_reset_batch_state(RT_POLICY_COST_AWARE, 1U, 1U, 1U, 1U, 0U);
    assert(rt_m4_prepare_and_start(3U, &woke_m0));
    assert(!woke_m0 && rt_shared.m0_skipped == 1U);
    rt_run_core(0U);
    rt_shared.done_epoch[1] = 3U;
    verify_common_invariants();
    assert(rt_shared.completed[0] == 4U && rt_shared.completed[1] == 0U);
}

static void test_cost_aware_affinity_and_straggler(void)
{
    init_shared_clean();
    rt_shared.job_count = 4U;
    rt_shared.has_deps = 0U;

    /* 2 heavy FIR-like jobs (ratio M0/M4 = 5x) and 2 Threshold-like jobs (ratio M0/M4 = 1.5x). */
    rt_shared.jobs[0].op = RT_OP_NOOP;
    rt_shared.jobs[0].eligible_mask = RT_CORE_ANY;
    rt_shared.jobs[0].est_ticks[0] = 1000U;
    rt_shared.jobs[0].est_ticks[1] = 1500U;

    rt_shared.jobs[1].op = RT_OP_NOOP;
    rt_shared.jobs[1].eligible_mask = RT_CORE_ANY;
    rt_shared.jobs[1].est_ticks[0] = 4000U;
    rt_shared.jobs[1].est_ticks[1] = 20000U;

    rt_shared.jobs[2].op = RT_OP_NOOP;
    rt_shared.jobs[2].eligible_mask = RT_CORE_ANY;
    rt_shared.jobs[2].est_ticks[0] = 1000U;
    rt_shared.jobs[2].est_ticks[1] = 1500U;

    rt_shared.jobs[3].op = RT_OP_NOOP;
    rt_shared.jobs[3].eligible_mask = RT_CORE_ANY;
    rt_shared.jobs[3].est_ticks[0] = 4000U;
    rt_shared.jobs[3].est_ticks[1] = 20000U;

    rt_reset_batch_state(RT_POLICY_COST_AWARE, 1U, 1U, 1U, 1U, 0U);
    bool woke_m0 = false;
    assert(rt_m4_prepare_and_start(4U, &woke_m0));
    assert(woke_m0);

    /* Run M4 and M0+ concurrently and check affinity + straggler guard!
     * Here total M4 remaining after job 1 & job 3 is 2000, while job 1/3 on M0+ takes 20150 > 10000,
     * so M0+ can NEVER steal jobs 1 or 3! Jobs 1 and 3 MUST stay on M4! */
    run_two_threads(RT_POLICY_COST_AWARE, 4U);
    verify_common_invariants();
    assert(rt_shared.jobs[1].owner == 0U);
    assert(rt_shared.jobs[3].owner == 0U);
}

static void test_dag_fir_threshold_reduce_all_policies(void)
{
    const uint32_t channels = 6U;
    const uint32_t samples = 32U;
    const uint32_t taps = 4U;
    const int16_t coeffs[4] = {2, -1, 3, 1};
    const int32_t thresh = 500;

    int32_t exp_mid[RT_MAX_JOBS][32];
    uint8_t exp_mask[RT_MAX_JOBS][32];
    uint32_t exp_reduce = 0U;

    const uint32_t policies[] = {
        RT_POLICY_M4_ONLY,
        RT_POLICY_M0_ONLY,
        RT_POLICY_GREEDY,
        RT_POLICY_STATIC,
        RT_POLICY_STEAL,
        RT_POLICY_COST_AWARE,
        RT_POLICY_STATIC_AOT
    };

    for (size_t p_idx = 0U; p_idx < sizeof(policies) / sizeof(policies[0]); ++p_idx)
    {
        const uint32_t policy = policies[p_idx];
        init_shared_clean();
        poison_outputs();

        assert(fir_plan_init(&rt_shared.plans[0], coeffs, taps));
        rt_shared.job_count = channels * 2U + 1U; /* 6 FIR + 6 Threshold + 1 Reduce = 13 */
        rt_shared.has_deps = 1U;
        exp_reduce = 0U;

        uint32_t edge_cursor = 0U;
        uint32_t pred_cursor = 0U;

        /* Jobs 0..5: FIR, Jobs 6..11: Threshold, Job 12: Reduce */
        for (uint32_t c = 0U; c < channels; ++c)
        {
            const uint16_t fir_in_off = (uint16_t)(c * samples);
            const uint16_t mid_off = (uint16_t)(c * (samples + 1U));
            const uint16_t mask_off = (uint16_t)(c * (samples + 1U));
            const uint32_t fir_id = c;
            const uint32_t thr_id = channels + c;

            for (uint32_t n = 0U; n < samples; ++n)
            {
                rt_shared.fir_in[fir_in_off + n] =
                    (int16_t)(((int32_t)((c * 37U + n * 13U) % 500U)) - 200);
            }
            for (uint32_t n = 0U; n < samples; ++n)
            {
                int64_t acc = 0;
                for (uint32_t k = 0U; k < taps && k <= n; ++k)
                {
                    acc += (int64_t)rt_shared.fir_in[fir_in_off + n - k] * coeffs[k];
                }
                exp_mid[c][n] = (int32_t)acc;
                exp_mask[c][n] = (exp_mid[c][n] >= thresh) ? 1U : 0U;
                exp_reduce += exp_mask[c][n];
            }

            rt_job_t *fj = &rt_shared.jobs[fir_id];
            fj->op = RT_OP_FIR;
            fj->samples = (uint16_t)samples;
            fj->input_offset = fir_in_off;
            fj->output_offset = mid_off;
            fj->aux = 0U;
            fj->eligible_mask = RT_CORE_ANY;
            fj->est_ticks[0] = 2000U;
            fj->est_ticks[1] = 6000U;
            fj->succ_start = (uint8_t)edge_cursor;
            fj->succ_count = 1U;
            rt_shared.edges[edge_cursor++] = (uint8_t)thr_id;
            rt_shared.initial_deps[fir_id] = 0U;
            rt_shared.initial_refs[fir_id] = 1U;
            rt_shared.pred_start[fir_id] = 0U;
            rt_shared.pred_count[fir_id] = 0U;

            rt_job_t *tj = &rt_shared.jobs[thr_id];
            tj->op = RT_OP_THRESHOLD;
            tj->samples = (uint16_t)samples;
            tj->input_offset = mid_off;
            tj->output_offset = mask_off;
            tj->param = thresh;
            tj->eligible_mask = RT_CORE_ANY;
            tj->est_ticks[0] = 300U;
            tj->est_ticks[1] = 600U;
            tj->succ_start = (uint8_t)edge_cursor;
            tj->succ_count = 1U;
            rt_shared.edges[edge_cursor++] = (uint8_t)(channels * 2U);
            rt_shared.initial_deps[thr_id] = 1U;
            rt_shared.initial_refs[thr_id] = 1U;
            rt_shared.pred_start[thr_id] = (uint8_t)pred_cursor;
            rt_shared.pred_count[thr_id] = 1U;
            rt_shared.pred_edges[pred_cursor++] = (uint8_t)fir_id;
        }

        const uint32_t red_id = channels * 2U;
        rt_job_t *rj = &rt_shared.jobs[red_id];
        rj->op = RT_OP_REDUCE;
        rj->samples = (uint16_t)(channels * samples);
        rj->aux = 0U;
        rj->eligible_mask = RT_CORE_ANY;
        rj->est_ticks[0] = 500U;
        rj->est_ticks[1] = 1000U;
        rj->succ_start = (uint8_t)edge_cursor;
        rj->succ_count = 0U;
        rt_shared.initial_deps[red_id] = (uint8_t)channels;
        rt_shared.initial_refs[red_id] = 0U;
        rt_shared.pred_start[red_id] = (uint8_t)pred_cursor;
        rt_shared.pred_count[red_id] = (uint8_t)channels;
        for (uint32_t c = 0U; c < channels; ++c)
        {
            rt_shared.pred_edges[pred_cursor++] = (uint8_t)(channels + c);
        }

        if (policy == RT_POLICY_STATIC_AOT)
        {
            const uint8_t aot_m4[] = {0U, 1U, 2U, 3U, 4U, 5U, 12U};
            const uint8_t aot_m0[] = {6U, 7U, 8U, 9U, 10U, 11U};
            rt_load_aot_plan(aot_m4, 7U, aot_m0, 6U);
        }
        rt_reset_batch_state(policy, 1U, 1U, 1U, 1U, 1U);
        if (policy == RT_POLICY_M4_ONLY)
        {
            rt_shared.epoch = 10U + (uint32_t)p_idx;
            rt_run_core(0U);
            rt_shared.done_epoch[1] = rt_shared.epoch;
        }
        else if (policy == RT_POLICY_M0_ONLY)
        {
            rt_shared.epoch = 10U + (uint32_t)p_idx;
            rt_run_core(1U);
            rt_shared.done_epoch[0] = rt_shared.epoch;
        }
        else
        {
            run_two_threads(policy, 10U + (uint32_t)p_idx);
        }

        verify_common_invariants();
        for (uint32_t c = 0U; c < channels; ++c)
        {
            const uint32_t mid_off = rt_shared.jobs[c].output_offset;
            const uint32_t mask_off = rt_shared.jobs[channels + c].output_offset;
            for (uint32_t n = 0U; n < samples; ++n)
            {
                assert(rt_shared.mid_buf[mid_off + n] == exp_mid[c][n]);
                assert(rt_shared.mask_buf[mask_off + n] == exp_mask[c][n]);
            }
            assert(rt_shared.mid_buf[mid_off + samples] == TEST_POISON_I32);
            assert(rt_shared.mask_buf[mask_off + samples] == TEST_POISON_U8);
        }
        assert(rt_shared.reduce_out[0] == exp_reduce);
    }
}

static void test_static_aot_independent(void)
{
    init_shared_clean();
    rt_shared.job_count = 4U;
    for (uint32_t j = 0U; j < 4U; ++j)
    {
        rt_shared.jobs[j].op = RT_OP_NOOP;
        rt_shared.jobs[j].eligible_mask = RT_CORE_ANY;
    }

    /* Case A: m0_count == 0 skips M0+ wake with zero planning ticks and zero locks. */
    const uint8_t m4_only_list[4] = {3U, 2U, 1U, 0U};
    rt_load_aot_plan(m4_only_list, 4U, NULL, 0U);
    rt_reset_batch_state(RT_POLICY_STATIC_AOT, 1U, 1U, 1U, 1U, 0U);
    bool woke_m0 = true;
    assert(rt_m4_prepare_and_start(20U, &woke_m0));
    assert(!woke_m0 && rt_shared.m0_skipped == 1U && rt_shared.plan_ticks == 0U);
    rt_run_core(0U);
    rt_shared.done_epoch[1] = 20U;
    verify_common_invariants();
    assert(rt_shared.completed[0] == 4U && rt_shared.completed[1] == 0U);
    assert(rt_shared.lock_acquires[0] == 0U && rt_shared.lock_acquires[1] == 0U);

    /* Case B: m0_count > 0 wakes M0+ and executes both lists with zero locks. */
    const uint8_t m4_split[2] = {0U, 2U};
    const uint8_t m0_split[2] = {1U, 3U};
    rt_load_aot_plan(m4_split, 2U, m0_split, 2U);
    rt_reset_batch_state(RT_POLICY_STATIC_AOT, 1U, 1U, 1U, 1U, 0U);
    run_two_threads(RT_POLICY_STATIC_AOT, 21U);
    verify_common_invariants();
    assert(rt_shared.plan_ticks == 0U && rt_shared.m0_skipped == 0U);
    assert(rt_shared.completed[0] == 2U && rt_shared.completed[1] == 2U);
    assert(rt_shared.jobs[0].owner == 0U && rt_shared.jobs[2].owner == 0U);
    assert(rt_shared.jobs[1].owner == 1U && rt_shared.jobs[3].owner == 1U);
    assert(rt_shared.lock_acquires[0] == 0U && rt_shared.lock_acquires[1] == 0U);
}

static void test_fp32_sort_halo_mixed_policies(void)
{
    const uint32_t policies[] = {
        RT_POLICY_GREEDY,
        RT_POLICY_STATIC,
        RT_POLICY_STEAL,
        RT_POLICY_COST_AWARE,
        RT_POLICY_STATIC_AOT
    };
    const int16_t coeffs[8] = {120, -45, 300, 15, -90, 64, -12, 8};

    int32_t exp_fp32[64], exp_sort[64], exp_halo[128];
    int16_t local_fp_in[64], local_sort_in[64], local_halo_in[128];

    for (uint32_t n = 0U; n < 64U; ++n)
    {
        local_fp_in[n] = (int16_t)(-4000 + (int32_t)n * 131);
        local_sort_in[n] = (int16_t)(16000 - (int32_t)n * 400);
    }
    for (uint32_t n = 0U; n < 128U; ++n)
    {
        local_halo_in[n] = (int16_t)(((n * 73U) % 1000U) - 500);
    }
    fp32_biquad_i16_to_bits(local_fp_in, exp_fp32, 64U);
    sort_i16_to_i32(local_sort_in, exp_sort, 64U);
    for (uint32_t n = 0U; n < 128U; ++n)
    {
        int64_t acc = 0;
        for (uint32_t k = 0U; k < 8U && k <= n; ++k)
        {
            acc += (int64_t)local_halo_in[n - k] * coeffs[k];
        }
        exp_halo[n] = (int32_t)acc;
    }

    for (size_t p_idx = 0U; p_idx < sizeof(policies) / sizeof(policies[0]); ++p_idx)
    {
        const uint32_t policy = policies[p_idx];
        init_shared_clean();
        poison_outputs();
        assert(fir_plan_init(&rt_shared.plans[0], coeffs, 8U));

        memcpy(&rt_shared.fir_in[0], local_fp_in, sizeof(local_fp_in));
        memcpy(&rt_shared.fir_in[64], local_sort_in, sizeof(local_sort_in));
        memcpy(&rt_shared.fir_in[128], local_halo_in, sizeof(local_halo_in));

        rt_shared.job_count = 4U;
        /* Job 0: FP32 biquad -> mid[0..63] + guard mid[64] */
        rt_shared.jobs[0].op = RT_OP_FP32_BIQUAD;
        rt_shared.jobs[0].samples = 64U;
        rt_shared.jobs[0].input_offset = 0U;
        rt_shared.jobs[0].output_offset = 0U;
        rt_shared.jobs[0].eligible_mask = RT_CORE_ANY;
        rt_shared.jobs[0].est_ticks[0] = 600U;
        rt_shared.jobs[0].est_ticks[1] = 12000U;

        /* Job 1: Sort -> mid[65..128] + guard mid[129] */
        rt_shared.jobs[1].op = RT_OP_SORT;
        rt_shared.jobs[1].samples = 64U;
        rt_shared.jobs[1].input_offset = 64U;
        rt_shared.jobs[1].output_offset = 65U;
        rt_shared.jobs[1].eligible_mask = RT_CORE_ANY;
        rt_shared.jobs[1].est_ticks[0] = 800U;
        rt_shared.jobs[1].est_ticks[1] = 2000U;

        /* Job 2: Halo FIR chunk 0 (hist=0) -> mid[130..193] + guard mid[194] */
        rt_shared.jobs[2].op = RT_OP_FIR;
        rt_shared.jobs[2].samples = 64U;
        rt_shared.jobs[2].input_offset = 128U;
        rt_shared.jobs[2].output_offset = 130U;
        rt_shared.jobs[2].aux = 0U;
        rt_shared.jobs[2].param = 0;
        rt_shared.jobs[2].eligible_mask = RT_CORE_ANY;
        rt_shared.jobs[2].est_ticks[0] = 1000U;
        rt_shared.jobs[2].est_ticks[1] = 5000U;

        /* Job 3: Halo FIR chunk 1 (hist=7) -> mid[195..258] + guard mid[259] */
        rt_shared.jobs[3].op = RT_OP_FIR;
        rt_shared.jobs[3].samples = 64U;
        rt_shared.jobs[3].input_offset = 192U;
        rt_shared.jobs[3].output_offset = 195U;
        rt_shared.jobs[3].aux = 0U;
        rt_shared.jobs[3].param = 7;
        rt_shared.jobs[3].eligible_mask = RT_CORE_ANY;
        rt_shared.jobs[3].est_ticks[0] = 1000U;
        rt_shared.jobs[3].est_ticks[1] = 5000U;

        if (policy == RT_POLICY_STATIC_AOT)
        {
            const uint8_t m4_list[2] = {0U, 2U};
            const uint8_t m0_list[2] = {1U, 3U};
            rt_load_aot_plan(m4_list, 2U, m0_list, 2U);
        }
        rt_reset_batch_state(policy, 1U, 0U, 1U, 1U, 0U);
        run_two_threads(policy, 30U + (uint32_t)p_idx);
        verify_common_invariants();

        for (uint32_t n = 0U; n < 64U; ++n)
        {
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

int main(void)
{
    test_static_priority_and_skip_gate();
    test_cost_aware_affinity_and_straggler();
    test_dag_fir_threshold_reduce_all_policies();
    test_static_aot_independent();
    test_fp32_sort_halo_mixed_policies();
    printf("PASS: runtime host logic tests (sizeof(rt_shared_t)=%zu bytes)\n",
           sizeof(rt_shared_t));
    return 0;
}
